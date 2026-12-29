// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Own a boot session and coordinate guest scheduling, lifecycle, time
// and shutdown.

#if defined(__ANDROID__)
#include <malloc.h>
#endif

#include "graphics/frame_work_counters.hpp"
#include "foundation/host_file_pager.hpp"
#include "runtime/emulator_session.hpp"
#include "arm64_session.hpp"
#include "crypto/key_store.hpp"
#include "debug/control_channel.hpp"
#include "execution/native_a32_layout.hpp"
#include "foundation/host_file_mapping.hpp"
#include "foundation/host_memory.hpp"
#include "foundation/camera_input.hpp"
#include "foundation/sensor_input.hpp"
#include "graphics/boot_logo.hpp"
#include "graphics/display_presenter.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "guest_timing.hpp"
#include "guest_host_continuation.hpp"
#include "jit_diagnostics.hpp"
#include "event_poll_index.hpp"
#include "jit_lane_policy.hpp"
#include "jit_policy.hpp"
#include "native_process_runtime.hpp"
#include "process.hpp"
#include "jit_lifecycle.hpp"
#include "resource_policy.hpp"
#include "runtime/application_installation.hpp"
#include "runtime/live_button_scheduler.hpp"
#include "runtime/physical_input.hpp"
#include "runtime/live_touch_scheduler.hpp"
#include "runtime/realtime_pacer.hpp"
#if defined(__ANDROID__)
#include "foundation/android_display_clock.hpp"
#include <android/choreographer.h>
#include <android/looper.h>
#endif
#include "runtime/session_host.hpp"
#include "sensor_control.hpp"
#include "session_catalog.hpp"
#include "session_debugger.hpp"
#include "session_device_state.hpp"
#include "session_diagnostics.hpp"
#include "session_snapshots.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "debug/gdb_rsp.hpp"
#include "device_state/darwin_configuration.hpp"
#include "device_state/factory_data_volume.hpp"
#include "device_state/legacy_application_containers.hpp"
#include "device_state/lockdown_state.hpp"
#include "device_state/network_preferences.hpp"
#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/deadline_queue.hpp"
#include "foundation/device_model.hpp"
#include "foundation/executable_catalog.hpp"
#include "foundation/firmware_prepare.hpp"
#include "foundation/guest_execution_coordinator.hpp"
#include "foundation/host_resource_controller.hpp"
#include "foundation/jit_tiered_execution.hpp"
#include "foundation/jit_artifact.hpp"
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
#include "foundation/shared_immutable_code.hpp"
#include <dynarmic/interface/A32/a32.h>
#endif
#include "foundation/jit_code_cache_governor.hpp"
#include "foundation/jit_translation_profile.hpp"
#include "foundation/jit_work_scheduler.hpp"
#include "foundation/jit_work_signal.hpp"
#include "foundation/macho.hpp"
#include "foundation/output.hpp"
#include "foundation/performance.hpp"
#include "foundation/process_loader.hpp"
#include "foundation/rootfs_path_resolver.hpp"
#include "foundation/userland_hle.hpp"
#include "graphics/display.hpp"
#include "graphics/frame_file_presenter.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/touch_replay.hpp"
#include "kernel/baseband_replay.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel.hpp"
#include "kernel/mach_arm_thread_state.hpp"
#include "kernel/mach_thread_policy_abi.hpp"
#include "device_state/pthread_contract.hpp"
#include "mach/guest_dispatch_policy.hpp"
#include "mach/guest_execution_policy.hpp"
#include "mach/guest_parallelism_policy.hpp"
#include "mach/xnu_scheduler.hpp"
#include "network/virtual_network.hpp"
#include "network/wifi_state.hpp"

namespace ilemu {
using namespace runtime_detail;
namespace {
#if defined(__ANDROID__)
    // The Activity registers its own source only for native-a32. JIT owns
    // a separate looper and estimator for the lifetime of this paced session.
    class JitPanelObserver {
    public:
        explicit JitPanelObserver(bool enabled)
        {
            if (enabled)
                thread_ = std::thread { [this] {
                    if (!ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS))
                        return;
                    source_ = AChoreographer_getInstance();
                    if (!source_)
                        return;
                    AChoreographer_postFrameCallback(source_, frame, this);
                    while (!stop_.load(std::memory_order_acquire))
                        if (ALooper_pollOnce(50, nullptr, nullptr, nullptr) == ALOOPER_POLL_ERROR)
                            break;
                } };
        }
        ~JitPanelObserver()
        {
            stop_.store(true, std::memory_order_release);
            if (thread_.joinable())
                thread_.join();
        }
        AndroidDisplayClock clock;
    private:
        static void frame(long timestamp, void* context)
        {
            auto& self = *static_cast<JitPanelObserver*>(context);
            if (self.stop_.load(std::memory_order_acquire))
                return;
            const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            const auto delay = self.clock.observe(timestamp, now);
            AChoreographer_postFrameCallbackDelayed(self.source_, frame, context, delay);
        }
        std::atomic_bool stop_ { };
        AChoreographer* source_ { };
        std::thread thread_;
    };

    [[nodiscard]] std::size_t native_session_retention_budget(
        const HostMemoryBudgetSnapshot& memory,
        std::optional<std::size_t> configured_jit_budget,
        std::size_t artifact_budget)
    {
        constexpr std::uint64_t mib = 1024U * 1024U;
        const auto limit = effective_host_memory_limit(memory);
        if (!limit || *limit < 4096U * mib ||
            host_memory_pressure_level(memory) !=
                HostMemoryPressureLevel::Normal)
            return 0U;
        // Use stable resource limits for capacity. Available/RSS already
        // include the previous warm pool; subtracting them again on each boot
        // would steadily shrink that same pool. Live pressure remains a veto.
        // Respect a smaller artifact cache configuration without allowing
        // multiplication of a user-supplied size to overflow the cap.
        const auto cap = *limit < 5U * 1024U * mib ? 48U :
            *limit <= 7U * 1024U * mib ? 128U : 192U;
        auto bytes = std::min<std::uint64_t>(artifact_budget, cap * mib);
        if (configured_jit_budget)
            bytes = std::min(bytes,
                static_cast<std::uint64_t>(*configured_jit_budget) / 2U);
        return bytes < 16U * mib ? 0U
                                : static_cast<std::size_t>(bytes / mib * mib);
    }
#endif

    // CPU run intervals exclude the serial host work between execution windows.
    // Retain exceptional gaps even when the bounded per-source table rolls over.
    class SerialPhaseDiagnostics {
    public:
        explicit SerialPhaseDiagnostics(Output& output)
            : output_ { output }
            , enabled_ { performance_counters().cpu_source_diagnostics_enabled() }
        {
            if (enabled_)
                detail_started_ = started_ = std::chrono::steady_clock::now();
        }

        ~SerialPhaseDiagnostics() { checkpoint(PerfLatencyKind::Count); }

        void detail(std::string_view step)
        {
            if (!enabled_)
                return;
            const auto now = std::chrono::steady_clock::now();
            const auto elapsed = std::chrono::duration_cast<
                std::chrono::nanoseconds>(now - detail_started_).count();
            if (elapsed >= 50'000'000) {
                output_.line("[perf] host-event-stall step=" + std::string { step } +
                    " started-ns=" + std::to_string(std::chrono::duration_cast<
                        std::chrono::nanoseconds>(detail_started_.time_since_epoch()).count()) +
                    " elapsed-ns=" + std::to_string(elapsed));
            }
            detail_started_ = now;
        }

        void checkpoint(PerfLatencyKind phase)
        {
            if (!enabled_)
                return;
            const auto now = std::chrono::steady_clock::now();
            const auto elapsed = std::chrono::duration_cast<
                std::chrono::nanoseconds>(now - started_).count();
            if (phase_ != PerfLatencyKind::Count)
                performance_counters().record_latency(phase_, static_cast<std::uint64_t>(elapsed));
            if (phase_ != PerfLatencyKind::Count && elapsed >= 50'000'000) {
                output_.line("[perf] serial-stall phase=" + std::string { perf_latency_kind_name(phase_) } +
                    " started-ns=" + std::to_string(std::chrono::duration_cast<
                        std::chrono::nanoseconds>(started_.time_since_epoch()).count()) +
                    " elapsed-ns=" + std::to_string(elapsed));
            }
            phase_ = phase;
            started_ = now;
        }

    private:
        Output& output_;
        bool enabled_;
        PerfLatencyKind phase_ { PerfLatencyKind::RuntimeHostEvents };
        std::chrono::steady_clock::time_point started_, detail_started_;
    };

    // Mixed host-control and debugger sessions use a bounded poll fallback.
    constexpr auto host_event_poll_fallback = std::chrono::milliseconds { 4 };
    struct ParallelSvcContext {
        CompatibilityKernel* kernel {};
        XnuThreadQosPolicy qos {};
        std::atomic_bool* policy_changed {};

        static bool invoke(void* context, Cpu& cpu, std::uint32_t svc)
        {
            const auto& self = *static_cast<ParallelSvcContext*>(context);
            return self.kernel->try_parallel_jit_svc(cpu, svc,
                self.policy_changed->load(std::memory_order_acquire) ? std::nullopt : std::optional { self.qos });
        }
    };

    struct PreparedGuestSlice {
        XnuScheduledSlice scheduled;
        Runtime* runtime { };
        std::size_t thread_index { };
        GuestExecutionRequest execution;
        bool deferred_svc { };
        bool host_tick_budget_limited { };
        GuestExecutionPolicy::Budget budget;
        std::optional<GuestHostContinuation> host_continuation;
        ParallelSvcContext parallel_svc;
        // Only the control owner touches these. Worker results are unreadable
        // until the coordinator has returned the corresponding channel.
        bool in_flight {};
        std::chrono::steady_clock::time_point admitted_at {};
    };

    // A general-state replacement supersedes the captured boundary, but
    // the instructions leading up to it still count toward this slice.
    void supersede_jit_boundaries(std::span<PreparedGuestSlice> pending,
        const Runtime* target, std::uint32_t slot)
    {
        using Reason = Dynarmic::HaltReason;
        constexpr auto boundary = Reason::MemoryAbort | Reason::UserDefined3 |
            Reason::UserDefined4 | Reason::UserDefined5 | Reason::UserDefined7;
        for (auto& entry : pending) {
            if (entry.runtime != target || entry.thread_index != slot)
                continue;
            auto& result = entry.execution.result;
            if (!result.svc && !result.fault && !result.architectural_exception &&
                result.exception.empty() && !result.file_page_fault &&
                !result.debug_breakpoint && !Dynarmic::Has(result.reason, boundary))
                continue;
            result.svc.reset();
            result.fault.reset();
            result.architectural_exception.reset();
            result.exception.clear();
            result.file_page_fault.reset();
            result.debug_breakpoint.reset();
            result.reason = Reason::UserDefined2 | (result.reason & Reason::CacheInvalidation);
            result.host_yielded = true;
        }
    }

    // A VM owns one cluster slot and one stable request until commit. Joining
    // a remote CPU never recursively enters its kernel from the caller's SVC.
    struct AsyncJitRound {
        GuestExecutionCoordinator& coordinator;
        std::vector<PreparedGuestSlice> lanes;
        std::vector<std::atomic_bool> policy_changed;
        std::vector<std::size_t> completed;
        std::vector<XnuThreadId> awaiting_delivery;
        std::vector<std::uint32_t> pending_suspend_quiesces;
        std::size_t active {}; // Published, including results awaiting commit.
        std::size_t in_flight {}; // Still owned by the coordinator.
        std::uint64_t ready_mask {}; // Collected, including synchronous remote joins.
        bool open {}; // Stays set across a temporarily empty refill.
        bool draining {};

        AsyncJitRound(GuestExecutionCoordinator& owner, std::size_t count)
            : coordinator(owner), lanes(count), policy_changed(count)
        {
            completed.reserve(count);
        }

        [[nodiscard]] bool has_active_lane(const Runtime* vm) const
        {
            return vm->worker_processors != 0;
        }

        void invalidate_policy(const Runtime& vm)
        {
            // A JIT VM owns at most one lane. Native sessions have no JIT lanes.
            if (!lanes.empty() && vm.worker_processors) {
                const auto i = static_cast<std::size_t>(std::countr_zero(vm.worker_processors));
                policy_changed[i].store(true, std::memory_order_release);
            }
        }

        XnuThreadWakeResult wake(XnuScheduler& scheduler, XnuThreadId thread)
        {
            const auto result = scheduler.wake_thread(thread);
            // A runnable receiver still needs its reply copied out. Never
            // refill it at the raw return PC before that delivery completes.
            if (open && result.handled &&
                std::ranges::find(awaiting_delivery, thread) == awaiting_delivery.end())
                awaiting_delivery.push_back(thread);
            return result;
        }

        void request_drain()
        {
            if (std::exchange(draining, true))
                return;
            for (std::size_t i = 0; i < lanes.size(); ++i)
                if (lanes[i].in_flight)
                    coordinator.interrupt_channel(i);
        }

        void submit(std::size_t channel, XnuThreadQosPolicy qos, bool refill)
        {
            auto& lane = lanes[channel];
            policy_changed[channel].store(false, std::memory_order_relaxed);
            lane.parallel_svc = { lane.runtime->kernel.get(), qos, &policy_changed[channel] };
            lane.execution.cpu->set_parallel_svc_handler({ ParallelSvcContext::invoke, &lane.parallel_svc });
            try {
                coordinator.submit_async(channel, lane.execution);
            } catch (...) {
                lane.execution.cpu->set_parallel_svc_handler({});
                throw;
            }
            lane.in_flight = true;
            lane.runtime->worker_processors = std::uint64_t { 1 } << channel;
            ++active;
            ++in_flight;
            performance_counters().record_async_dispatch(in_flight, refill && in_flight > 1);
        }

        void collected(std::size_t channel)
        {
            --in_flight;
            auto& lane = lanes[channel];
            lane.execution.cpu->set_parallel_svc_handler({});
            lane.in_flight = false;
            ready_mask |= std::uint64_t { 1 } << channel;
        }

        void quiesce_process(std::uint32_t pid, bool wait = true)
        {
            if (!active)
                return;
            for (std::size_t i = 0; i < lanes.size(); ++i) {
                auto& lane = lanes[i];
                if (!lane.in_flight || lane.scheduled.thread.process != pid)
                    continue;
                coordinator.interrupt_channel(i);
                if (wait) {
                    coordinator.wait_channel(i);
                    collected(i);
                }
            }
        }

        void interrupt_for_suspend(std::uint32_t pid)
        {
            if (!active)
                return;
            // A target can be waiting for the caller's mach_mutex.
            quiesce_process(pid, /*wait=*/false);
            pending_suspend_quiesces.push_back(pid);
        }

        void finish_suspend_quiesces()
        {
            // Joined lanes stay active and take_ready_lane returns them for
            // ordinary ordered commit, without reentering a peer kernel.
            while (!pending_suspend_quiesces.empty()) {
                const auto pid = pending_suspend_quiesces.back();
                pending_suspend_quiesces.pop_back();
                quiesce_process(pid, /*wait=*/true);
            }
        }

        void drain()
        {
            request_drain();
            coordinator.drain_all(completed);
            for (auto channel : completed)
                collected(channel);
        }

        PreparedGuestSlice* take_ready_lane()
        {
            if (!ready_mask)
                return nullptr;
            // Preserve the lowest-channel-first commit order, even when
            // dispatching an SVC synchronously joins a lower-numbered peer.
            const auto channel = static_cast<std::size_t>(std::countr_zero(ready_mask));
            ready_mask &= ready_mask - 1;
            auto& lane = lanes[channel];
            lane.runtime->worker_processors = 0;
            return &lane;
        }

        void wait_until(std::chrono::steady_clock::time_point deadline)
        {
            if (active > in_flight)
                return;
            if (draining) {
                drain();
            } else {
                coordinator.wait_any(deadline, completed);
                for (auto channel : completed)
                    collected(channel);
            }
        }
    };

    using PollDirtySet = EventPollGate::DirtySet;

    // A producer racing a clean load leaves its flag set for the next pass.
    // Avoid taking write ownership of the shared dirty line on every turn.
    bool consume_poll_flag(std::atomic_bool& flag)
    {
        return flag.load(std::memory_order_acquire) &&
            flag.exchange(false, std::memory_order_acq_rel);
    }

    // Only the control owner changes lane membership. A completed lane keeps
    // its dispatch storage until the entire pending commit suffix is consumed.
    class NativeAsyncLanes {
        struct Lane {
            Runtime* owner {};
            std::atomic_bool policy_changed {};
            XnuThreadQosPolicy qos {};
            std::optional<PreparedGuestSlice> slice;
            execution::NativeDispatch dispatch;
            execution::NativeTurnTiming timing;
        };
        GuestExecutionCoordinator& coordinator_;
        NativeProcessRuntime& native_;
        XnuScheduler& scheduler_;
        PollDirtySet* poll_dirty_;
        std::vector<Lane> lanes_;
        std::vector<std::size_t> completed_;
        std::span<PreparedGuestSlice>& pending_;
        std::size_t outstanding_ {};
        Runtime* direct_owner_ {};
        std::chrono::steady_clock::time_point refill_deadline_ {};
        std::uint64_t direct_reads_ {}, direct_writes_ {};

        void collect(std::size_t index, std::chrono::steady_clock::time_point now)
        {
            auto& lane = lanes_[index];
            auto& vm = *std::exchange(lane.owner, nullptr);
            vm.worker_processors &= ~(std::uint64_t { 1 } << lane.slice->scheduled.processor);
            if (vm.event_delivery_pending && poll_dirty_ && !has_active_lane(vm)) {
                const auto slot = vm.kernel->event_poll_slot();
                if (slot < PollDirtySet::capacity)
                    poll_dirty_->words[slot / 64].fetch_or(
                        std::uint64_t { 1 } << (slot % 64), std::memory_order_release);
            }
            --outstanding_;
            vm.last_native_run = now;
            native_.completed(lane.dispatch);
            const auto cursor = ready.size() - pending_.size();
            native_.account_calls(*vm.kernel, lane.slice->execution);
            if (lane.dispatch.timing)
                native_.report_turn(lane.slice->scheduled.thread.process, lane.slice->execution);
            ready.push_back(std::move(*lane.slice));
            pending_ = std::span(ready).subspan(cursor);
        }

        void collect_completed()
        {
            if (completed_.empty())
                return;
            // The idle trim clock tracks the collection of this whole batch.
            const auto now = std::chrono::steady_clock::now();
            for (auto index : completed_)
                collect(index, now);
        }

    public:
        std::vector<PreparedGuestSlice> ready;

        NativeAsyncLanes(GuestExecutionCoordinator& coordinator, NativeProcessRuntime& native,
            XnuScheduler& scheduler, std::size_t count, std::span<PreparedGuestSlice>& pending,
            PollDirtySet* poll_dirty)
            : coordinator_(coordinator), native_(native), scheduler_(scheduler),
              poll_dirty_(poll_dirty), lanes_(count), pending_(pending)
        {
            // At most eight contexts per lane. Appending a targeted completion
            // during dispatch must never invalidate the current commit.
            ready.reserve(count * 8 + 1);
            completed_.reserve(count);
        }

        ~NativeAsyncLanes()
        {
            // Exception unwinding must join before request or CPU destruction.
            if (outstanding_)
                coordinator_.drain_all(completed_);
        }

        std::size_t outstanding() const { return outstanding_; }
        std::size_t available() const { return lanes_.size() - outstanding_; }

        void set_direct_owner(Runtime* vm) { direct_owner_ = vm; }

        void start_direct_turn()
        {
            if (!outstanding_)
                return; // No peers can be admitted during the direct turn.
            direct_reads_ = direct_owner_->memory->native_shared_read_mask();
            direct_writes_ = direct_owner_->memory->native_shared_write_mask();
            refill_deadline_ = std::chrono::steady_clock::now() + std::chrono::microseconds { 250 };
        }

        // An immediate or deferred mapping RPC can add an alias after admission.
        // Join conflicting peers (and same-VM siblings) before the next guest instruction.
        void quiesce_conflicts(const Runtime& vm, std::uint64_t prev_reads, std::uint64_t prev_writes)
        {
            if (!outstanding_)
                return;
            const auto& memory = *vm.memory;
            const auto reads = memory.native_shared_read_mask();
            const auto writes = memory.native_shared_write_mask();
            if ((reads & ~prev_reads) || (writes & ~prev_writes)) {
                for (const auto& lane : lanes_)
                    if (lane.owner && (lane.owner == &vm ||
                            memory.native_shared_conflicts_with(*lane.owner->memory)))
                        quiesce_all_lanes(*lane.owner);
            }
        }

        void recheck_direct_mappings()
        {
            if (!direct_owner_ || !outstanding_)
                return;
            const auto& memory = *direct_owner_->memory;
            const auto reads = memory.native_shared_read_mask();
            const auto writes = memory.native_shared_write_mask();
            const auto prev_reads = std::exchange(direct_reads_, reads);
            const auto prev_writes = std::exchange(direct_writes_, writes);
            quiesce_conflicts(*direct_owner_, prev_reads, prev_writes);
        }

        bool refill_due() const
        {
            return direct_owner_ && outstanding_ && coordinator_.has_completed_async() &&
                std::chrono::steady_clock::now() >= refill_deadline_;
        }

        bool eligible(const Runtime& vm) const
        {
            if (direct_owner_ && (direct_owner_->memory == vm.memory ||
                    vm.memory->native_shared_conflicts_with(*direct_owner_->memory)))
                return false;
            if (!outstanding_)
                return true;
            // An idle VM's mappings are stable until the next control
            // operation. With no shared aliases it cannot conflict with any
            // worker. Active siblings still need the same-VM checks below.
            if (!vm.worker_processors && !vm.memory->native_shared_write_mask() &&
                !vm.memory->native_shared_read_mask())
                return true;
            for (const auto& lane : lanes_)
                if (lane.owner && (lane.owner->memory == vm.memory
                        ? (vm.pending_exec || vm.event_delivery_pending || !lane.dispatch.same_vm)
                        : vm.memory->native_shared_conflicts_with(*lane.owner->memory)))
                    return false;
            return true;
        }

        bool has_active_lane(const Runtime& vm) const
        {
            return outstanding_ && vm.worker_processors != 0;
        }

        void invalidate_policy(const Runtime& vm)
        {
            for (auto& lane : lanes_)
                if (lane.owner == &vm)
                    lane.policy_changed.store(true, std::memory_order_release);
        }

        void interrupt_all_lanes(const Runtime& vm)
        {
            for (std::size_t i = 0; i < lanes_.size(); ++i)
                if (lanes_[i].owner == &vm)
                    coordinator_.interrupt_channel(i);
        }

        void quiesce_all_lanes(const Runtime& vm)
        {
            if (!has_active_lane(vm))
                return;
            interrupt_all_lanes(vm);
            for (std::size_t i = 0; i < lanes_.size(); ++i)
                if (lanes_[i].owner == &vm) {
                    native_.quiesced();
                    coordinator_.wait_channel(i);
                    collect(i, std::chrono::steady_clock::now());
                }
        }

        void submit(std::span<PreparedGuestSlice> slices, std::size_t offset = 0)
        {
            std::size_t index = 0;
            for (std::size_t first = 0; first < slices.size(); ++index) {
                if (index == lanes_.size())
                    throw std::logic_error { "native admission exceeded peer capacity" };
                if (lanes_[index].owner)
                    continue;
                auto& lane = lanes_[index];
                auto* vm = slices[first].runtime;
                auto& slice = lane.slice.emplace(std::move(slices[first]));
                lane.dispatch = native_.take_dispatch(offset + first);
                auto& dispatch = lane.dispatch;
                auto& request = slice.execution;
                request.native_dispatch = &dispatch;
                if (dispatch.timing) {
                    lane.timing = {};
                    dispatch.timing = &lane.timing;
                }
                vm->kernel->prepare_thread_entry(*request.cpu, dispatch.entry);
                if (!dispatch.same_vm)
                    dispatch.slot = 0;
                else
                    dispatch.interrupt_callback = std::make_shared<execution::NativeInterrupt>();
                lane.qos = scheduler_.find_info(slice.scheduled.thread)->requested_qos;
                lane.policy_changed.store(false, std::memory_order_relaxed);
                // Lane storage is fixed. The owner moves the slice only after
                // joining this channel, so the callable needs just one pointer.
                dispatch.entry.service = [&lane](std::uint32_t svc) {
                    const auto& current = *lane.slice;
                    return current.runtime->kernel->try_thread_dispatch(*current.execution.cpu, svc,
                        lane.policy_changed.load(std::memory_order_acquire)
                            ? std::nullopt : std::optional { lane.qos });
                };
                if (vm->pending_exec) {
                    request.result.reason = request.cpu->consume_requested_halt_reason();
                    // A completed image load has no runner request to count
                    // or retire. Commit it through the same ordered suffix.
                    const auto cursor = ready.size() - pending_.size();
                    ready.push_back(std::move(*lane.slice));
                    pending_ = std::span(ready).subspan(cursor);
                } else {
                    coordinator_.submit_async(index, request);
                    lane.owner = vm;
                    vm->worker_processors |= std::uint64_t { 1 } << slice.scheduled.processor;
                    native_.submitted(++outstanding_);
                }
                ++first;
            }
        }

        void try_collect()
        {
            if (!outstanding_)
                return;
            coordinator_.try_collect_completed(completed_);
            collect_completed();
        }

        void wait(std::chrono::steady_clock::time_point deadline)
        {
            coordinator_.wait_any(deadline, completed_);
            collect_completed();
        }

        void drain()
        {
            for (std::size_t i = 0; i < lanes_.size(); ++i)
                if (lanes_[i].owner)
                    coordinator_.interrupt_channel(i);
            coordinator_.drain_all(completed_);
            collect_completed();
        }
    };

} // namespace

void EmulatorSession::run()
{
    if (started_)
        throw std::logic_error { "an emulator session can only run once" };
    started_ = true;
    name_runtime_thread("ilemu-control");
    const auto& options = options_;
    auto& host = host_;
    auto& output = output_;
    const bool native_a32 = options.executor_backend == "native-a32";
    if (native_a32) {
        if (!options.executor_factory)
            throw std::invalid_argument { "native-a32 requires a runner executor" };
        if (options.ticks)
            throw std::invalid_argument { "native-a32 does not support --ticks because the runner does not count retired instructions" };
        if (options.gdb_port || options.gdb_socket || options.watch_address)
            throw std::invalid_argument { "native-a32 does not support GDB or memory write watchpoints" };
    }
    if (host.stop_requested())
        return;
    if (options.rootfs.empty())
        throw std::invalid_argument { "boot requires a firmware rootfs" };
    const auto darwin_configuration = resolve_darwin_configuration(
        options.rootfs, options.ios_build);
    if (darwin_configuration.version_source == FirmwareSource::Unresolved) {
        throw std::runtime_error {
            "cannot select Darwin/ABI configuration: firmware iOS build is " +
            (darwin_configuration.version_source_detail.empty()
                    ? std::string { "missing" }
                    : "unsupported (" +
                          darwin_configuration.version_source_detail + ")") +
            "; provide a supported iOS build code"
        };
    }
    const auto guest_architecture =
        arm_architecture_for_model(options.device.processor.model);
    if (guest_architecture == ArmArchitectureVersion::Armv8) {
        const auto binary =
            RootfsPathResolver { options.rootfs }.resolve(options.binary);
        if (select_process_image_abi(binary, guest_architecture) ==
            ProcessImageAbi::Arm64) {
            run_arm64_session(options, darwin_configuration, host, output);
            return;
        }
    }
    host.initialize_graphics();
    const auto& rootfs = options.rootfs;
    const auto host_cache = options.host_cache.empty()
                                ? default_host_cache_directory(rootfs)
                                : options.host_cache;
    const auto catalog_manifest = options.catalog.value_or(
        (host_cache / "executable-catalog.bin").string());
    auto device = options.device;
    device.input.system_gestures.unlock_interaction =
        darwin_configuration.unlock_interaction;
    const auto& darwin_version = darwin_configuration.version;
    prepare_factory_data_volume(rootfs);
    try {
        prepare_legacy_application_containers(rootfs, darwin_version);
    } catch (const std::runtime_error& error) {
        output.line("[device-state] legacy application preparation: " +
            std::string { error.what() });
    }
    const auto native_thread_qos = resolve_pthread_contract(darwin_version).supports_bsdthread_ctl;
    std::optional<SessionCatalog> session_catalog;
    if (use_session_catalog(native_a32, options.catalog.has_value()))
        session_catalog.emplace(rootfs,
            guest_architecture, catalog_manifest,
            output, options.catalog || options.jit_profile_mode != JitProfileMode::Off
                        ? SessionCatalog::Population::FullTree
                        : SessionCatalog::Population::OnDemand);
    if (host.stop_requested())
        return;
    const auto gles_backend = options.gles_backend;
    configure_gles_pipeline_cache(host_cache / "vulkan-pipeline-cache.bin");
    configure_gles_backend(gles_backend);
    const auto binary = options.binary;
    const auto initial_arguments = options.initial_arguments();
    if (const auto display_size = options.display_geometry) {
        const auto profile_display = device.screen.panel;
        device.screen.panel = *display_size;
        // Preserve the explicit Retina split when a native framebuffer size is
        // overridden. Legacy profiles have one geometry, so their diagnostic
        // display-size option keeps the historical window/input behavior.
        if (device.screen.user_interface.width == profile_display.width &&
            device.screen.user_interface.height == profile_display.height) {
            device.screen.user_interface = device.screen.panel;
        }
    }
    output.line(
        "[device] product=" + std::string { device.identity.product_type } +
        " display=" + std::to_string(device.screen.panel.width) + "x" +
        std::to_string(device.screen.panel.height) +
        " ui=" + std::to_string(device.screen.user_interface.width) + "x" +
        std::to_string(device.screen.user_interface.height));
    output.line(
        "[abi] contract=" + std::string { darwin_configuration.version_name } +
        " source=" +
        std::string {
            darwin_version_source_name(darwin_configuration.version_source) } +
        " detail=" + darwin_configuration.version_source_detail);
    const auto configured_device_state = configure_session_device_state(rootfs,
        options.activation, guest_architecture, darwin_configuration.activation,
        device.identity, output);
    const auto& lockdown_capabilities =
        configured_device_state.lockdown_capabilities;
    const auto activation_override = configured_device_state.activation_override;
    const auto ticks_option = options.ticks;
    const auto bounded_execution = ticks_option.has_value();
    const auto device_time_policy =
        bounded_execution ? DeviceTimePolicy::DeterministicExecution
                          : DeviceTimePolicy::HostMappedInteractive;
    const auto ticks = ticks_option ? *ticks_option
                                    : std::numeric_limits<std::uint64_t>::max();
    const bool disable_scheduler_preemption =
        native_a32 || options.disable_scheduler_preemption;
    if (!native_a32) {
        output.line("[jit] compilation-mode=" +
            std::string { jit_compilation_mode_name(options.jit_compilation_mode) });
    }
    const bool jit_observer_only = !native_a32 && options.jit_observer_only;
    const auto jit_profile_mode = native_a32 ? JitProfileMode::Off : options.jit_profile_mode;
    const auto jit_catalog_warming_mode = options.jit_catalog_warming;
    const bool profile_enabled = jit_profile_mode != JitProfileMode::Off;
    const bool profile_recording_enabled =
        jit_profile_records(jit_profile_mode);
    const bool profile_loading_enabled = jit_profile_loads(jit_profile_mode);
    const bool profile_saving_enabled = jit_profile_saves(jit_profile_mode);
    const bool profile_precompile_enabled =
        jit_profile_precompiles(jit_profile_mode);
    const bool startup_profile_enabled =
        jit_profile_startup_work(jit_profile_mode);
    const bool idle_profile_enabled = jit_profile_idle_work(jit_profile_mode);
    const bool profile_background_warming_enabled = idle_profile_enabled;
    // Adaptive mode learns and reuses the current interactive working set only
    // on actual demand. Predictive Native imports and Portable persistence are
    // explicit idle/startup experiments: their host work must not become a
    // default foreground-launch tenant merely because a profile is present.
    const bool profile_offline_warming_enabled =
        jit_profile_mode == JitProfileMode::Idle;
    const auto startup_profile_blocks = options.startup_profile_blocks;
    const auto startup_profile_budget_us = options.startup_profile_budget_us;
    if (!native_a32) {
        if (startup_profile_blocks == 0 || startup_profile_budget_us == 0)
            throw std::invalid_argument { "JIT startup budgets must be positive" };
        if (startup_profile_blocks > 64U) {
            throw std::runtime_error {
                "--jit-startup-profile-blocks must be in the range 1..64"
            };
        }
        output.line(
            std::string { "[jit-profile] mode=" } +
            std::string { jit_profile_mode_name(jit_profile_mode) } +
            " record=" + (profile_recording_enabled ? "enabled" : "disabled") +
            " load=" + (profile_loading_enabled ? "enabled" : "disabled") +
            " save=" + (profile_saving_enabled ? "enabled" : "disabled") +
            " idle=" + (idle_profile_enabled ? "enabled" : "disabled") +
            " offline=" +
            (profile_offline_warming_enabled ? "enabled" : "disabled") +
            " startup-sync=" + (startup_profile_enabled ? "enabled" : "disabled") +
            " catalog-warming=" +
            std::string {
                jit_catalog_warming_mode_name(jit_catalog_warming_mode) } +
            " blocks=" + std::to_string(startup_profile_blocks) +
            " budget-us=" + std::to_string(startup_profile_budget_us));
    }
    if (disable_scheduler_preemption) {
        output.line("[scheduler] semantic-preemption=disabled "
                    "host-cooperation=enabled");
    }
    const auto default_processor_count =
        static_cast<std::size_t>(device.processor.topology.logical_cpu_count);
    if (!device.processor.topology.valid()) {
        throw std::runtime_error {
            "device profile has invalid guest CPU topology"
        };
    }
    const auto cpu_model = make_arm_cpu_model(
        device.processor.model, device.processor.frequency_hz());
    const auto guest_ticks_per_second = cpu_model->ticks_per_second();
    GuestTickClock guest_tick_clock { guest_ticks_per_second };
    const auto host_concurrency =
        std::max<unsigned>(1U, std::thread::hardware_concurrency());
    const auto explicit_processor_count = options.cores;
    const auto guest_processor_count =
        native_a32 ? NativeProcessRuntime::guest_processors(default_processor_count,
            host_concurrency, explicit_processor_count)
                   : explicit_processor_count.value_or(default_processor_count);
    if (guest_processor_count == 0 ||
        guest_processor_count > maximum_virtual_processors) {
        throw std::runtime_error { "--cores must be in the range 1.." +
                                   std::to_string(maximum_virtual_processors) };
    }
    if (explicit_processor_count) {
        const auto monitor_warning = native_a32 ? "" :
            " warning=\"--cores overrides the device topology\"";
        output.line(
            "[cpu] mode=stress/dev cores=" +
            std::to_string(guest_processor_count) +
            " profile-cores=" + std::to_string(default_processor_count) + monitor_warning);
    } else {
        output.line(
            std::string(guest_processor_count == default_processor_count
                ? "[cpu] mode=faithful guest-cores=" : "[cpu] mode=native guest-cores=") +
            std::to_string(guest_processor_count) + " physical-cores=" +
            std::to_string(device.processor.topology.physical_core_count) +
            " topology-cache-id=" +
            std::to_string(device.processor.topology.cache_topology_id));
    }
    const auto initial_host_memory = native_a32
        ? HostMemoryBudgetSnapshot { } : host.memory_budget_snapshot();
    auto configured_jit_code_cache_size = native_a32 ? 0U
        : options.jit_cache_bytes
            ? *options.jit_cache_bytes
            : adaptive_jit_code_cache_size(initial_host_memory);
    auto jit_cache_budget = native_a32 ? JitCodeCacheBudget { }
        : jit_code_cache_budget(options.jit_cache_budget_bytes,
            initial_host_memory, device.memory.ram_bytes);
#if defined(__ANDROID__)
    constexpr std::size_t android_mib = 1024U * 1024U;
    const auto host_mib = effective_host_memory_limit(initial_host_memory).value_or(0) / android_mib;
    const auto live_cap = host_mib < 5120 ? 384U : host_mib <= 7168 ? 576U : 896U;
    configured_jit_code_cache_size = std::min(configured_jit_code_cache_size, 64U * android_mib);
    jit_cache_budget.total_bytes = std::min(jit_cache_budget.total_bytes, live_cap * android_mib);
#endif
    if (!native_a32) {
        output.line("[jit] code-cache-mib=" +
                    std::to_string(configured_jit_code_cache_size / 1024U / 1024U));
        output.line(
            "[jit] host-memory physical-mib=" +
            std::to_string(
                jit_cache_budget.memory.physical_bytes / bytes_per_mebibyte) +
            " available-mib=" +
            std::to_string(
                jit_cache_budget.memory.available_bytes / bytes_per_mebibyte) +
            " rss-mib=" +
            std::to_string(jit_cache_budget.memory.rss_bytes / bytes_per_mebibyte) +
            " cgroup-limit-mib=" +
            (!jit_cache_budget.memory.cgroup_limit_known
                    ? std::string { "unlimited" }
                    : std::to_string(jit_cache_budget.memory.cgroup_limit_bytes /
                                     bytes_per_mebibyte)) +
            " cgroup-current-mib=" +
            std::to_string(
                jit_cache_budget.memory.cgroup_current_bytes / bytes_per_mebibyte) +
            " budget-source=" +
            (jit_cache_budget.explicit_override ? "explicit" : "adaptive") +
            " physical-state=" +
            (jit_cache_budget.memory.physical_known ? "known" : "unavailable") +
            " available-state=" +
            (jit_cache_budget.memory.available_known ? "known" : "unavailable") +
            " rss-state=" +
            (jit_cache_budget.memory.rss_known ? "known" : "unavailable") +
            " cgroup-limit-state=" +
            (jit_cache_budget.memory.cgroup_limit_known ? "known" : "unavailable") +
            " cgroup-current-state=" +
            (jit_cache_budget.memory.cgroup_current_known ? "known"
                                                          : "unavailable") +
            " pressure=" +
            std::string { host_memory_pressure_name(jit_cache_budget.memory) } +
            " total-budget-mib=" +
            std::to_string(jit_cache_budget.total_bytes / bytes_per_mebibyte));
    }
    static thread_local bool control_owner;
    GuestExecutionCoordinator::CpuTimeSource thread_cpu_time;
    if (!native_a32 && device_time_policy == DeviceTimePolicy::HostMappedInteractive)
        thread_cpu_time = [&host] {
            static thread_local bool named;
            if (!named && !control_owner) {
                name_runtime_thread("ilemu-jit");
                named = true;
            }
            return host.thread_cpu_time_nanoseconds();
        };
    const bool native_turn_timing = native_a32 &&
        performance_counters().cpu_source_diagnostics_configured();
    const bool async_native = native_a32 && host_concurrency > 1 && guest_processor_count > 1 &&
        !options.gdb_port && !options.gdb_socket;
    const auto execution_channel_count = async_native
        ? std::min<std::size_t>(host_concurrency - 1, NativeProcessRuntime::max_host_lanes - 1)
        : native_a32 ? 1U : guest_processor_count;
    auto guest_execution_coordinator =
        std::make_unique<GuestExecutionCoordinator>(execution_channel_count,
            native_turn_timing ? GuestExecutionCoordinator::CpuTimeSource {
                [&host] { return host.thread_cpu_time_nanoseconds(); } } : thread_cpu_time);
    const auto cpu_time_ticks = [&](std::uint64_t nanoseconds) {
        return duration_to_guest_ticks(nanoseconds / options.time_dilation,
            1'000'000'000U, guest_ticks_per_second);
    };
    const auto quantum_elapsed_ticks = [&](const GuestExecutionRequest& request) {
        return native_a32 ? std::uint64_t { 0 }
            : thread_cpu_time ? cpu_time_ticks(request.cpu_time_ns)
                               : request.result.ticks_consumed;
    };
    const auto network_policy = options.network;
    const auto airport_configuration = NetworkPreferencesAirport {
        .interface_name = "en0",
        .mac_address = wifi_interface_mac_address,
        .ipv4 =
            NetworkPreferencesIpv4 {
                .address = virtual_network::client_address,
                .netmask = virtual_network::netmask,
                .gateway = virtual_network::gateway_address,
                .dns_servers = { virtual_network::dns_proxy_address },
            },
        .default_network_ssid = virtual_network::access_point_ssid,
    };
    NetworkPreferencesResult network_preferences;
    if (network_policy == HostNetworkPolicy::Disabled) {
        output.line("[device-state] airport-service=hidden");
    } else {
        network_preferences =
            ensure_network_preferences(rootfs, airport_configuration);
        output.line("[device-state] airport-service=" +
                    (network_preferences.service_identifier.empty()
                            ? std::string { "unavailable" }
                            : network_preferences.service_identifier) +
                    " path=" + network_preferences.path.string() +
                    " supported=" +
                    std::to_string(network_preferences.supported) +
                    " changed=" +
                    std::to_string(network_preferences.changed));
    }
    if (options.quiet_output)
        output.set_verbose(false);
    std::unique_ptr<DisplayPresenter> display_presenter;
    std::unique_ptr<FrameFilePresenter> frame_file_presenter;
    std::unique_ptr<TouchReplay> touch_replay;
    std::unique_ptr<ControlChannel> live_control;
    std::vector<LiveControlCommand> pending_control_commands;
    bool control_stop_requested = false;
    const auto debug_stop_requested = [&]() {
        if (live_control) {
            for (auto& command : live_control->poll()) {
                if (command.kind == LiveControlCommandKind::Quit)
                    control_stop_requested = true;
                else
                    pending_control_commands.push_back(std::move(command));
            }
        }
        return control_stop_requested || host.stop_requested();
    };
    LiveButtonScheduler live_button_scheduler;
    LiveTouchScheduler live_touch_scheduler;
    struct TransitionAttribution {
        std::mutex mutex;
        std::atomic<bool> internal_stability_active { false };
        std::uint64_t next_transition_id { };
        std::uint64_t active_transition_id { };
        bool awaiting_first_submission { };
        bool internal_stability_marker_emitted { };
        bool stability_baseline_set { };
        std::uint64_t input_complete_nanoseconds { };
        std::uint64_t first_submission_sequence { };
        std::uint64_t latest_content_revision { };
        std::uint64_t stability_baseline_vsync_pulses { };
        std::uint64_t stability_baseline_display_time { };
        std::uint64_t stability_observation_count { };
        std::uint64_t stability_content_reset_count { };
        std::uint64_t stability_last_observed_content_revision { };
        std::uint64_t stability_last_observed_vsync_pulses { };
    } transition_attribution;
    std::optional<std::string> pending_touch_input_completion;
    std::optional<std::string> pending_button_input_completion;
    if (options.windowed) {
        display_presenter = host.create_display(device);
        if (!display_presenter)
            throw std::runtime_error {
                "host did not provide a display presenter"
            };
        if (const auto presenter =
                display_presenter->vulkan_presenter_configuration()) {
            configure_gles_vulkan_presenter(*presenter);
        }
    }
    auto gles_renderer = shared_gles_renderer();
    if (display_presenter)
        display_presenter->set_host_graphics(gles_renderer);
    output.line(
        "[gles] requested=" + std::string { gles_backend_name(gles_backend) } +
        " renderer=\"" + std::string { gles_renderer->name() } +
        "\" accelerated=" + std::to_string(gles_renderer->accelerated()) +
        " hardware-accelerated=" +
        std::to_string(gles_renderer->hardware_accelerated()) +
        " software-fallback=" +
        (gles_renderer->software_fallback_allowed() ? "allowed" : "disabled") +
        " direct-present=" +
        (gles_renderer->native_presentation_available() ? "yes" : "no"));
    struct RendererLifetime {
        std::shared_ptr<GlesRenderer>& renderer;
        DisplayPresenter* display;
        ~RendererLifetime()
        {
            if (display)
                display->set_host_graphics({ });
            renderer.reset();
            shutdown_gles_renderer();
        }
    } renderer_lifetime { gles_renderer, display_presenter.get() };
#if defined(__ANDROID__)
    // Create the render thread before the native control owner narrows its
    // affinity. A spinning consumer must let its producer run concurrently.
    enable_gles_worker_spin(native_a32 && display_presenter && gles_renderer->accelerated());
#else
    enable_gles_worker_spin(display_presenter && gles_renderer->accelerated());
#endif
    if (const auto path = options.frame_output) {
        frame_file_presenter = std::make_unique<FrameFilePresenter>(*path);
    }
    auto display_state = std::make_shared<DisplayState>(device.screen.panel,
        std::chrono::nanoseconds {
            iokit_abi::display_vsync::period_absolute_time });
    std::vector<std::uint32_t> boot_pixels;
    const std::filesystem::path boot_logo_paths[] {
        options.boot_logo.value_or(std::filesystem::path { }),
        host_cache / "boot-logos" / device.identity.product_type /
            (darwin_configuration.identity.build_version + ".png"),
    };
    for (const auto& path : boot_logo_paths) {
        if (path.empty())
            continue;
        try {
            if (!std::filesystem::exists(path))
                continue;
            boot_pixels = BootLogo::load(path, device.screen.panel);
            output.marker("[boot] logo-loaded " + path.string());
            break;
        } catch (const std::exception& error) {
            output.marker("[boot] logo-unavailable " + path.string() + ": " +
                          error.what());
        }
    }
    if (boot_pixels.empty()) {
        boot_pixels = BootLogo::placeholder(
            device.screen.panel, device.screen.user_interface);
        output.marker("[boot] logo-source=built-in-placeholder");
    }
    // The bootloader's panel contents are already live when the kernel starts.
    display_state->set_boot_logo(std::move(boot_pixels));
    if (display_presenter) {
        auto frame = display_state->capture_frame();
        frame.panel_refresh = true;
        display_presenter->present(std::move(frame));
        display_presenter->flush_presentation();
    } else if (frame_file_presenter) {
        frame_file_presenter->present(display_state->capture_frame());
    }
    if (const auto path = options.touch_replay) {
        touch_replay = std::make_unique<TouchReplay>(*path);
    }
    if (options.control_enabled) {
        live_control = host.create_control(device);
        if (!live_control)
            throw std::runtime_error {
                "host did not provide a control channel"
            };
        output.marker("[control] ready; use help for commands");
    }
    // The callback is host-only and is unregistered before either adapter is
    // destroyed. Its mutex serializes unregister with an in-flight publisher.
    std::mutex host_activity_mutex;
    std::condition_variable host_activity_changed;
    std::atomic_uint64_t host_activity_generation { 1 };
    std::atomic_uint64_t urgent_host_generation { 1 };
    enum class HostWait { None, Display, Control, Condition };
    auto host_wait = HostWait::None;
    std::atomic_uint64_t peer_activity_generation { 1 };
    const auto wake_host = [&host_activity_mutex, &host_activity_changed,
        &host_activity_generation, &host_wait, display = display_presenter.get(), control = live_control.get(),
            execution = guest_execution_coordinator.get()] {
            HostWait waiting;
            {
                std::lock_guard lock { host_activity_mutex };
                ++host_activity_generation;
                waiting = std::exchange(host_wait, HostWait::None);
            }
            execution->notify_host_completion();
            if (waiting == HostWait::Display)
                display->wake_event_wait();
            else if (waiting == HostWait::Control)
                control->wake_event_wait();
            else if (waiting == HostWait::Condition)
                host_activity_changed.notify_one();
        };
    // GLES tickets wake the host wait loop but do not identify a runnable
    // peer. The active continuation observes its own ticket directly.
    const auto urgent_host_wake = [&urgent_host_generation, wake_host] {
        urgent_host_generation.fetch_add(1, std::memory_order_release);
        wake_host();
    };
    set_gles_completion_wake(urgent_host_wake);
    const auto host_completion_wake = [&peer_activity_generation, wake_host] {
        peer_activity_generation.fetch_add(1, std::memory_order_release);
        wake_host();
    };
    HostSocketEvents::instance().set_wake(host_completion_wake);
    struct CompletionWakeLifetime {
        ~CompletionWakeLifetime()
        {
            HostSocketEvents::instance().set_wake({ });
            set_gles_completion_wake({ });
        }
    } completion_wake_lifetime;
    const auto gdb_port = options.gdb_port;
    const bool gdb_enabled = gdb_port.has_value() || options.gdb_socket.has_value();
    const auto watch_address = options.watch_address;
    const auto baseband_input_path = options.baseband_input;
    const auto baseband_output_path = options.baseband_output;
    std::optional<std::ofstream> baseband_capture_stream;
    std::uint64_t baseband_capture_bytes { };
    if (baseband_output_path) {
        baseband_capture_stream.emplace(
            *baseband_output_path, std::ios::binary | std::ios::trunc);
        if (!*baseband_capture_stream) {
            throw std::runtime_error { "cannot open baseband capture output: " +
                                       *baseband_output_path };
        }
    }
    const auto baseband_input =
        baseband_input_path
            ? bsd::baseband_device::load_replay_file(*baseband_input_path)
            : std::vector<std::byte> { };
    // A replay input is the only fixture that supplies a device-side transport
    // contract. Without one, retain the common Offline/no-modem policy so a
    // missing radio cannot block the rest of the system.
    device.baseband.transport = baseband_input_path ? BasebandTransport::Virtual
                                                    : device.baseband.transport;

    auto initial_memory = std::make_unique<AddressSpace>();
    initial_memory->set_parallel_access(native_a32 || guest_processor_count > 1);
    const auto pie_floor = native_a32 ? execution::native_a32::low_address_limit : 0U;
    ProcessLoader loader { rootfs, *initial_memory, guest_architecture,
        session_catalog ? session_catalog->index() : nullptr, darwin_version, pie_floor };
    std::vector<std::string> initial_environment {
        "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/var/root", "SHELL=/bin/sh"
    };
    auto process =
        loader.load(binary, std::move(initial_arguments), initial_environment);
    if (native_a32)
        initial_memory->set_native_image_probe_address(process.main_header);
    // Dynarmic's global monitor indexes reservations by processor id. Reserve
    // disjoint ranges for boot-created Guest processes so same-address shared
    // mappings can invalidate reservations across process boundaries.
    Dynarmic::ExclusiveMonitor shared_exclusive_monitor {
        maximum_shared_monitor_slots
    };
    auto shared_exclusive_address_resolver =
        std::make_shared<GuestExclusiveAddressResolver>();
    std::size_t next_shared_monitor_slot { };
    const auto allocate_shared_monitor_slots = [&]() {
        if (guest_processor_count >
            maximum_shared_monitor_slots - next_shared_monitor_slot) {
            throw std::runtime_error {
                "shared exclusive monitor processor capacity exhausted"
            };
        }
        const auto base = next_shared_monitor_slot;
        next_shared_monitor_slot += guest_processor_count;
        return base;
    };
    auto jit_code_cache_governor = options.executor_factory
        ? JitCodeCacheGovernor { configured_jit_code_cache_size,
              jit_cache_budget.total_bytes, options.executor_factory.cache_layout() }
        : JitCodeCacheGovernor { configured_jit_code_cache_size,
              jit_cache_budget.total_bytes };
    if (!native_a32) {
        jit_code_cache_governor.set_pressure_limited(
            host_memory_is_pressured(jit_cache_budget.memory));
        output.line(
            "[jit] global-code-cache-budget-mib=" +
            std::to_string(jit_code_cache_governor.total_budget() / 1024U / 1024U));
        output.line(
            "[jit] shared-slab-map-mib=" +
            std::to_string(jit_code_cache_governor.shared_slab_cap() /
                           1024U / 1024U) +
            " pressure-limited=" +
            std::to_string(jit_code_cache_governor.pressure_limited() ? 1 : 0));
    }
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
    std::shared_ptr<SharedImmutableCodeCache> immutable_code_cache;
    if (!native_a32 && !options.executor_factory && !gdb_enabled) {
        immutable_code_cache = std::make_shared<SharedImmutableCodeCache>();
        immutable_code_cache->slab = std::make_shared<Dynarmic::A32::NativeCodeSlab>();
        immutable_code_cache->reservation = jit_code_cache_governor.reserve_immutable(
            SharedImmutableCodeCache::capacity);
    }
#endif
    RuntimeReaper runtime_reaper;
    std::vector<std::unique_ptr<Runtime>> runtimes;
    const bool native_up = native_a32 && guest_processor_count == 1;
    // Workers are joined before polling. Only atomic dirty notifications
    // cross execution lanes, and topology changes still force a full pass.
    constexpr bool indexed_polling = true;
    const auto poll_dirty = indexed_polling ? std::make_shared<PollDirtySet>() : nullptr;
    EventPollIndex poll_index;
    JitLanePolicy lane_policy { device_time_policy };
    // Appending preserves the existing prefix. Erasure shifts slots and
    // requires a synchronized full pass even if a later spawn restores size.
    std::size_t indexed_runtime_count {};
    bool poll_reindex = true;
    // Consumed independently of poll registration at either clock sync.
    bool sibling_list_changed = true;
    bool jit_classes_dirty = true;
    std::vector<Runtime*> preparing_runtimes;
    std::vector<Runtime*> precompiling_runtimes;
    std::vector<Runtime*> waiting_parents;
    std::optional<std::chrono::steady_clock::time_point> next_retirement;
    bool interaction_throttle_active = false;
    std::uint64_t observed_display_submissions { };
    std::optional<RuntimeJitMemoryAggregate> runtime_jit_memory;
    if (!native_a32 && (performance_counters().enabled() || jit_observer_only))
        runtime_jit_memory.emplace();
    JitPrecompileMemoryStats concurrent_live_current_at_stop { };
    const auto observe_runtime_jit_memory = [&runtime_jit_memory](
                                                Runtime& runtime) {
        if (!runtime_jit_memory || !runtime.cpus ||
            !runtime.cpus->has_execution_resources()) {
            return;
        }
        runtime_jit_memory->observe(static_cast<const void*>(&runtime),
            runtime.cpus->precompile_memory_stats());
    };
    const auto observe_runtime_jit_memory_counted =
        [&runtime_jit_memory, &observe_runtime_jit_memory](Runtime& runtime) {
            if (!runtime_jit_memory)
                return;
            ++runtime_jit_memory->runtime_scan_iterations;
            observe_runtime_jit_memory(runtime);
        };
    std::optional<std::chrono::steady_clock::time_point>
        next_runtime_jit_sample;
    if (runtime_jit_memory && !jit_observer_only) {
        // Observer-only mode is lifecycle-accounted and takes one final atomic
        // snapshot. It must not periodically walk every live Runtime just to
        // produce a diagnostic line whose queue fields are final-state values.
        next_runtime_jit_sample =
            std::chrono::steady_clock::now() + std::chrono::milliseconds { 50 };
    }
    constexpr auto runtime_jit_sample_interval =
        std::chrono::milliseconds { 50 };
    const auto observe_all_runtime_jit_memory = [&]() {
        if (!runtime_jit_memory)
            return;
        runtime_jit_memory->runtime_scan_iterations += runtimes.size();
        for (auto& runtime : runtimes)
            observe_runtime_jit_memory(*runtime);
        next_runtime_jit_sample =
            std::chrono::steady_clock::now() + runtime_jit_sample_interval;
    };
    const auto observe_runtime_jit_memory_if_due = [&]() {
        if (jit_observer_only || !runtime_jit_memory ||
            !next_runtime_jit_sample ||
            std::chrono::steady_clock::now() < *next_runtime_jit_sample) {
            return;
        }
        observe_all_runtime_jit_memory();
    };
    const auto account_runtime_jit_memory =
        [&runtime_jit_memory](Runtime& runtime, bool already_observed = false) {
            if (!runtime_jit_memory || runtime.jit_memory_accounted ||
                !runtime.cpus || !runtime.cpus->has_execution_resources()) {
                return;
            }
            const auto key = static_cast<const void*>(&runtime);
            if (already_observed) {
                runtime_jit_memory->retire(key);
            } else {
                runtime_jit_memory->note_stats_sample();
                runtime_jit_memory->retire(
                    key, runtime.cpus->precompile_memory_stats());
            }
            runtime.jit_memory_accounted = true;
        };
    RuntimeIndex runtime_index;
    std::vector<std::uint32_t> pending_native_trims;
    auto next_native_trim = std::chrono::steady_clock::now();
    std::size_t trim_cursor = 0;
    HostResourceBudget host_resource_budget;
    // Parked Mach threads use no CPU. Keep half the host capacity
    // available for page-ins, process startup and other background work.
    const auto reserved_guest_workers =
        native_a32 ? std::max(1U, host_concurrency / 2U)
                   : std::max<std::size_t>(1U, guest_processor_count);
    const auto spare_host_workers =
        host_concurrency > reserved_guest_workers
            ? static_cast<std::size_t>(host_concurrency) -
                  reserved_guest_workers
            : 0U;
    host_resource_budget.worker_count = std::clamp(
        spare_host_workers, std::size_t { 0 }, maximum_background_workers);
    const auto translation_lanes = native_a32 ? 0U
        : JitWorkScheduler::recommended_translation_lanes(
            host_resource_budget.worker_count);
    if (host_resource_budget.worker_count != 0U) {
        // The core policy reserves at least half of a multi-worker pool for
        // Guest-adjacent services. Host admission accounts concurrent compile
        // wall time as aggregate worker-time while retaining per-task deadline
        // protection.
        host_resource_budget.interactive_compile_budget =
            host_resource_budget.duty_period *
            static_cast<std::int64_t>(translation_lanes);
    }
    const auto execution_worker_counts = native_a32
        ? " coordinator-workers=on-demand native-threads-per-vm=" +
            std::to_string(maximum_guest_threads)
        : " guest-workers-reserved=" + std::to_string(reserved_guest_workers);
    output.line(
        "[host] background-workers=" +
        std::to_string(host_resource_budget.worker_count) +
        " translation-lanes=" + std::to_string(translation_lanes) +
        " host-concurrency=" + std::to_string(host_concurrency) +
        execution_worker_counts);
    HostResourceController host_resources { host_resource_budget };
    auto tiered_execution = !native_a32 && options.jit_tiered_execution
        ? std::make_shared<JitTieredExecution>(host_resources) : nullptr;
    if (!native_a32) {
        output.line(std::string{"[jit-tiered] mode="} + (tiered_execution ? "enabled" : "disabled"));
    }
    const auto report_tiered_statistics = [&] {
        if (!tiered_execution)
            return;
        const auto stats = tiered_execution->statistics();
        output.marker("[jit-tiered] requests=" + std::to_string(stats.requests) +
            " compiled=" + std::to_string(stats.compiled) +
            " ready=" + std::to_string(stats.ready) +
            " interpreted-ticks=" + std::to_string(stats.interpreted_ticks) +
            " interpretation-ns=" + std::to_string(stats.interpretation_nanoseconds) +
            " synchronous-fallbacks=" + std::to_string(stats.synchronous_fallbacks) +
            " demand-jobs=" + std::to_string(stats.demand_requests) +
            " optimized=" + std::to_string(stats.optimized_blocks));
    };
    std::unique_ptr<JitTranslationProfileStore> translation_profiles;
    if (profile_enabled) {
        translation_profiles = std::make_unique<JitTranslationProfileStore>(
            host_cache / "jit-translation-profiles", profile_saving_enabled);
    }
    std::shared_ptr<JitArtifactStore> jit_artifacts;
    if (!native_a32) {
        JitArtifactLimits jit_artifact_limits;
        jit_artifact_limits.resident_bytes = options.artifact_memory_bytes;
#if defined(__ANDROID__)
        const std::size_t artifact_cap = (host_mib < 5120 ? 64U :
            host_mib <= 7168 ? 128U : 192U) * android_mib;
        if (!jit_artifact_limits.resident_bytes || jit_artifact_limits.resident_bytes > artifact_cap)
            jit_artifact_limits.resident_bytes = artifact_cap;
        jit_artifact_limits.native_session_bytes =
            native_session_retention_budget(initial_host_memory,
                jit_cache_budget.total_bytes, jit_artifact_limits.resident_bytes);
#endif
        constexpr auto minimum_artifact_free_bytes =
            std::uintmax_t { 128U } * 1024U * 1024U;
        constexpr auto maximum_artifact_disk_bytes =
            std::uintmax_t { 4U } * 1024U * 1024U * 1024U;
        jit_artifact_limits.minimum_free_bytes = minimum_artifact_free_bytes;
        const auto configured_disk_bytes = options.artifact_disk_bytes;
        const auto artifact_filesystem =
            nearest_existing_filesystem_path(host_cache);
        if (configured_disk_bytes) {
            const auto configured_bytes = *configured_disk_bytes;
            if (configured_bytes == 0U) {
                jit_artifact_limits.persistence_enabled = false;
            } else {
                jit_artifact_limits.persistence_bytes = static_cast<std::size_t>(
                    std::min(configured_bytes, maximum_artifact_disk_bytes));
            }
        } else {
            std::error_code disk_space_error;
            const auto disk_space =
                std::filesystem::space(artifact_filesystem, disk_space_error);
            if (!disk_space_error &&
                disk_space.available > minimum_artifact_free_bytes) {
                const auto available_budget =
                    disk_space.available - minimum_artifact_free_bytes;
                jit_artifact_limits.persistence_bytes = static_cast<std::size_t>(
                    std::min(available_budget, maximum_artifact_disk_bytes));
            } else {
                jit_artifact_limits.persistence_enabled = false;
            }
        }
        output.line(
            "[jit-artifact] memory-mib=" +
            std::to_string(jit_artifact_limits.resident_bytes / 1024U / 1024U) +
            " writeback-mib=" +
            std::to_string(jit_artifact_limits.writeback_bytes / 1024U / 1024U) +
            " disk-mib=" +
            std::to_string(jit_artifact_limits.persistence_bytes / 1024U / 1024U) +
            " persistence=" +
            (jit_artifact_limits.persistence_enabled ? "enabled" : "disabled") +
            " filesystem=" +
            (artifact_filesystem.empty() ? std::string { "unavailable" }
                                         : artifact_filesystem.string()));
#if defined(__ANDROID__)
        output.line("[jit-artifact] native-session-mib=" +
            std::to_string(jit_artifact_limits.native_session_bytes /
                bytes_per_mebibyte));
#endif
        jit_artifacts = std::make_shared<JitArtifactStore>(
            host_cache / "jit-artifacts.bin", jit_artifact_limits);
    }
    std::shared_ptr<HostWorkToken> artifact_compaction_task;
    std::shared_ptr<ArtifactCompactionTaskRecord> artifact_compaction_record;
    ArtifactCompactionAdmission artifact_compaction_admission {
        ArtifactCompactionAdmission::Config { std::chrono::milliseconds { 2 },
            std::chrono::seconds { 15 }, std::chrono::milliseconds { 250 },
            std::chrono::milliseconds { 2 } }
    };
    constexpr auto artifact_compaction_deadline_reserve =
        std::chrono::milliseconds { 2 };
    struct ArtifactCompactionTelemetry {
        std::atomic<std::uint64_t> next_task_id { 1U };
        std::atomic<std::uint64_t> admitted { };
        std::atomic<std::uint64_t> rejected { };
        std::atomic<std::uint64_t> cancellation_requests { };
        std::atomic<std::uint64_t> completed { };
        std::atomic<std::uint64_t> cancelled_before_start { };
        std::atomic<std::uint64_t> cancelled_in_progress { };
        std::atomic<std::uint64_t> failures { };
        std::atomic<std::uint64_t> outstanding { };
        std::atomic<std::uint64_t> worker_execution_count { };
        std::atomic<std::uint64_t> worker_execution_total_nanoseconds { };
        std::atomic<std::uint64_t> worker_execution_max_nanoseconds { };
        std::atomic<std::uint64_t> lifecycle_count { };
        std::atomic<std::uint64_t> lifecycle_total_nanoseconds { };
        std::atomic<std::uint64_t> lifecycle_max_nanoseconds { };
        std::atomic<std::uint64_t> cancellation_observed_count { };
        std::atomic<std::uint64_t>
            cancellation_request_to_observed_nanoseconds { };
        std::atomic<std::uint64_t>
            cancellation_request_to_observed_max_nanoseconds { };
        std::atomic<std::uint64_t> lock_wait_total_nanoseconds { };
        std::atomic<std::uint64_t> lock_wait_max_nanoseconds { };
        std::atomic<std::uint64_t> snapshot_total_nanoseconds { };
        std::atomic<std::uint64_t> snapshot_max_nanoseconds { };
        std::atomic<std::uint64_t> save_total_nanoseconds { };
        std::atomic<std::uint64_t> save_max_nanoseconds { };
        std::atomic<std::uint64_t> cleanup_total_nanoseconds { };
        std::atomic<std::uint64_t> cleanup_max_nanoseconds { };
        std::atomic<std::uint64_t> rename_total_nanoseconds { };
        std::atomic<std::uint64_t> rename_max_nanoseconds { };
        std::atomic<std::uint64_t> return_total_nanoseconds { };
        std::atomic<std::uint64_t> return_max_nanoseconds { };
        std::atomic<std::uint64_t> bytes_before_cancel { };
        std::atomic<std::uint64_t> records_before_cancel { };
        std::atomic<std::uint64_t> temporary_cleanup_attempted { };
        std::atomic<std::uint64_t> temporary_cleanup_succeeded { };
        std::atomic<std::uint64_t> temporary_cleanup_failed { };
        std::atomic<std::uint64_t> temporary_residue_found { };
        std::mutex timing_samples_mutex;
        std::vector<std::uint64_t> cancellation_request_to_observed_samples;
        std::vector<std::uint64_t> lifecycle_samples;
        std::vector<std::uint64_t> lock_wait_samples;
        std::vector<std::uint64_t> snapshot_samples;
        std::vector<std::uint64_t> save_samples;
        std::vector<std::uint64_t> cleanup_samples;
        std::vector<std::uint64_t> rename_samples;
        std::vector<std::uint64_t> return_samples;
    } artifact_compaction_telemetry;
    const auto atomic_max = [](std::atomic<std::uint64_t>& target,
                                std::uint64_t value) {
        auto current = target.load(std::memory_order_relaxed);
        while (current < value &&
               !target.compare_exchange_weak(current, value,
                   std::memory_order_relaxed, std::memory_order_relaxed)) { }
    };
    const auto steady_nanoseconds = [] {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    };
    const auto mark_transition_input_complete = [&](std::string_view kind) {
        const auto completed_at = steady_nanoseconds();
        if (!runtimes.empty())
            runtimes.front()
                ->kernel->mark_foreground_transition_input_complete();
        std::lock_guard lock { transition_attribution.mutex };
        transition_attribution.active_transition_id =
            ++transition_attribution.next_transition_id;
        transition_attribution.internal_stability_active.store(
            true, std::memory_order_release);
        transition_attribution.input_complete_nanoseconds = completed_at;
        transition_attribution.awaiting_first_submission = true;
        transition_attribution.internal_stability_marker_emitted = false;
        transition_attribution.stability_baseline_set = false;
        transition_attribution.first_submission_sequence = 0;
        transition_attribution.latest_content_revision = 0;
        transition_attribution.stability_baseline_vsync_pulses = 0;
        transition_attribution.stability_baseline_display_time = 0;
        transition_attribution.stability_observation_count = 0;
        transition_attribution.stability_content_reset_count = 0;
        transition_attribution.stability_last_observed_content_revision = 0;
        transition_attribution.stability_last_observed_vsync_pulses = 0;
        output.marker(
            "[transition] input-complete id=" +
            std::to_string(transition_attribution.active_transition_id) +
            " kind=" + std::string { kind } +
            " completed-ns=" + std::to_string(completed_at));
    };
    const auto timing_p95 =
        [&artifact_compaction_telemetry](
            std::vector<std::uint64_t> ArtifactCompactionTelemetry::* field) {
            std::vector<std::uint64_t> samples;
            {
                const std::lock_guard lock {
                    artifact_compaction_telemetry.timing_samples_mutex
                };
                const auto& source = artifact_compaction_telemetry.*field;
                samples.assign(source.begin(), source.end());
            }
            if (samples.empty())
                return std::uint64_t { 0U };
            const auto rank = (samples.size() * 95U + 99U) / 100U;
            const auto index = rank == 0U ? 0U : rank - 1U;
            auto selected = samples.begin() +
                            static_cast<std::ptrdiff_t>(std::min<std::size_t>(
                                index, samples.size() - 1U));
            std::nth_element(samples.begin(), selected, samples.end());
            return *selected;
        };
    const auto record_timing_sample =
        [&artifact_compaction_telemetry](
            std::vector<std::uint64_t> ArtifactCompactionTelemetry::* field,
            std::uint64_t value) {
            if (value == 0U)
                return;
            const std::lock_guard lock {
                artifact_compaction_telemetry.timing_samples_mutex
            };
            (artifact_compaction_telemetry.*field).push_back(value);
        };
    const auto observe_compaction_execution =
        [&artifact_compaction_telemetry, &atomic_max](std::uint64_t elapsed) {
            artifact_compaction_telemetry.worker_execution_count.fetch_add(
                1U, std::memory_order_relaxed);
            artifact_compaction_telemetry.worker_execution_total_nanoseconds
                .fetch_add(elapsed, std::memory_order_relaxed);
            atomic_max(
                artifact_compaction_telemetry.worker_execution_max_nanoseconds,
                elapsed);
        };
    const auto observe_compaction_terminal =
        [&artifact_compaction_telemetry, &atomic_max, &record_timing_sample](
            const ArtifactCompactionTaskRecord& record,
            ArtifactCompactionTaskState terminal, std::uint64_t terminal_time,
            std::uint64_t cancellation_observed,
            std::uint64_t bytes_before_cancel,
            std::uint64_t records_before_cancel,
            std::uint64_t cleanup_attempted, std::uint64_t cleanup_succeeded,
            std::uint64_t cleanup_failed, std::uint64_t cleanup_residue,
            std::uint64_t lock_wait_nanoseconds,
            std::uint64_t snapshot_nanoseconds, std::uint64_t save_nanoseconds,
            std::uint64_t cleanup_nanoseconds, std::uint64_t rename_nanoseconds,
            std::uint64_t return_nanoseconds) {
            switch (terminal) {
            case ArtifactCompactionTaskState::Completed:
                artifact_compaction_telemetry.completed.fetch_add(
                    1U, std::memory_order_relaxed);
                break;
            case ArtifactCompactionTaskState::CancelledBeforeStart:
                artifact_compaction_telemetry.cancelled_before_start.fetch_add(
                    1U, std::memory_order_relaxed);
                break;
            case ArtifactCompactionTaskState::CancelledInProgress:
                artifact_compaction_telemetry.cancelled_in_progress.fetch_add(
                    1U, std::memory_order_relaxed);
                break;
            case ArtifactCompactionTaskState::Failed:
                artifact_compaction_telemetry.failures.fetch_add(
                    1U, std::memory_order_relaxed);
                break;
            case ArtifactCompactionTaskState::Queued:
            case ArtifactCompactionTaskState::Running:
                return;
            }
            artifact_compaction_telemetry.outstanding.fetch_sub(
                1U, std::memory_order_relaxed);
            const auto lifecycle =
                terminal_time >= record.admitted_nanoseconds()
                    ? terminal_time - record.admitted_nanoseconds()
                    : 0U;
            artifact_compaction_telemetry.lifecycle_count.fetch_add(
                1U, std::memory_order_relaxed);
            artifact_compaction_telemetry.lifecycle_total_nanoseconds.fetch_add(
                lifecycle, std::memory_order_relaxed);
            atomic_max(artifact_compaction_telemetry.lifecycle_max_nanoseconds,
                lifecycle);
            artifact_compaction_telemetry.bytes_before_cancel.fetch_add(
                bytes_before_cancel, std::memory_order_relaxed);
            artifact_compaction_telemetry.records_before_cancel.fetch_add(
                records_before_cancel, std::memory_order_relaxed);
            artifact_compaction_telemetry.temporary_cleanup_attempted.fetch_add(
                cleanup_attempted, std::memory_order_relaxed);
            artifact_compaction_telemetry.temporary_cleanup_succeeded.fetch_add(
                cleanup_succeeded, std::memory_order_relaxed);
            artifact_compaction_telemetry.temporary_cleanup_failed.fetch_add(
                cleanup_failed, std::memory_order_relaxed);
            artifact_compaction_telemetry.temporary_residue_found.fetch_add(
                cleanup_residue, std::memory_order_relaxed);
            artifact_compaction_telemetry.lock_wait_total_nanoseconds.fetch_add(
                lock_wait_nanoseconds, std::memory_order_relaxed);
            atomic_max(artifact_compaction_telemetry.lock_wait_max_nanoseconds,
                lock_wait_nanoseconds);
            artifact_compaction_telemetry.snapshot_total_nanoseconds.fetch_add(
                snapshot_nanoseconds, std::memory_order_relaxed);
            atomic_max(artifact_compaction_telemetry.snapshot_max_nanoseconds,
                snapshot_nanoseconds);
            artifact_compaction_telemetry.save_total_nanoseconds.fetch_add(
                save_nanoseconds, std::memory_order_relaxed);
            atomic_max(artifact_compaction_telemetry.save_max_nanoseconds,
                save_nanoseconds);
            artifact_compaction_telemetry.cleanup_total_nanoseconds.fetch_add(
                cleanup_nanoseconds, std::memory_order_relaxed);
            atomic_max(artifact_compaction_telemetry.cleanup_max_nanoseconds,
                cleanup_nanoseconds);
            artifact_compaction_telemetry.rename_total_nanoseconds.fetch_add(
                rename_nanoseconds, std::memory_order_relaxed);
            atomic_max(artifact_compaction_telemetry.rename_max_nanoseconds,
                rename_nanoseconds);
            artifact_compaction_telemetry.return_total_nanoseconds.fetch_add(
                return_nanoseconds, std::memory_order_relaxed);
            atomic_max(artifact_compaction_telemetry.return_max_nanoseconds,
                return_nanoseconds);
            record_timing_sample(
                &ArtifactCompactionTelemetry::lifecycle_samples, lifecycle);
            record_timing_sample(
                &ArtifactCompactionTelemetry::lock_wait_samples,
                lock_wait_nanoseconds);
            record_timing_sample(&ArtifactCompactionTelemetry::snapshot_samples,
                snapshot_nanoseconds);
            record_timing_sample(
                &ArtifactCompactionTelemetry::save_samples, save_nanoseconds);
            record_timing_sample(&ArtifactCompactionTelemetry::cleanup_samples,
                cleanup_nanoseconds);
            record_timing_sample(&ArtifactCompactionTelemetry::rename_samples,
                rename_nanoseconds);
            record_timing_sample(&ArtifactCompactionTelemetry::return_samples,
                return_nanoseconds);
            const auto requested = record.cancellation_requested_nanoseconds();
            if ((terminal ==
                        ArtifactCompactionTaskState::CancelledBeforeStart ||
                    terminal ==
                        ArtifactCompactionTaskState::CancelledInProgress) &&
                requested != 0U && cancellation_observed >= requested) {
                const auto elapsed = cancellation_observed - requested;
                artifact_compaction_telemetry.cancellation_observed_count
                    .fetch_add(1U, std::memory_order_relaxed);
                artifact_compaction_telemetry
                    .cancellation_request_to_observed_nanoseconds.fetch_add(
                        elapsed, std::memory_order_relaxed);
                atomic_max(
                    artifact_compaction_telemetry
                        .cancellation_request_to_observed_max_nanoseconds,
                    elapsed);
                record_timing_sample(
                    &ArtifactCompactionTelemetry::
                        cancellation_request_to_observed_samples,
                    elapsed);
            }
        };
    const auto precompile_phase_for_lifecycle =
        [](bool interactive_activation) {
            return interactive_activation
                       ? JitPrecompilePhase::InteractiveActivation
                       : JitPrecompilePhase::PriorStartup;
        };
    struct PrecompileOutcomeCounters {
        std::atomic<std::uint64_t> elapsed_nanoseconds { };
        std::atomic<std::uint64_t> attempted { };
        std::atomic<std::uint64_t> native_compiled { };
        std::atomic<std::uint64_t> portable_generated { };
        std::atomic<std::uint64_t> portable_artifact_hits { };
        std::atomic<std::uint64_t> artifact_imported { };
        std::atomic<std::uint64_t> artifact_probe_hits { };
        std::atomic<std::uint64_t> shared_slab_hits { };
        std::atomic<std::uint64_t> deferred { };
        std::atomic<std::uint64_t> unstable { };
        std::atomic<std::uint64_t> cache_full { };
        std::atomic<std::uint64_t> failed { };
        std::atomic<std::uint64_t> cancelled { };
        std::atomic<std::uint64_t> deadline_stops { };
    } precompile_outcomes;
    struct PrecompileSourceOutcomeCounters {
        std::atomic<std::uint64_t> elapsed_nanoseconds { };
        std::atomic<std::uint64_t> attempted { };
        std::atomic<std::uint64_t> native_compiled { };
        std::atomic<std::uint64_t> portable_generated { };
        std::atomic<std::uint64_t> portable_artifact_hits { };
        std::atomic<std::uint64_t> artifact_imported { };
        std::atomic<std::uint64_t> artifact_probe_hits { };
        std::atomic<std::uint64_t> shared_slab_hits { };
        std::atomic<std::uint64_t> deferred { };
        std::atomic<std::uint64_t> unstable { };
        std::atomic<std::uint64_t> cache_full { };
        std::atomic<std::uint64_t> failed { };
        std::atomic<std::uint64_t> cancelled { };
    };
    std::array<PrecompileSourceOutcomeCounters, jit_precompile_source_count>
        precompile_source_outcomes { };
    enum class PrecompileScheduleSkip : std::uint8_t {
        NoRuntime,
        TaskBusy,
        NoPhase,
        MemoryPressure,
        DisplayQuiet,
        GuestNotIdle,
        DeadlineReserve,
        ZeroBudget,
        HostRejected,
        Count,
    };
    constexpr auto precompile_schedule_skip_count =
        static_cast<std::size_t>(PrecompileScheduleSkip::Count);
    JitWorkScheduler jit_work_scheduler;
    auto jit_work_signal = std::make_shared<JitWorkObservationSignal>();
    std::array<std::uint64_t, precompile_schedule_skip_count>
        precompile_schedule_skips { };
    const auto record_precompile_schedule_skip =
        [&precompile_schedule_skips](PrecompileScheduleSkip reason) {
            ++precompile_schedule_skips[static_cast<std::size_t>(reason)];
        };
    const auto record_jit_schedule_skips =
        [&precompile_schedule_skips](const JitWorkSchedule& schedule) {
            const auto core_count = [&schedule](JitWorkScheduleSkip reason) {
                return schedule.skipped[static_cast<std::size_t>(reason)];
            };
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::NoRuntime)] +=
                core_count(JitWorkScheduleSkip::NoCandidate);
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::TaskBusy)] +=
                core_count(JitWorkScheduleSkip::WorkerBusy);
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::NoPhase)] +=
                core_count(JitWorkScheduleSkip::NoWork);
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::MemoryPressure)] +=
                core_count(JitWorkScheduleSkip::MemoryPressure);
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::DisplayQuiet)] +=
                core_count(JitWorkScheduleSkip::DisplayBusy);
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::GuestNotIdle)] +=
                core_count(JitWorkScheduleSkip::GuestBusy);
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::DeadlineReserve)] +=
                core_count(JitWorkScheduleSkip::DeadlineReserve);
            precompile_schedule_skips[static_cast<std::size_t>(
                PrecompileScheduleSkip::ZeroBudget)] +=
                core_count(JitWorkScheduleSkip::ZeroBudget);
        };
    const auto record_precompile_outcomes =
        [&precompile_outcomes, &precompile_source_outcomes](
            const JitPrecompileBatchResult& result,
            JitPrecompileSource source) {
            precompile_outcomes.elapsed_nanoseconds.fetch_add(
                result.elapsed_nanoseconds, std::memory_order_relaxed);
            precompile_outcomes.attempted.fetch_add(
                result.attempted, std::memory_order_relaxed);
            precompile_outcomes.native_compiled.fetch_add(
                result.native_compiled, std::memory_order_relaxed);
            precompile_outcomes.portable_generated.fetch_add(
                result.portable_generated, std::memory_order_relaxed);
            precompile_outcomes.portable_artifact_hits.fetch_add(
                result.portable_artifact_hits, std::memory_order_relaxed);
            precompile_outcomes.artifact_imported.fetch_add(
                result.artifact_imported, std::memory_order_relaxed);
            precompile_outcomes.artifact_probe_hits.fetch_add(
                result.artifact_probe_hits, std::memory_order_relaxed);
            precompile_outcomes.shared_slab_hits.fetch_add(
                result.shared_slab_hits, std::memory_order_relaxed);
            precompile_outcomes.deferred.fetch_add(
                result.deferred, std::memory_order_relaxed);
            precompile_outcomes.unstable.fetch_add(
                result.unstable, std::memory_order_relaxed);
            precompile_outcomes.cache_full.fetch_add(
                result.cache_full, std::memory_order_relaxed);
            precompile_outcomes.failed.fetch_add(
                result.failed, std::memory_order_relaxed);
            precompile_outcomes.cancelled.fetch_add(
                result.cancelled, std::memory_order_relaxed);
            precompile_outcomes.deadline_stops.fetch_add(
                result.deadline_stops, std::memory_order_relaxed);
            auto& source_outcome =
                precompile_source_outcomes[static_cast<std::size_t>(source)];
            source_outcome.elapsed_nanoseconds.fetch_add(
                result.elapsed_nanoseconds, std::memory_order_relaxed);
            source_outcome.attempted.fetch_add(
                result.attempted, std::memory_order_relaxed);
            source_outcome.native_compiled.fetch_add(
                result.native_compiled, std::memory_order_relaxed);
            source_outcome.portable_generated.fetch_add(
                result.portable_generated, std::memory_order_relaxed);
            source_outcome.portable_artifact_hits.fetch_add(
                result.portable_artifact_hits, std::memory_order_relaxed);
            source_outcome.artifact_imported.fetch_add(
                result.artifact_imported, std::memory_order_relaxed);
            source_outcome.artifact_probe_hits.fetch_add(
                result.artifact_probe_hits, std::memory_order_relaxed);
            source_outcome.shared_slab_hits.fetch_add(
                result.shared_slab_hits, std::memory_order_relaxed);
            source_outcome.deferred.fetch_add(
                result.deferred, std::memory_order_relaxed);
            source_outcome.unstable.fetch_add(
                result.unstable, std::memory_order_relaxed);
            source_outcome.cache_full.fetch_add(
                result.cache_full, std::memory_order_relaxed);
            source_outcome.failed.fetch_add(
                result.failed, std::memory_order_relaxed);
            source_outcome.cancelled.fetch_add(
                result.cancelled, std::memory_order_relaxed);
        };
    const auto assign_jit_process_profile = [native_a32, &translation_profiles,
                                                profile_enabled,
                                                profile_recording_enabled,
                                                profile_loading_enabled,
                                                profile_precompile_enabled,
                                                startup_profile_enabled](
                                                Runtime& runtime,
                                                const LoadedProcess& loaded,
                                                JitPrecompilePhase phase) {
        if (native_a32)
            return;
        runtime.jit_cache_activity = { };
        runtime.precompile_phase = phase;
        if (profile_enabled && translation_profiles) {
            runtime.jit_translation_profile = translation_profiles->profile_for(
                loaded.executable.content_identity(), profile_loading_enabled);
            // Startup installs its profile after image setup, once we know
            // whether this one synchronous warming opportunity is available.
            if (!startup_profile_enabled)
                runtime.cpus->set_translation_profile(runtime.jit_translation_profile,
                    phase, profile_recording_enabled, profile_precompile_enabled);
        } else {
            runtime.jit_translation_profile.reset();
            runtime.cpus->set_translation_profile(nullptr, phase, false, false);
        }
        runtime.translation_profile_mapping_generation =
            runtime.memory->translation_profile_mapping_generation();
    };
    const auto set_interaction_throttle = [&](bool active) {
        if (std::exchange(interaction_throttle_active, active) == active ||
            !active || precompiling_runtimes.empty())
            return;
        // Both optional targets check cancellation between descriptors.
        // Demand compilation and required execution preparation keep running.
        for (const auto* runtime : precompiling_runtimes)
            for (const auto& task : runtime->precompile_tasks)
                task.cancel();
        host_resources.wake();
    };
    const auto precompile_startup_profile =
        [&output, &record_precompile_outcomes, startup_profile_enabled,
            &interaction_throttle_active,
            profile_recording_enabled, startup_profile_blocks, startup_profile_budget_us](
            Runtime& runtime, std::string_view executable_path) {
            // Spawn/exec can start a transition before the next dispatch snapshot.
            if (!startup_profile_enabled || !runtime.jit_translation_profile)
                return;
            const bool suppress = interaction_throttle_active ||
                runtime.kernel->foreground_activity().transitioning;
            runtime.cpus->set_translation_profile(runtime.jit_translation_profile,
                runtime.precompile_phase, profile_recording_enabled, !suppress);
            if (suppress)
                return;
            const auto target = CpuCluster::reusable_precompile_target();
            if (runtime.cpus->next_precompile_phase(
                    target,
                    JitPrecompileSource::DemandProfile)) {
                const auto result = runtime.cpus->precompile_pending(
                    static_cast<std::size_t>(startup_profile_blocks),
                    startup_profile_budget_us * 1'000U,
                    target, { },
                    JitPrecompileSource::DemandProfile);
                record_precompile_outcomes(
                    result, JitPrecompileSource::DemandProfile);
                output.line(
                    std::string { target == JitPrecompileTarget::NativeCode
                        ? "[jit-profile] startup-native-warm executable="
                        : "[jit-profile] startup-portable-warm executable=" } +
                    std::string { executable_path } +
                    " blocks=" + std::to_string(target == JitPrecompileTarget::NativeCode
                            ? result.native_compiled
                            : result.portable_generated) +
                    " attempted=" + std::to_string(result.attempted) +
                    " elapsed-ns=" +
                    std::to_string(result.elapsed_nanoseconds) +
                    " artifact-imported=" +
                    std::to_string(result.artifact_imported) +
                    " shared-slab=" + std::to_string(result.shared_slab_hits) +
                    " deferred=" + std::to_string(result.deferred) +
                    " failed=" + std::to_string(result.failed));
            }
            const auto native_remaining = runtime.cpus->next_precompile_phase(
                JitPrecompileTarget::NativeCode,
                JitPrecompileSource::DemandProfile);
            const auto portable_remaining = runtime.cpus->next_precompile_phase(
                JitPrecompileTarget::PortableIr,
                JitPrecompileSource::DemandProfile);
            if (native_remaining || portable_remaining) {
                output.line("[jit-profile] startup-remaining-cancelled=1");
                // Startup mode has a synchronous, bounded contract. Any
                // remainder is an explicit terminal cancellation; it must not
                // leak into the idle scheduler after the startup window closes.
                runtime.cpus->quiesce_precompilation();
            }
        };
    const auto configure_runtime_executor = [&](Runtime& runtime) {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
        if (immutable_code_cache)
            runtime.cpus->set_immutable_code_cache(immutable_code_cache);
#endif
        if (runtime.jit_cache_reservation) {
            runtime.cpus->set_jit_code_cache_size(
                runtime.jit_cache_reservation->shared_slab_bytes());
        }
        if (options.executor_factory)
            runtime.cpus->set_executor_factory(options.executor_factory);
        if (tiered_execution && !options.executor_factory)
            runtime.cpus->set_tiered_execution(tiered_execution);
        if (!native_a32) {
            runtime.jit_work_signal = jit_work_signal;
            runtime.cpus->set_jit_work_signal(jit_work_signal);
            runtime.cpus->set_jit_artifact_retention(
                runtime.jit_cache_class == JitCodeCacheClass::BootCritical
                    ? JitArtifactRetention::BootWorkingSet
                    : runtime.jit_cache_class == JitCodeCacheClass::Foreground
                        ? JitArtifactRetention::Normal
                        : JitArtifactRetention::Background);
        }
    };
    // CpuCluster requires an initial compiler slot. Installing the native
    // factory clears it before any executable cache is prepared.
    const auto precompile_lanes = native_a32 ? 1U
        : std::max<std::size_t>(1U, translation_lanes);
    auto initial = std::make_unique<Runtime>();
    initial->memory = std::move(initial_memory);
    initial->jit_cache_class = JitCodeCacheClass::BootCritical;
    if (!native_a32) {
        initial->jit_cache_reservation = jit_code_cache_governor.reserve(
            guest_processor_count, initial->jit_cache_class);
        if (!initial->jit_cache_reservation) {
            throw std::runtime_error { "failed to reserve initial JIT code cache" };
        }
    }
    initial->cpus = std::make_unique<CpuCluster>(initial_guest_thread_slots,
        maximum_guest_threads, *initial->memory, guest_processor_count,
        *cpu_model, shared_exclusive_monitor, allocate_shared_monitor_slots(),
        jit_artifacts, shared_exclusive_address_resolver,
        precompile_lanes, options.jit_compilation_mode);
    configure_runtime_executor(*initial);
    output.line("[execution] backend=" + options.executor_backend);
    if (native_a32)
        output.marker("[native-a32] retired-instruction-count=unavailable clock=host-monotonic");
    if (initial->jit_cache_reservation) {
        initial->cpus->set_jit_artifact_retention(JitArtifactRetention::BootWorkingSet);
        output.line("[jit] initial-runtime-shared-slab-mib=" +
            std::to_string(initial->jit_cache_reservation->shared_slab_bytes() /
                1024U / 1024U));
    }
    assign_jit_process_profile(
        *initial, process, JitPrecompilePhase::Bootstrap);
    initial->kernel = std::make_unique<CompatibilityKernel>(*initial->memory,
        output, rootfs, device, activation_override, lockdown_capabilities,
        darwin_configuration, display_state,
        native_a32 ? UserlandHleRegistry::RoutinePolicy::PreferFirmware
                   : UserlandHleRegistry::RoutinePolicy::AllowHostAcceleration);
    initial->kernel->set_simulated_screen_brightness_enabled(
        options.simulate_screen_brightness);
    output.line(std::string { "[display] simulated-brightness=" } +
        (options.simulate_screen_brightness ? "enabled" : "disabled"));
    if (device.keybag.apple_key_store_available) {
        const auto canonical_rootfs = std::filesystem::canonical(rootfs);
        const auto device_state = canonical_rootfs.parent_path() /
                                  ".ilemu-device-state" /
                                  canonical_rootfs.filename() / "key-store-v1.key";
        auto key_store = KeyStore::open(device_state);
        if (!key_store)
            throw std::runtime_error("cannot open persistent device key store");
        initial->kernel->set_key_store(std::move(key_store));
    }
    if (baseband_capture_stream) {
        auto* stream = &*baseband_capture_stream;
        initial->kernel->set_baseband_transmit_sink(
            [stream, &baseband_capture_bytes](
                std::span<const std::byte> bytes) {
                stream->write(reinterpret_cast<const char*>(bytes.data()),
                    static_cast<std::streamsize>(bytes.size()));
                if (!*stream)
                    return false;
                baseband_capture_bytes += bytes.size();
                return true;
            });
        output.line(
            "[baseband] capture mode=stream output=" + *baseband_output_path);
    } else {
        initial->kernel->set_baseband_capture_enabled(false);
        output.line("[baseband] capture mode=null");
    }
    output.line(std::string { "[baseband] profile=" } +
                (baseband_input_path ? "virtual" : "offline") + " service=" +
                ((baseband_input_path || device.baseband.device_available)
                        ? "visible"
                        : "unavailable") +
                " mux=" + (baseband_input_path ? "replay" :
                    device.baseband.device_available ? "local-control" : "unavailable") +
                " data=" + (baseband_input_path ? "replay-only" : "none"));
    initial->cpus->set_process_id(initial->kernel->process().pid);
    auto audio = host.create_audio();
    if (options.use_microphone && has_builtin_microphone(device.audio))
        initial->kernel->set_audio_input(host.microphone());
    auto camera = host.camera();
    if (!camera) camera = std::make_shared<CameraInput>();
    initial->kernel->set_camera_input(camera);
    auto sensors = host.sensors();
    if (!sensors) sensors = std::make_shared<SensorInput>();
    initial->kernel->set_sensor_input(sensors);
    auto audio_sink = audio.sink;
    if (audio_sink) {
        initial->kernel->set_audio_sink(audio_sink);
        output.line("[audio] backend=" + audio.backend_name + " open=lazy");
    } else {
        output.line("[audio] backend=none");
    }
    if (audio.decoder)
        initial->kernel->set_audio_decoder(audio.decoder);
    output.line("[audio] decoder=" + audio.decoder_name);
    initial->kernel->set_process_arguments(
        process.arguments, initial_environment);
    initial->kernel->set_process_image(process.executable_path,
        process.executable.code_signature_entitlements(),
        &process.dynamic_linker, &process.executable);
    initial->kernel->install_loaded_image_hle(initial->cpus->cpu(0),
        std::make_shared<MachOImage>(std::move(process.dynamic_linker)));
    precompile_startup_profile(*initial, process.executable_path);
    observe_runtime_jit_memory_counted(*initial);
    initial->kernel->enqueue_baseband_input(baseband_input);
    initial->kernel->set_baseband_receive_eof(baseband_input_path.has_value());
    if (baseband_input_path) {
        output.line("[baseband] replay input=" + *baseband_input_path +
                    " bytes=" + std::to_string(baseband_input.size()));
    }
    const auto record_first_transition_submission =
        [&](const DisplayFrame& frame) {
            std::lock_guard lock { transition_attribution.mutex };
            if (!transition_attribution.awaiting_first_submission)
                return;
            transition_attribution.awaiting_first_submission = false;
            transition_attribution.first_submission_sequence = frame.sequence;
            transition_attribution.stability_baseline_set = false;
            transition_attribution.stability_baseline_display_time = 0;
            transition_attribution.internal_stability_marker_emitted = false;
            const auto submitted_nanoseconds =
                frame.submitted_at == std::chrono::steady_clock::time_point { }
                    ? steady_nanoseconds()
                    : static_cast<std::uint64_t>(
                          std::chrono::duration_cast<std::chrono::nanoseconds>(
                              frame.submitted_at.time_since_epoch())
                              .count());
            output.marker(
                "[transition] frame-submit id=" +
                std::to_string(transition_attribution.active_transition_id) +
                " sequence=" + std::to_string(frame.sequence) +
                " owner-pid=" + std::to_string(frame.owner_process_id) +
                " submitted-ns=" + std::to_string(submitted_nanoseconds) +
                " input-complete-ns=" +
                std::to_string(
                    transition_attribution.input_complete_nanoseconds));
        };
    if (display_presenter) {
        initial->kernel->set_display_presenter(
            [backend = display_presenter.get(), kernel = initial->kernel.get(),
                &record_first_transition_submission](DisplayFrame frame) {
                if (!frame.panel_refresh) {
                    kernel->record_foreground_transition_display_submission(
                        frame.owner_process_id, frame.sequence);
                    record_first_transition_submission(frame);
                }
                backend->present(std::move(frame));
            });
    } else if (frame_file_presenter) {
        initial->kernel->set_display_presenter(
            [backend = frame_file_presenter.get(),
                kernel = initial->kernel.get(), &output,
                &record_first_transition_submission](DisplayFrame frame) {
                if (!frame.panel_refresh) {
                    kernel->record_foreground_transition_display_submission(
                        frame.owner_process_id, frame.sequence);
                    record_first_transition_submission(frame);
                }
                // Animation diagnostics must not turn the measured window into
                // a PNG-writing benchmark. The presenter callback is still the
                // actual CPU-present boundary for the headless sink; retain
                // pixels already carried by the frame for in-memory change
                // detection.
                const auto diagnostic_window =
                    performance_counters()
                        .frame_content_diagnostics_enabled() &&
                    performance_counters().display_window_active();
                const auto file_output_enabled = backend->enabled();
                if (!diagnostic_window && file_output_enabled)
                    backend->present(frame);
                performance_counters().record_cpu_present_fallback(
                    (frame.panel_refresh ? 0U : frame.sequence), frame.submitted_at);
                if (diagnostic_window) {
                    const auto pixels = frame.pixel_span();
                    performance_counters().record_diagnostic_frame_content(
                        (frame.panel_refresh ? 0U : frame.sequence), frame.owner_process_id,
                        frame.submitted_at, frame.width, frame.height, pixels);
                    return;
                }
                if (!file_output_enabled)
                    return;
                if (frame.pixel_span().empty() && frame.read_pixels)
                    frame.pixels = frame.read_pixels();
                const auto pixels = frame.pixel_span();
                // A content-diagnostic window is part of the measured presenter
                // path. Do not turn it into a per-frame stdout-flush benchmark:
                // the in-memory content record above already retains the
                // semantic change evidence needed by the offline analyzer.
                if (!diagnostic_window) {
                    const auto visible = std::count_if(
                        pixels.begin(), pixels.end(), [](std::uint32_t pixel) {
                            return (pixel & 0x00ffffffU) != 0;
                        });
                    output.line(
                        "[display] frame=" + std::to_string(frame.sequence) +
                        " visible-pixels=" + std::to_string(visible));
                }
            });
    }
    initial->allocated.assign(initial_guest_thread_slots, false);
    Runtime* initial_runtime = initial.get();
    Runtime* display_scanout_owner = nullptr;
    std::optional<std::uint32_t> system_input_owner, digitizer_owner;
    const auto sample_input_owners = [&] {
        system_input_owner = initial_runtime->kernel->graphics_input_receiver_process_id();
        const auto consumer = initial_runtime->kernel->hid_event_queue().consumer();
        digitizer_owner = consumer && consumer->digitizer_events
            ? std::optional { consumer->process } : std::nullopt;
    };
    const auto owns_input = [&](std::uint32_t process_id) {
        return system_input_owner == process_id || digitizer_owner == process_id;
    };
    const auto apply_jit_runtime_class = [&](Runtime& runtime,
        JitClassTransition transition, bool activating,
        std::chrono::steady_clock::time_point now, bool eviction = false) {
        if (native_a32) {
            if (transition != JitClassTransition::Live)
                runtime.cpus->clear_cache();
            return;
        }
        if (transition != JitClassTransition::Live)
            sample_input_owners();
        const auto& task = runtime.kernel->process();
        const auto desired = classify_jit_image(*task.execution_policy,
            { .boot = &runtime == initial_runtime,
                .scanout = &runtime == display_scanout_owner && runtime.kernel->owns_display_scanout(),
                .foreground = activating, .input = owns_input(task.pid) });
        const bool resized = apply_jit_class(runtime, desired, transition,
            jit_code_cache_governor, runtime_reaper, host_resources, now, eviction);
        if (resized && transition == JitClassTransition::Live) {
            std::erase(precompiling_runtimes, &runtime);
            runtime.cpus->set_translation_profile(runtime.jit_translation_profile,
                runtime.precompile_phase, profile_recording_enabled, profile_background_warming_enabled);
        }
    };
    std::optional<CatalogMaintenance> catalog_maintenance;
    if (session_catalog)
        catalog_maintenance.emplace(*session_catalog, guest_architecture, host_resources);
    runtimes.push_back(std::move(initial));
    runtime_index.insert(*initial_runtime);
    if (network_policy == HostNetworkPolicy::Disabled) {
        initial_runtime->kernel->disable_wifi_network();
    } else {
        initial_runtime->kernel->initialize_wifi(
            std::move(network_preferences.preferred_wifi_networks),
            network_preferences.wifi_powered);
    }
    BootGdbTarget debug_target { runtimes };
    XnuScheduler scheduler { guest_ticks_per_second /
                                 xnu::scheduler::default_preemption_rate,
        guest_ticks_per_second / xnu::scheduler::scheduler_ticks_per_second,
        guest_processor_count, guest_ticks_per_second,
        (darwin_version >= DarwinGeneration::Ios4 &&
            darwin_version < DarwinGeneration::Ios7)
            ? 4
            : xnu::scheduler::minimum_priority,
        SchedulerLoadProfile::for_version(darwin_version) };
    GuestExecutionPolicy guest_execution_policy { std::chrono::nanoseconds {
        static_cast<std::int64_t>(
            iokit_abi::display_vsync::period_absolute_time) } };
    GuestDispatchPolicy guest_dispatch_policy { std::chrono::nanoseconds {
        static_cast<std::int64_t>(
            iokit_abi::display_vsync::period_absolute_time) } };
    GuestParallelismPolicy guest_parallelism_policy {
        guest_ticks_per_second, guest_processor_count };
    NativeProcessRuntime native_process_runtime { output, guest_processor_count, native_turn_timing };
    std::optional<XnuThreadId> last_serial_thread;
    std::optional<XnuThreadId> scheduler_handoff_thread;
    std::optional<XnuThreadId> native_event_yielded_thread;
    std::optional<std::uint32_t> display_urgent_process;
    std::optional<XnuThreadId> display_urgent_thread;
    std::optional<XnuThreadId> display_urgent_receiver_thread;
    std::optional<XnuThreadId> display_yielded_thread;
    JitFrameYield frame_yield;
    std::optional<std::chrono::steady_clock::time_point>
        display_urgent_lease_deadline;
    std::optional<std::chrono::steady_clock::time_point>
        display_callback_pending_since;
    bool display_callback_pending_reported = false;
    std::optional<XnuThreadId> diagnostic_svc_spin_thread;
    std::uint64_t diagnostic_svc_spin_calls = 0;
    std::uint64_t diagnostic_svc_spin_report_at = 1'000;
    std::uint64_t diagnostic_display_yield_count = 0;

    std::uint32_t next_pid = 2;
    std::size_t watchpoint_trace_count = 0;
    std::mutex watchpoint_mutex;
    std::uint64_t catalog_mapped_executable_ranges = 0;
    std::uint64_t catalog_mapped_entry_hints = 0;
    std::array<std::uint64_t, jit_precompile_phase_count>
        catalog_mapped_entry_hints_by_phase { };
    std::array<std::uint64_t, jit_precompile_phase_count>
        precompile_tasks_by_phase { };
    std::array<std::atomic<std::uint64_t>, jit_precompile_phase_count>
        precompile_blocks_by_phase { };
    std::array<std::uint64_t, jit_precompile_target_count>
        precompile_tasks_by_target { };
    std::array<std::atomic<std::uint64_t>, jit_precompile_target_count>
        precompile_blocks_by_target { };
    auto file_mapping_preparer = std::make_shared<HostFileMappingPreparer>();
    // The session condition variable retains its wake. Any host adapter
    // that can also wait must explicitly guarantee the same behavior.
    const bool reliable_completion_wake =
        (!display_presenter || display_presenter->supports_completion_wake()) &&
        (!live_control || live_control->supports_completion_wake());
    auto file_pager = std::make_shared<HostFilePager>(
        [poll_dirty, host_completion_wake] {
            if (poll_dirty)
                poll_dirty->page_completions.fetch_add(1, std::memory_order_release);
            host_completion_wake();
        }, reliable_completion_wake);
    auto process_image_preparer =
        std::make_shared<HostProcessImagePreparer>(rootfs, guest_architecture,
            session_catalog ? session_catalog->index() : nullptr);
    const bool async_jit = !native_a32 && !bounded_execution && guest_processor_count > 1 &&
        !gdb_enabled && !options.executor_factory && !tiered_execution;
    AsyncJitRound async_jit_round { *guest_execution_coordinator, async_jit ? execution_channel_count : 0 };
    std::optional<XnuThreadId> async_input_thread;
    // A captured deferred SVC has entered the kernel even before its serial
    // dispatch. Track the uncommitted suffix without per-slice allocation.
    std::span<PreparedGuestSlice> pending_kernel_entries;
    NativeAsyncLanes lanes { *guest_execution_coordinator, native_process_runtime, scheduler,
        async_native ? execution_channel_count : 0, pending_kernel_entries, poll_dirty.get() };
    const auto quiesce_vm = [&](std::uint32_t pid) {
        async_jit_round.quiesce_process(pid);
        if (lanes.outstanding())
            if (auto* vm = runtime_index.find(pid))
                lanes.quiesce_all_lanes(*vm);
    };
    const auto trim_native = [&](Runtime& task) {
        lanes.quiesce_all_lanes(task);
        const auto bytes = task.memory->trim_idle_native_memory();
        task.last_native_run.reset();
        if (bytes)
            runtime_reaper.request_purge(bytes);
    };
    std::optional<std::pair<XnuThreadId, std::uint64_t>> active_thread_accounting;
    const XnuScheduler::PendingThreadTicksQuery pending_thread_ticks =
        [&pending_kernel_entries, &active_thread_accounting, &scheduler](XnuThreadId thread) {
            if (active_thread_accounting && active_thread_accounting->first == thread)
                return active_thread_accounting->second;
            for (const auto& entry : pending_kernel_entries) {
                if (entry.runtime && !entry.in_flight && entry.scheduled.thread == thread &&
                    (!entry.scheduled.native_token ||
                        scheduler.native_slice_pending(entry.scheduled)))
                    return entry.execution.result.ticks_consumed;
            }
            return std::uint64_t { 0 };
        };
    const auto prepare_execution = [&](Runtime* child_runtime, std::uint64_t image_epoch,
                                       std::uint32_t slot, bool transition_destination, bool start_suspended) {
        const auto initial_thread = XnuThreadId { child_runtime->kernel->process().pid, slot };
        // SIGCONT can arrive while the worker probes the image.
        // Give native preparation its own independent suspension.
        const bool needs_hold = native_a32 || !start_suspended;
        const auto held_for_prepare =
            !needs_hold ||
            scheduler.suspend_thread(
                initial_thread, XnuThreadSuspension::Preparation);
        if (held_for_prepare) {
            child_runtime->execution_prepare_task = host_resources.submit(
                HostWorkKind::ForegroundPrepare, std::nullopt,
                [child_runtime, image_epoch] {
                    try {
                        child_runtime->cpus->prepare_primary_execution_resource(
                            [child_runtime, image_epoch] {
                                return child_runtime->work_epoch.stop_requested(image_epoch);
                            });
                    } catch (...) {
                        // First execution retries cold runner/JIT setup.
                    }
                }, {}, [&peer_activity_generation, urgent_host_wake] {
                    peer_activity_generation.fetch_add(1, std::memory_order_release);
                    urgent_host_wake();
                });
        }
        if (child_runtime->execution_prepare_task) {
            child_runtime->preparation_thread = slot;
            preparing_runtimes.push_back(child_runtime);
            child_runtime->resume_after_execution_prepare = needs_hold;
            child_runtime->set_image_activation_pending(
                transition_destination && !start_suspended);
        } else if (held_for_prepare && needs_hold) {
            static_cast<void>(
                scheduler.resume_thread(
                    initial_thread, XnuThreadSuspension::Preparation));
        }
    };

    std::function<void(Runtime&)> configure_runtime;
    configure_runtime = [&](Runtime& runtime) {
        auto* runtime_ptr = &runtime;
        runtime.memory->set_file_pager(file_pager);
        runtime.kernel->set_process_image_preparer(process_image_preparer);
        runtime.kernel->set_host_network_policy(network_policy);
        runtime.kernel->set_native_thread_execution(native_a32);
        if (async_native || async_jit)
            runtime.kernel->set_device_quiesce_handler(quiesce_vm);
        if (poll_dirty)
            runtime.kernel->attach_event_poll_signal(poll_dirty);
        runtime.kernel->enable_graphics_fast_paths();
        if (session_catalog) {
            runtime.kernel->set_mapped_executable_handler(
                [runtime_ptr, &session_catalog, &catalog_mapped_executable_ranges,
                    &catalog_mapped_entry_hints,
                    &catalog_mapped_entry_hints_by_phase](
                    const std::filesystem::path& path,
                    std::uint32_t mapping_address, std::uint32_t mapping_size,
                    std::uint64_t file_offset) {
                    if (session_catalog->index() == nullptr)
                        return;
                    auto entry_points =
                        session_catalog->index()->fixed_mapping_entry_points(
                            path, mapping_address, mapping_size, file_offset);
                    if (entry_points.empty())
                        return;
                    ++catalog_mapped_executable_ranges;
                    catalog_mapped_entry_hints += entry_points.size();
                    catalog_mapped_entry_hints_by_phase[static_cast<std::size_t>(
                        runtime_ptr->precompile_phase)] += entry_points.size();
                });
        }
        // Children install the session topology at construction, reusing
        // resident commpage bytes only when the address space was cloned.
        if (&runtime == initial_runtime && !runtime.kernel->set_virtual_processor_count(guest_processor_count)) {
            throw std::runtime_error { "invalid virtual processor topology" };
        }
        const auto configure_cpu = [&, runtime_ptr](std::size_t index) {
            auto& cpu = runtime.cpus->cpu(index);
            if (native_a32) {
                cpu.set_svc_handler(
                    [runtime_ptr, &host, &lanes](Cpu& source, std::uint32_t immediate) {
                        runtime_ptr->kernel->dispatch(source, immediate);
                        lanes.recheck_direct_mappings();
                        if (runtime_ptr->task_suspended || host.stop_requested() || lanes.refill_due())
                            source.request_host_checkpoint();
                    });
            } else {
                runtime.kernel->attach(cpu);
            }
            cpu.set_svc_dispatch_mode(native_a32 || guest_processor_count > 1
                                          ? SvcDispatchMode::Deferred
                                          : SvcDispatchMode::Immediate);
            cpu.set_debug_breakpoints_enabled(gdb_enabled);
            if (watch_address) {
                cpu.set_memory_write_watchpoint(*watch_address,
                    [&, runtime_ptr](Cpu& source, std::uint32_t address,
                        std::size_t size, std::uint64_t value) {
                        const std::scoped_lock lock { watchpoint_mutex };
                        if (watchpoint_trace_count >= maximum_watchpoint_traces)
                            return;
                        ++watchpoint_trace_count;
                        std::ostringstream message;
                        message << "[watch] pid="
                                << runtime_ptr->kernel->process().pid
                                << " cpu=" << source.processor_id() << " pc=0x"
                                << std::hex << source.registers()[15]
                                << " address=0x" << address << " size=0x"
                                << size << " value=0x" << value;
                        for (std::size_t register_index = 0; register_index < 4;
                            ++register_index) {
                            message << " r" << std::dec << register_index
                                    << "=0x" << std::hex
                                    << source.registers()[register_index];
                        }
                        message << " sp=0x" << source.registers()[13]
                                << " lr=0x" << source.registers()[14];
                        output.line(message.str());
                    });
            }
        };
        for (std::size_t index = 0; index < runtime.cpus->size(); ++index) {
            configure_cpu(index);
        }
        runtime.kernel->set_thread_create_handler(
            [runtime_ptr, &scheduler, configure_cpu](
                const std::array<std::uint32_t, 16>& registers,
                std::uint32_t cpsr) -> std::optional<std::size_t> {
                const auto allocate_slot =
                    [&](std::size_t index) -> std::optional<std::size_t> {
                    if (runtime_ptr->allocated[index])
                        return std::nullopt;
                    auto& child = runtime_ptr->cpus->cpu(index);
                    child.reset();
                    child.registers() = registers;
                    child.set_cpsr(cpsr);
                    runtime_ptr->allocated[index] = true;
                    const auto registered = scheduler.register_thread(
                        XnuThreadId { runtime_ptr->kernel->process().pid,
                            static_cast<std::uint32_t>(index) },
                        runtime_ptr->kernel->process().thread_base_priority);
                    if (!registered) {
                        runtime_ptr->allocated[index] = false;
                        return std::nullopt;
                    }
                    if (runtime_ptr->kernel->process().execution_policy->type() ==
                        DarwinProcessType::LegacyAppleDaemon)
                        static_cast<void>(scheduler.set_legacy_daemon_background(
                            { runtime_ptr->kernel->process().pid,
                                static_cast<std::uint32_t>(index) },
                            runtime_ptr->kernel->process().thread_base_priority, true));
                    return index;
                };
                for (std::size_t index = 1; index < runtime_ptr->cpus->size();
                    ++index) {
                    if (runtime_ptr->allocated[index])
                        continue;
                    return allocate_slot(index);
                }
                const auto added = runtime_ptr->cpus->add_cpu();
                if (!added)
                    return std::nullopt;
                runtime_ptr->allocated.push_back(false);
                configure_cpu(*added);
                return allocate_slot(*added);
            });
        runtime.kernel->set_thread_terminate_handler(
            [runtime_ptr, &scheduler, &guest_execution_policy,
                &guest_parallelism_policy, &pending_thread_ticks,
                &native_process_runtime, &quiesce_vm, native_a32](
                std::uint32_t pid, std::size_t processor) {
                if (pid != runtime_ptr->kernel->process().pid ||
                    processor >= runtime_ptr->allocated.size() ||
                    !runtime_ptr->allocated[processor])
                    return false;
                // Join before retiring the reservation or exposing Cpu::reset to reuse.
                quiesce_vm(pid);
                if (!scheduler.remove_thread(XnuThreadId {
                        pid, static_cast<std::uint32_t>(processor) },
                        pending_thread_ticks(XnuThreadId { pid,
                            static_cast<std::uint32_t>(processor) }))) {
                    return false;
                }
                runtime_ptr->kernel->clear_thread_io_policy(processor);
                runtime_ptr->kernel->retire_thread_continuations(processor);
                runtime_ptr->frame_continuation.retire(processor);
                guest_execution_policy.forget(
                    XnuThreadId { pid, static_cast<std::uint32_t>(processor) });
                guest_parallelism_policy.forget(
                    XnuThreadId { pid, static_cast<std::uint32_t>(processor) });
                if (native_a32)
                    native_process_runtime.forget_thread(
                        { pid, static_cast<std::uint32_t>(processor) });
                runtime_ptr->native_compute_credits[processor] = Runtime::initial_compute_credit;
                runtime_ptr->allocated[processor] = false;
                return true;
            });
        runtime.kernel->set_thread_state_query(
            [&quiesce_vm, &runtime_index](std::uint32_t pid, std::uint32_t slot,
                std::uint32_t flavor, std::span<std::uint32_t> state) {
                quiesce_vm(pid);
                const auto* target = runtime_index.find(pid);
                if (target == nullptr || slot >= target->cpus->size() ||
                    slot >= target->allocated.size() || !target->allocated[slot])
                    return false;
                return darwin::arm_thread::read_state(
                    target->cpus->cpu(slot), flavor, state);
            });
        runtime.kernel->set_thread_state_update_handler(
            [&quiesce_vm, &runtime_index, &scheduler, &pending_kernel_entries, native_a32](
                std::uint32_t pid, std::uint32_t slot,
                std::uint32_t flavor, std::span<const std::uint32_t> state) {
                quiesce_vm(pid);
                const auto* target = runtime_index.find(pid);
                if (target == nullptr || slot >= target->cpus->size() ||
                    slot >= target->allocated.size() || !target->allocated[slot])
                    return false;
                if (!darwin::arm_thread::write_state(
                        target->cpus->cpu(slot), flavor, state))
                    return false;
                if (flavor != darwin::arm_thread::general_state_flavor)
                    return true;
                if (!native_a32) {
                    supersede_jit_boundaries(pending_kernel_entries, target, slot);
                    return true;
                }
                for (auto& entry : pending_kernel_entries) {
                    if (entry.runtime != target || entry.thread_index != slot ||
                        !scheduler.native_slice_pending(entry.scheduled))
                        continue;
                    auto& result = entry.execution.result;
                    if (result.svc || result.fault || result.architectural_exception) {
                        const auto assisted = result.low_address_assisted_instructions;
                        result = {};
                        result.host_yielded = true;
                        result.low_address_assisted_instructions = assisted;
                    }
                    break;
                }
                return true;
            });
        runtime.kernel->set_thread_pointer_update_handler(
            [&quiesce_vm, &runtime_index](std::uint32_t pid, std::uint32_t slot,
                std::optional<std::uint32_t> cthread_self) {
                quiesce_vm(pid);
                const auto* target = runtime_index.find(pid);
                if (target == nullptr || slot >= target->cpus->size() ||
                    slot >= target->allocated.size() ||
                    !target->allocated[slot]) {
                    return false;
                }
                target->cpus->cpu(slot).set_cthread_self(cthread_self);
                return true;
            });
        runtime.kernel->set_thread_abort_handler(
            [&quiesce_vm, &runtime_index, &scheduler, &pending_kernel_entries, &async_jit_round](
                std::uint32_t pid, std::uint32_t slot, bool safely) {
                quiesce_vm(pid);
                auto* target = runtime_index.find(pid);
                if (!target || slot >= target->cpus->size() ||
                    slot >= target->allocated.size() || !target->allocated[slot])
                    return false;
                const auto entry_pending = std::any_of(
                    pending_kernel_entries.begin(), pending_kernel_entries.end(),
                    [target, slot, &scheduler](const auto& entry) {
                        return entry.runtime == target && entry.thread_index == slot &&
                               (!entry.scheduled.native_token ||
                                   scheduler.native_slice_pending(entry.scheduled)) &&
                               entry.deferred_svc && entry.execution.result.svc;
                    });
                if (target->kernel->abort_thread(
                        target->cpus->cpu(slot), safely, entry_pending))
                    static_cast<void>(async_jit_round.wake(scheduler, { pid, slot }));
                return true;
            });
        runtime.kernel->set_thread_runnable_handler(
            [&scheduler, &async_jit_round](std::uint32_t pid, std::uint32_t slot, bool runnable) {
                if (!runnable)
                    async_jit_round.quiesce_process(pid);
                const XnuThreadId thread { pid, slot };
                return runnable ? scheduler.resume_thread(thread)
                                : scheduler.suspend_thread(thread);
            });
        runtime.kernel->set_process_runnable_handler(
            [&scheduler, &runtime_index, &pending_native_trims, &async_jit_round, native_a32](
                std::uint32_t pid, bool runnable) {
                if (auto* target = runtime_index.find(pid)) {
                    // Mach suspension holds mach_mutex. Take the VM gate only
                    // at the next serial boundary, after releasing mach_mutex.
                    if (native_a32 && !runnable && !target->task_suspended)
                        pending_native_trims.push_back(pid);
                    if (!runnable)
                        async_jit_round.interrupt_for_suspend(pid);
                    target->task_suspended = !runnable;
                    target->kernel->invalidate_event_poll();
                }
                if (runnable)
                    static_cast<void>(scheduler.resume_process(pid));
                else
                    static_cast<void>(scheduler.suspend_process(pid));
            });
        runtime.kernel->set_thread_wake_handler(
            [&scheduler, &async_jit_round](std::uint32_t pid, std::uint32_t slot) {
                return async_jit_round.wake(scheduler, { pid, slot });
            });
        runtime.kernel->set_process_sockets_shutdown_handler(
            [&quiesce_vm, &runtime_index](std::uint32_t pid, std::uint32_t level) {
                quiesce_vm(pid);
                if (auto* target = runtime_index.find(pid))
                    target->kernel->shutdown_process_sockets(level);
            });
        runtime.kernel->set_thread_scheduling_state_query(
            [&scheduler](std::uint32_t pid,
                std::uint32_t slot) -> std::optional<XnuThreadState> {
                const auto* info = scheduler.find_info(XnuThreadId { pid, slot });
                return info ? std::optional { info->state } : std::nullopt;
            });
        runtime.kernel->set_task_statistics_query(
            [&scheduler, &pending_thread_ticks](std::uint32_t pid, bool include_live) {
                return scheduler.task_statistics(pid, include_live, pending_thread_ticks);
            });
        runtime.kernel->set_thread_statistics_query(
            [&runtime_index, &scheduler, &pending_thread_ticks](
                std::uint32_t pid, std::uint32_t slot) {
                const XnuThreadId thread { pid, slot };
                auto result = scheduler.statistics(thread, pending_thread_ticks(thread));
                if (result) {
                    if (auto* target = runtime_index.find(pid))
                        result->uninterruptible =
                            target->kernel->thread_wait_uninterruptible(slot);
                }
                return result;
            });
        runtime.kernel->set_mach_message_wake_handler(
            [&runtime_index, &scheduler, &async_jit_round](
                std::uint32_t pid, std::uint32_t object) {
                auto* receiver = runtime_index.find(pid);
                if (receiver == nullptr)
                    return XnuThreadWakeResult { };
                const auto processor =
                    receiver->kernel->pending_mach_receiver_processor(object);
                if (!processor)
                    return XnuThreadWakeResult { };
                return async_jit_round.wake(scheduler, XnuThreadId {
                    pid, static_cast<std::uint32_t>(*processor) });
            });
        const auto create_child_runtime =
            [&, runtime_ptr](Cpu& parent_cpu,
                CompatibilityKernel::ProcessInheritance inheritance)
            -> std::optional<std::uint32_t> {
            const auto child_pid = next_pid++;
            auto child = std::make_unique<Runtime>();
            // Both image installation paths size the replacement before translation.
            child->jit_cache_class = JitCodeCacheClass::Background;
            if (runtime_ptr == initial_runtime && (native_a32 || interaction_throttle_active))
                child->spawn_boost_until = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds { 400 };
            if (!native_a32) {
                child->jit_cache_reservation = jit_code_cache_governor.reserve(
                    guest_processor_count, child->jit_cache_class);
                if (!child->jit_cache_reservation)
                    return std::nullopt;
            }
            if (inheritance ==
                CompatibilityKernel::ProcessInheritance::SpawnExec) {
                PerformanceLatencyScope latency {
                    PerfLatencyKind::ProcessFreshMemory
                };
                child->memory = std::make_unique<AddressSpace>();
                child->memory->set_parallel_access(native_a32 || guest_processor_count > 1);
                child->fresh_spawn_address_space = true;
            } else {
                PerformanceLatencyScope latency {
                    PerfLatencyKind::ProcessCloneMemory
                };
                child->memory = runtime_ptr->memory->clone();
                if (!child->memory)
                    return std::nullopt;
                debug_target.prepare_fork_child(
                    runtime_ptr->kernel->process().pid, *child->memory);
            }
            {
                PerformanceLatencyScope latency {
                    PerfLatencyKind::ProcessCreateCpu
                };
                child->cpus = std::make_unique<CpuCluster>(
                    initial_guest_thread_slots, maximum_guest_threads,
                    *child->memory, guest_processor_count, *cpu_model,
                    shared_exclusive_monitor, allocate_shared_monitor_slots(),
                    jit_artifacts, shared_exclusive_address_resolver,
                    precompile_lanes, options.jit_compilation_mode);
                configure_runtime_executor(*child);
            }
            {
                PerformanceLatencyScope latency {
                    PerfLatencyKind::ProcessCreateKernel
                };
                child->kernel = std::make_unique<CompatibilityKernel>(
                    *child->memory, *runtime_ptr->kernel, activation_override, lockdown_capabilities,
                    inheritance == CompatibilityKernel::ProcessInheritance::SpawnExec
                        ? CompatibilityKernel::ChildTopology::Fresh
                        : CompatibilityKernel::ChildTopology::Inherit);
            }
            if (inheritance ==
                CompatibilityKernel::ProcessInheritance::SpawnExec) {
                PerformanceLatencyScope latency {
                    PerfLatencyKind::ProcessInheritSpawnKernel
                };
                child->kernel->inherit_process_state(
                    *runtime_ptr->kernel, child_pid, inheritance,
                    parent_cpu.processor_id());
            } else {
                PerformanceLatencyScope latency {
                    PerfLatencyKind::ProcessInheritKernel
                };
                child->kernel->inherit_process_state(
                    *runtime_ptr->kernel, child_pid, inheritance,
                    parent_cpu.processor_id());
            }
            child->cpus->set_process_id(child_pid);
            child->allocated.assign(initial_guest_thread_slots, false);
            {
                PerformanceLatencyScope latency {
                    PerfLatencyKind::ProcessConfigureRuntime
                };
                configure_runtime(*child);
            }
            if (inheritance == CompatibilityKernel::ProcessInheritance::Fork) {
                auto& child_cpu = child->cpus->cpu(0);
                child_cpu.restore_thread_state(parent_cpu.capture_thread_state());
                child_cpu.registers()[0] = 0;
                child_cpu.set_cpsr(child_cpu.cpsr() & ~(1U << 29U));
            }
            child->allocated[0] = true;
            static_cast<void>(
                scheduler.register_thread(XnuThreadId { child_pid, 0 },
                    child->kernel->process().thread_base_priority));
            if (native_thread_qos && inheritance == CompatibilityKernel::ProcessInheritance::Fork) {
                scheduler.set_task_qos_policy(child_pid,
                    child->kernel->process().execution_policy->qos_policy());
                const auto* parent = scheduler.find_info({ runtime_ptr->kernel->process().pid,
                    static_cast<std::uint32_t>(parent_cpu.processor_id()) });
                if (parent)
                    static_cast<void>(scheduler.set_requested_qos(
                        { child_pid, 0 }, parent->requested_qos));
            }
            if (inheritance == CompatibilityKernel::ProcessInheritance::Fork &&
                child->kernel->process().execution_policy->type() ==
                    DarwinProcessType::LegacyAppleDaemon)
                static_cast<void>(scheduler.set_legacy_daemon_background(
                    { child_pid, 0 }, child->kernel->process().thread_base_priority, true));
            observe_runtime_jit_memory_counted(*child);
            runtime_index.insert(*child);
            runtimes.push_back(std::move(child));
            sibling_list_changed = true;
            jit_classes_dirty = true;
            if (native_a32)
                parent_cpu.request_host_checkpoint();
            return child_pid;
        };
        runtime.kernel->set_fork_handler(
            [create_child_runtime](Cpu& parent_cpu) {
                return create_child_runtime(
                    parent_cpu, CompatibilityKernel::ProcessInheritance::Fork);
            });
        runtime.kernel->set_spawn_create_handler([create_child_runtime](Cpu& source) {
            return create_child_runtime(
                source, CompatibilityKernel::ProcessInheritance::SpawnExec);
        });
        runtime.kernel->set_exec_handler(
            [runtime_ptr](Cpu& source, PreparedProcessImage image,
                std::vector<std::string> environment) {
                runtime_ptr->pending_exec = PendingExec {
                    source.processor_id(), std::move(image),
                    std::move(environment) };
                return true;
            });
        runtime.kernel->set_spawn_exec_handler([&](std::uint32_t child_pid,
            PreparedProcessImage image, std::vector<std::string> environment,
            bool start_suspended,
            const CompatibilityKernel::SpawnAttributes& spawn_attributes) {
            auto* child_runtime = runtime_index.find(child_pid);
            if (child_runtime == nullptr)
                return false;
            if (!child_runtime->fresh_spawn_address_space)
                quiesce_vm(child_pid);
            const auto path = std::move(image.requested_path);

            const auto foreground = initial_runtime->kernel->foreground_activity();
            const bool transition_destination =
                foreground.transitioning && foreground.process == child_pid;
            const auto interactive_activation =
                transition_destination || start_suspended;

            const auto image_epoch =
                child_runtime->begin_image_transition(host_resources);
            if (!child_runtime->fresh_spawn_address_space)
                std::erase(preparing_runtimes, child_runtime);
            jit_classes_dirty = true;
            try {
                if (catalog_maintenance)
                    catalog_maintenance->poll(*initial_runtime->kernel, true);
                debug_target.notify_exec(child_pid);
                if (!child_runtime->fresh_spawn_address_space) {
                    PerformanceLatencyScope latency {
                        PerfLatencyKind::SpawnMemoryClear
                    };
                    runtime_reaper.retire_exec_image(*child_runtime->memory);
                }
                LoadedProcess loaded;
                {
                    PerformanceLatencyScope latency {
                        PerfLatencyKind::SpawnImageLoad
                    };
                    ProcessLoader child_loader { rootfs, *child_runtime->memory,
                        guest_architecture, session_catalog ? session_catalog->index() : nullptr,
                        darwin_version, pie_floor };
                    loaded =
                        child_loader.load(std::move(image), environment);
                }
                if (native_a32)
                    child_runtime->memory->set_native_image_probe_address(loaded.main_header);
                {
                    PerformanceLatencyScope latency {
                        PerfLatencyKind::SpawnResetRuntime
                    };
                    child_runtime->kernel->set_process_arguments(
                        loaded.arguments, environment);
                    child_runtime->kernel->set_process_image(
                        path, loaded.executable.code_signature_entitlements(),
                        &loaded.dynamic_linker, &loaded.executable);
                    child_runtime->kernel->prepare_exec(0);
                    child_runtime->kernel->apply_spawn_attributes(
                        spawn_attributes);
                    if (native_thread_qos) {
                        const auto& policy = *child_runtime->kernel->process().execution_policy;
                        scheduler.set_task_qos_policy(child_pid, policy.qos_policy());
                        static_cast<void>(scheduler.set_requested_qos(
                            { child_pid, 0 }, policy.main_thread_qos()));
                    } else if (child_runtime->kernel->process().execution_policy->type() ==
                        DarwinProcessType::LegacyAppleDaemon) {
                        static_cast<void>(scheduler.set_legacy_daemon_background(
                            { child_pid, 0 }, child_runtime->kernel->process().thread_base_priority,
                            true));
                    }
                    auto& child_cpu = child_runtime->cpus->cpu(0);
                    child_cpu.reset();
                    child_cpu.registers()[13] = loaded.stack_pointer;
                    child_cpu.registers()[15] = loaded.entry_point;
                    child_cpu.set_cpsr(0x10);
                    // Install the new image's frozen prediction only after the
                    // old native cache has been cleared. Otherwise the clear
                    // immediately restarts the same complete plan.
                    if (!native_a32 || !child_runtime->fresh_spawn_address_space) {
                        apply_jit_runtime_class(*child_runtime, JitClassTransition::FreshImage,
                            transition_destination ||
                                initial_runtime->kernel->active_client_process_id() == child_pid,
                            std::chrono::steady_clock::now());
                        assign_jit_process_profile(*child_runtime, loaded,
                            precompile_phase_for_lifecycle(interactive_activation));
                    }
                    child_runtime->kernel->install_loaded_image_hle(
                        child_cpu, std::make_shared<MachOImage>(std::move(loaded.executable)));
                    child_runtime->kernel->install_loaded_image_hle(
                        child_cpu, std::make_shared<MachOImage>(std::move(loaded.dynamic_linker)));
                    precompile_startup_profile(
                        *child_runtime, loaded.executable_path);
                    observe_runtime_jit_memory_counted(*child_runtime);
                }
                child_runtime->activate_image_epoch(image_epoch);
                child_runtime->fresh_spawn_address_space = false;
                if (interactive_activation)
                    prepare_execution(child_runtime, image_epoch, 0, transition_destination, start_suspended);
                if (start_suspended) {
                    // POSIX_SPAWN_START_SUSPENDED is a process stop (SSTOP
                    // in XNU), not a wait for an I/O event. SIGCONT must be
                    // able to release it while preserving other holds.
                    static_cast<void>(child_runtime->kernel->deliver_signal(
                        darwin::signal::stop));
                }
            } catch (const std::exception& error) {
                output.line("[process] spawn exec failed pid=" +
                            std::to_string(child_pid) + " path=" + path +
                            " error=" + error.what());
                child_runtime->kernel->exit_process(127);
                scheduler.remove_process(child_pid);
                guest_execution_policy.forget_process(child_pid);
                guest_parallelism_policy.forget_process(child_pid);
                std::fill(child_runtime->allocated.begin(),
                    child_runtime->allocated.end(), false);
                return false;
            }
            return true;
        });
        runtime.kernel->set_scheduler_runnable_query(
            [&scheduler, runtime_ptr](std::size_t thread_slot) {
                return scheduler.should_yield(
                    XnuThreadId { runtime_ptr->kernel->process().pid,
                        static_cast<std::uint32_t>(thread_slot) });
            });
        runtime.kernel->set_child_status_handler(
            [&quiesce_vm, &runtime_index, poll_dirty](std::uint32_t parent_pid,
                const CompatibilityKernel::ChildStatus& status) {
                quiesce_vm(parent_pid);
                if (poll_dirty && status.kind == CompatibilityKernel::ChildStatus::Kind::Exit)
                    poll_dirty->exits_pending.store(true, std::memory_order_release);
                if (auto* parent = runtime_index.find(parent_pid);
                    parent && !parent->kernel->process().exited)
                    parent->kernel->notify_child_status(status);
            });
        runtime.kernel->set_signal_delivery_handler(
            [&quiesce_vm, &runtime_index, &scheduler, &guest_execution_policy,
                &guest_parallelism_policy, runtime_ptr](
                std::uint32_t target_pid, std::uint32_t signal) {
                quiesce_vm(target_pid);
                auto* target = runtime_index.find(target_pid);
                if (target == nullptr)
                    return darwin::error::no_such_process;
                const auto error = target->kernel->deliver_signal(signal,
                    runtime_ptr->kernel->process().pid,
                    runtime_ptr->kernel->process().uid);
                if (error == 0 && target->kernel->process().exited) {
                    scheduler.remove_process(target_pid);
                    guest_execution_policy.forget_process(target_pid);
                    guest_parallelism_policy.forget_process(target_pid);
                }
                return error;
            });
        runtime.kernel->set_task_memory_statistics_query(
            [&runtime_index](std::uint32_t pid) -> std::optional<TaskMemoryStatistics> {
                const auto* target = runtime_index.find(pid);
                if (!target)
                    return std::nullopt;
                const auto resident = target->memory->resident_page_statistics();
                return TaskMemoryStatistics {
                    static_cast<std::uint64_t>(target->memory->mapped_page_count()) * AddressSpace::page_size,
                    static_cast<std::uint64_t>(resident.current) * AddressSpace::page_size,
                    static_cast<std::uint64_t>(resident.maximum) * AddressSpace::page_size };
            });
        runtime.kernel->set_task_memory_region_query(
            [&quiesce_vm, &runtime_index](std::uint32_t pid, std::uint32_t address)
                -> std::optional<AddressSpace::MappingRegion> {
                quiesce_vm(pid);
                const auto* target = runtime_index.find(pid);
                if (target == nullptr)
                    return std::nullopt;
                return target->memory->mapping_region_at_or_after(address);
            });
        runtime.kernel->set_task_memory_share_query(
            [&quiesce_vm, &runtime_index](
                std::uint32_t pid, std::uint32_t address, std::uint32_t size)
                -> std::optional<CompatibilityKernel::SharedTaskMemoryRange> {
                quiesce_vm(pid);
                const auto* target = runtime_index.find(pid);
                if (target == nullptr)
                    return std::nullopt;
                return target->memory->share_mapping(address, size);
            });
        if (!disable_scheduler_preemption)
            runtime.kernel->set_scheduler_preemption_query(
                [runtime_ptr, &scheduler](
                    std::size_t processor) {
                    const XnuThreadId thread { runtime_ptr->kernel->process().pid,
                        static_cast<std::uint32_t>(processor) };
                    return scheduler.running_preemption(thread).value_or(XnuPreemption::None) !=
                        XnuPreemption::None;
                });
        runtime.kernel->set_task_priority_handler(
            [runtime_ptr, &scheduler](std::int32_t priority) {
                for (std::size_t processor = 0;
                    processor < runtime_ptr->allocated.size(); ++processor) {
                    if (!runtime_ptr->allocated[processor])
                        continue;
                    static_cast<void>(scheduler.set_task_priority(
                        XnuThreadId { runtime_ptr->kernel->process().pid,
                            static_cast<std::uint32_t>(processor) },
                        priority));
                }
            });
        runtime.kernel->set_legacy_thread_policy_handler(
            [&runtime_index, &scheduler](std::uint32_t pid, std::uint32_t processor,
                std::uint32_t policy, std::int32_t priority) {
                const auto* target = runtime_index.find(pid);
                return target && scheduler.set_legacy_policy(
                    XnuThreadId { pid, processor },
                    policy == darwin::mach::thread_policy::legacy_timeshare_policy,
                    target->kernel->process().thread_base_priority, priority);
            });
        runtime.kernel->set_thread_qos_override_handler(
            [runtime_ptr, &scheduler](std::size_t processor,
                std::optional<std::int32_t> priority) {
                return scheduler.set_qos_override_priority(
                    XnuThreadId { runtime_ptr->kernel->process().pid,
                        static_cast<std::uint32_t>(processor) }, priority);
            });
        runtime.kernel->set_thread_user_promotion_handler(
            [runtime_ptr, &scheduler](std::size_t owner, std::size_t donor,
                XnuUserPromotionToken& token, XnuUserPromotionAction action) {
                const auto pid = runtime_ptr->kernel->process().pid;
                const XnuThreadId target { pid, static_cast<std::uint32_t>(owner) };
                return action == XnuUserPromotionAction::Drop
                    ? scheduler.drop_user_thread_promotion(target)
                    : scheduler.promote_user_thread(target,
                        { pid, static_cast<std::uint32_t>(donor) }, token,
                        action == XnuUserPromotionAction::Add);
            });
        runtime.kernel->set_legacy_daemon_thread_policy_handler(
            [runtime_ptr, &scheduler](std::size_t processor,
                CompatibilityKernel::LegacyDaemonThreadAction action,
                std::int32_t importance) {
                const auto& task = runtime_ptr->kernel->process();
                if (task.execution_policy->type() != DarwinProcessType::LegacyAppleDaemon)
                    return false;
                const XnuThreadId thread { task.pid,
                    static_cast<std::uint32_t>(processor) };
                if (action == CompatibilityKernel::LegacyDaemonThreadAction::SaveImportance)
                    return scheduler.save_legacy_daemon_importance(thread, importance);
                return scheduler.set_legacy_daemon_background(thread,
                    task.thread_base_priority,
                    action == CompatibilityKernel::LegacyDaemonThreadAction::Background);
            });
        runtime.kernel->set_thread_policy_handler(
            [runtime_ptr, &runtime_index, &scheduler, &lanes, &async_jit_round, guest_ticks_per_second,
                timeshare_version = darwin_version](std::uint32_t pid,
                std::uint32_t processor, std::uint32_t flavor,
                std::span<const std::uint32_t> policy) {
                using namespace darwin::mach::thread_policy;
                const auto* target = runtime_index.find(pid);
                if (!target)
                    return false;
                lanes.invalidate_policy(*target);
                async_jit_round.invalidate_policy(*target);
                const XnuThreadId thread { pid, processor };
                if (flavor == qos_policy && policy.size() >= qos_policy_word_count) {
                    scheduler.set_task_qos_policy(pid,
                        target->kernel->process().execution_policy->qos_policy());
                    return scheduler.set_requested_qos(thread, {
                        static_cast<XnuQosTier>(policy[0]),
                        std::bit_cast<std::int32_t>(policy[1]) });
                }
                if (flavor == extended_policy) {
                    const auto timeshare =
                        policy.empty() ||
                        ((timeshare_version >= DarwinGeneration::Ios7)
                                ? policy[0] == 1U
                                : policy[0] != 0U);
                    return scheduler.set_requested_qos(thread, { }) &&
                        scheduler.set_timeshare(thread, timeshare);
                }
                if (flavor == time_constraint_policy &&
                    policy.size() >= time_constraint_policy_word_count) {
                    scheduler.set_realtime_clock_ticks(duration_to_guest_ticks(
                        runtime_ptr->kernel->current_absolute_time(),
                        absolute_time_units_per_second, guest_ticks_per_second));
                    const auto applied = scheduler.set_realtime_policy(thread, {
                        policy[realtime_period_index],
                        policy[realtime_computation_index],
                        policy[realtime_constraint_index],
                        policy[realtime_preemptible_index] });
                    return applied && scheduler.set_requested_qos(thread, { });
                }
                if (flavor == precedence_policy &&
                    policy.size() >= precedence_policy_word_count) {
                    return scheduler.set_precedence(thread,
                        target->kernel->process().thread_base_priority,
                        std::bit_cast<std::int32_t>(policy[precedence_importance_index]));
                }
                return false;
            });
    };
    initial_runtime->kernel->set_file_mapping_preparer(file_mapping_preparer);
    // Completion callbacks capture the counter selected by gate attachment.
    configure_runtime(*initial_runtime);
    initial_runtime->kernel->set_host_file_completion_wake(
        host_completion_wake, reliable_completion_wake);

    if (host.stop_requested())
        return;
    auto& initial_cpu = initial_runtime->cpus->cpu(0);
    initial_runtime->allocated[0] = true;
    static_cast<void>(scheduler.register_thread(
        XnuThreadId { initial_runtime->kernel->process().pid, 0 },
        initial_runtime->kernel->process().thread_base_priority));
    if (native_thread_qos) {
        scheduler.set_task_qos_policy(initial_runtime->kernel->process().pid,
            initial_runtime->kernel->process().execution_policy->qos_policy());
        static_cast<void>(scheduler.set_requested_qos(
            { initial_runtime->kernel->process().pid, 0 }, { XnuQosTier::UserInitiated }));
    }
    initial_cpu.registers()[13] = process.stack_pointer;
    initial_cpu.registers()[15] = process.entry_point;
    initial_cpu.set_cpsr(0x10);

    {
        std::ostringstream message;
        message << "[loader] main=0x" << std::hex << process.main_header
                << " dyld_entry=0x" << process.entry_point << " sp=0x"
                << process.stack_pointer << std::dec
                << " processors=" << guest_processor_count
                << " network=" << host_network_policy_name(network_policy)
                << '\n';
        output.write(message.str());
    }
    std::uint64_t remaining_ticks = ticks;
    std::uint64_t consumed_ticks = 0;
    std::uint32_t stopped_pid = 1;
    std::size_t stopped_cpu = 0;
    CpuRunResult stopped_result { };
    bool hard_stop = false;
    std::unique_ptr<GdbRemoteServer> gdb_server;
    std::optional<GdbResumeRequest> debug_request;
    if (gdb_enabled) {
        if (options.gdb_socket)
            gdb_server = std::make_unique<GdbRemoteServer>(
                *options.gdb_socket, output, debug_stop_requested);
        else
            gdb_server = std::make_unique<GdbRemoteServer>(
                *gdb_port, output, debug_stop_requested);
        if (!gdb_server->listen_and_accept()) {
            output.marker("[gdb] connection wait stopped");
            return;
        }
        const GdbThreadId initial_thread { 1, 1 };
        debug_target.set_current_thread(initial_thread);
        auto request = gdb_server->command_loop(debug_target, initial_thread);
        if (request.kind == GdbResumeKind::Detach) {
            debug_target.remove_all_breakpoints();
            gdb_server->detach();
            gdb_server.reset();
            for (auto& runtime : runtimes) {
                for (std::size_t processor = 0;
                    processor < runtime->cpus->size(); ++processor) {
                    runtime->cpus->cpu(processor).set_debug_breakpoints_enabled(
                        false);
                }
            }
        } else if (request.kind == GdbResumeKind::Kill) {
            hard_stop = true;
        } else {
            debug_request = request;
        }
    }
    std::optional<RealtimePacer> realtime_pacer;
    std::vector<
        std::pair<std::chrono::steady_clock::time_point, std::filesystem::path>>
        scheduled_snapshots;
    SessionSnapshots snapshots { gles_renderer, output };
    bool quit_after_snapshots = false;
    enum class HostDeadlineSource : std::uint8_t {
        TouchReplay,
        LiveButton,
        LiveTouch,
        Snapshot,
    };
    DeadlineQueue<HostDeadlineSource, std::chrono::steady_clock::time_point>
        host_deadlines;
    const auto refresh_host_deadlines = [&]() {
        if (touch_replay) {
            if (const auto deadline = touch_replay->next_deadline())
                host_deadlines.upsert(
                    HostDeadlineSource::TouchReplay, *deadline);
            else
                host_deadlines.erase(HostDeadlineSource::TouchReplay);
        } else {
            host_deadlines.erase(HostDeadlineSource::TouchReplay);
        }
        if (const auto deadline = live_button_scheduler.next_deadline())
            host_deadlines.upsert(HostDeadlineSource::LiveButton, *deadline);
        else
            host_deadlines.erase(HostDeadlineSource::LiveButton);
        if (const auto deadline = live_touch_scheduler.next_deadline())
            host_deadlines.upsert(HostDeadlineSource::LiveTouch, *deadline);
        else
            host_deadlines.erase(HostDeadlineSource::LiveTouch);
        if (!scheduled_snapshots.empty())
            host_deadlines.upsert(HostDeadlineSource::Snapshot,
                scheduled_snapshots.front().first);
        else
            host_deadlines.erase(HostDeadlineSource::Snapshot);
    };
    const auto next_host_control_deadline = [&]() {
        if (!touch_replay && live_button_scheduler.empty() && live_touch_scheduler.empty() &&
            scheduled_snapshots.empty())
            return std::optional<std::chrono::steady_clock::time_point> {};
        refresh_host_deadlines();
        return host_deadlines.next_deadline();
    };
    std::uint64_t polled_host_activity_generation;
    polled_host_activity_generation = host_activity_generation.load(std::memory_order_acquire);
    constexpr auto jit_quota_refresh_period = std::chrono::milliseconds { 250 };
    auto last_jit_quota_refresh = std::chrono::steady_clock::now();
    auto latest_host_memory_budget = jit_cache_budget.memory;
    bool jit_cache_pressure = !native_a32 &&
        host_memory_is_pressured(latest_host_memory_budget);
    bool pressure_reclamation_applied { };
    std::optional<JitArtifactStore::PressureTrim> pressure_trim;
    auto next_pressure_trim = last_jit_quota_refresh;
#if defined(__ANDROID__)
    bool native_retention_pressure_applied { };
    bool native_retention_reclaim_pending { };
#endif
    const auto wait_for_host_activity = [&](std::chrono::nanoseconds delay,
                                            bool idle_batch = false) {
        // Sample before the serial readiness scan, not after it. Headless
        // sessions have no retained SDL/control event to cover that window.
        const auto activity_generation = polled_host_activity_generation;
        if (delay <= std::chrono::nanoseconds::zero())
            return;
        // A headless host can cancel without a display or FIFO event.
        // With no adapter the delay may also be nanoseconds::max(), which
        // would overflow a relative condition-variable wait.
        if (!display_presenter &&
            (native_a32 || !live_control || live_control->closed())) {
            delay = std::min(delay,
                std::chrono::nanoseconds { NativeProcessRuntime::headless_stop_poll });
        }
        // Preserve deadlines for host sources which still require probes.
        // Graphics completion separately interrupts the native idle wait;
        // neither path advances guest clocks or wakes unrelated guest tasks.
        const auto now = std::chrono::steady_clock::now();
        if (idle_batch && !native_a32) {
            const auto quota_deadline =
                last_jit_quota_refresh + jit_quota_refresh_period;
            const auto limit_wait = [&](auto deadline) {
                delay = std::min(delay,
                    std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now));
            };
            if (jit_cache_pressure)
                limit_wait(quota_deadline);
            if (pressure_trim)
                limit_wait(next_pressure_trim);
#if defined(__ANDROID__)
            for (const auto& runtime : runtimes) {
                if (!runtime->task_suspended ||
                    runtime->jit_cache_class != JitCodeCacheClass::Background ||
                    !runtime->jit_cache_reservation || runtime->kernel->process().exited ||
                    runtime->pending_exec || !runtime->cpus->has_execution_resources())
                    continue;
                if (const auto deadline = runtime->jit_cache_activity
                        .suspended_retirement_deadline(runtime->task_suspended)) {
                    // Retirement runs at quota checks. A deferred victim must
                    // not spin the idle loop on an already expired deadline.
                    limit_wait(std::max(*deadline, quota_deadline));
                }
            }
#endif
            if (delay <= std::chrono::nanoseconds::zero())
                return;
        }
        for (const auto& runtime : runtimes) {
            if (runtime->kernel->process().exited)
                continue;
            if (const auto deadline =
                    runtime->kernel->next_host_event_poll_deadline(indexed_polling)) {
                if (*deadline <= now)
                    return;
                delay = std::min(delay,
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        *deadline - now));
            }
        }
        // A display submission may be the final Guest action before VSync is
        // disabled.  Do not let the idle wait hide an already queued frame
        // until an unrelated window event wakes the loop; the next iteration will
        // drain the mailbox without changing Guest time or presentation
        // cadence.
        if (display_presenter && display_presenter->has_pending_presentation())
            return;
        const auto waitable_window_session =
            display_presenter && (!live_control || live_control->closed()) &&
            !gdb_server;
        if (!waitable_window_session && display_presenter) {
            delay = std::min(
                delay, std::chrono::duration_cast<std::chrono::nanoseconds>(
                           host_event_poll_fallback));
        }
        // Arm only the adapter that is about to sleep. SDL and the control
        // pipe retain a wake delivered between unlocking and wait entry.
        std::unique_lock lock { host_activity_mutex };
        if (host_activity_generation != activity_generation)
            return;
        if (waitable_window_session) {
            host_wait = HostWait::Display;
            lock.unlock();
            static_cast<void>(display_presenter->wait_for_event(delay));
            lock.lock();
        } else if (live_control && !live_control->closed()) {
            host_wait = HostWait::Control;
            lock.unlock();
            live_control->wait_for(delay);
            lock.lock();
        } else {
            host_wait = HostWait::Condition;
            host_activity_changed.wait_for(lock, delay, [&] {
                return host_activity_generation != activity_generation;
            });
        }
        host_wait = HostWait::None;
    };
    std::optional<std::string> display_performance_window;
    const auto native_code_map_output =
        performance_counters().native_code_map_output();
    std::vector<CpuNativeCodeSnapshot> native_code_map_begins;
    bool native_code_map_begin_complete { };
    std::uint64_t native_code_map_started_at { };
    const auto capture_native_code_map_begin = [&]() {
        native_code_map_begins.clear();
        native_code_map_begin_complete = false;
        try {
            for (const auto& runtime : runtimes) {
                if (runtime->cpus) {
                    // Zero records reads validity stamps without scanning or
                    // allocating a native range table before the timed window.
                    native_code_map_begins.push_back(
                        runtime->cpus->native_code_ranges(0));
                }
            }
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
            // One shared code pool backs firmware blocks in many processes.
            // Reserve (pid, context) = (0, 0) for it instead of charging
            // shared executable addresses to an arbitrary guest process.
            if (immutable_code_cache)
                native_code_map_begins.push_back(
                    { 0, 0, immutable_code_cache->slab->GetCodeRanges(0) });
#endif
            native_code_map_begin_complete = true;
        } catch (const std::exception& error) {
            output.marker(std::string { "[perf-native-map] begin-error=" } + error.what());
        }
        native_code_map_started_at = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
    };
    const auto write_native_code_map = [&](const std::string& label,
                                          std::chrono::steady_clock::time_point ended_at) {
        if (native_code_map_output.empty())
            return;
        try {
            std::ofstream map;
            map.exceptions(std::ios::failbit | std::ios::badbit);
            map.open(native_code_map_output, std::ios::trunc);
            map << "ilemu-native-code-map 1\nwindow " << std::quoted(label)
                << ' ' << native_code_map_started_at << ' '
                << std::chrono::duration_cast<std::chrono::nanoseconds>(
                       ended_at.time_since_epoch()).count()
                << ' ' << native_code_map_begin_complete << '\n';
            std::size_t contexts { }, retained { }, dropped { };
            // This explicit diagnostic export runs after the measured window.
            // Truncation loses attribution for code emitted later in a pool.
            constexpr auto maximum_ranges_per_context =
                std::numeric_limits<std::size_t>::max();
            const auto write_pool = [&](const CpuNativeCodeSnapshot& snapshot) {
                ++contexts;
                const auto begin = std::find_if(native_code_map_begins.begin(),
                    native_code_map_begins.end(), [&](const auto& entry) {
                        return entry.context_id == snapshot.context_id;
                    });
                const bool found = begin != native_code_map_begins.end();
                const auto before = found ? begin->code
                                          : Dynarmic::A32::NativeCodeSlab::CodeRangeSnapshot { };
                const auto& after = snapshot.code;
                const auto count = after.ranges.size();
                const auto omitted = after.total_ranges - count;
                // "pool" contains begin/end validity stamps. "range" rows
                // are descriptor, native start, length, kind. Runtime ranges
                // have no Guest owner PC; no nearest-symbol guess is made.
                map << "pool " << snapshot.process_id << ' ' << snapshot.context_id
                    << ' ' << found << ' ' << before.initialized
                    << ' ' << before.generation << ' ' << before.storage_generation
                    << ' ' << before.segment_recycles << ' ' << before.full_generation_clears
                    << ' ' << after.initialized << ' ' << after.generation
                    << ' ' << after.storage_generation << ' ' << after.segment_recycles
                    << ' ' << after.full_generation_clears << ' ' << after.pending_invalidation
                    << ' ' << after.retains_invalidated << ' ' << after.total_ranges
                    << ' ' << count << ' ' << omitted << '\n';
                for (const auto& range : after.ranges) {
                    map << "range " << range.location_descriptor << ' '
                        << range.entrypoint << ' ' << range.size << ' '
                        << static_cast<unsigned>(range.kind) << '\n';
                }
                retained += count;
                dropped += omitted;
            };
            for (const auto& runtime : runtimes) {
                if (!runtime->cpus)
                    continue;
                const auto snapshot = runtime->cpus->native_code_ranges(
                    maximum_ranges_per_context);
                if (snapshot.context_id)
                    write_pool(snapshot);
            }
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
            if (immutable_code_cache)
                write_pool({ 0, 0, immutable_code_cache->slab->GetCodeRanges(
                    maximum_ranges_per_context) });
#endif
            map << "end " << contexts << ' ' << retained << ' ' << dropped << '\n';
            map.close();
            output.marker("[perf-native-map] label=" + label + " path=" +
                native_code_map_output + " retained=" + std::to_string(retained) +
                " dropped=" + std::to_string(dropped));
        } catch (const std::exception& error) {
            output.marker(std::string { "[perf-native-map] write-error=" } + error.what());
        }
        native_code_map_begins.clear();
    };
    struct DisplayClockWindow {
        std::chrono::steady_clock::time_point started_at;
        std::uint64_t guest_started_at { };
        std::uint64_t pacer_started_at { };
        std::uint64_t host_sync_count { };
        std::uint64_t host_sync_deficit_total_nanoseconds { };
        std::uint64_t host_sync_deficit_max_nanoseconds { };
    };
    std::optional<DisplayClockWindow> display_clock_window;
    std::vector<std::uint32_t> foreground_processes;
    std::vector<std::uint32_t> visible_processes;
    using ClassSnapshot = std::tuple<std::optional<std::uint32_t>,
        std::optional<std::uint32_t>, std::uint32_t, std::size_t>;
    std::optional<ClassSnapshot> last_classes;
    std::optional<std::chrono::steady_clock::time_point>
        foreground_transition_throttle_started;
    std::pair<std::uint64_t, std::optional<std::uint32_t>>
        foreground_transition_throttle_identity;
    const auto observe_transition = [&](const CompatibilityKernel::ForegroundActivity& activity) {
        const auto identity = std::pair { activity.transition_generation, activity.process };
        if (!activity.transitioning || identity != foreground_transition_throttle_identity)
            foreground_transition_throttle_started.reset();
        foreground_transition_throttle_identity = identity;
    };
    const auto refresh_jit_runtime_classes = [&](bool quota_sample = false,
        std::size_t growth_budget = 0) {
        // Native dispatch only consumes task QoS and foreground roles from
        // this pass. Their changes, including adaptive boosts, are published
        // by the policy gate. Fork, exec and retirement invalidate the list.
        if (native_a32) {
            const bool changed = consume_poll_flag(poll_dirty->policy_changed);
            if (!jit_classes_dirty && !changed)
                return;
            jit_classes_dirty = false;
        }
        const auto active_process =
            initial_runtime->kernel->active_client_process_id();
        // Display stability is observational; live launch ownership controls
        // retention until native role/visibility policy takes over.
        const auto foreground = initial_runtime->kernel->foreground_activity();
        const auto transition_destination = foreground.transitioning
            ? foreground.process : std::nullopt;
        if (!native_a32) {
            // Only arm a newly observed transition here. Dispatch owns the
            // time limit even if the launch remains pending indefinitely.
            observe_transition(foreground);
            if (foreground.transitioning && !foreground_transition_throttle_started)
                set_interaction_throttle(true);
            const ClassSnapshot current { transition_destination, active_process,
                display_scanout_owner ? display_scanout_owner->kernel->process().pid : 0U,
                runtimes.size() };
            const bool policy_changed = consume_poll_flag(poll_dirty->policy_changed);
            if (!quota_sample && !jit_classes_dirty && !policy_changed && last_classes == current)
                return;
            jit_classes_dirty = false;
            last_classes = current;
            sample_input_owners();
        }
        const auto now = std::chrono::steady_clock::now();
        const auto large = jit_code_cache_governor.shared_capacity(JitSlabSize::Large);
        foreground_processes.clear();
        visible_processes.clear();
        for (auto& runtime : runtimes) {
            if (runtime->kernel->process().exited)
                continue;
            const auto process_id = runtime->kernel->process().pid;
            const auto& policy = *runtime->kernel->process().execution_policy;
            if (native_thread_qos || (darwin_version == DarwinGeneration::Ios6 &&
                    policy.type() == DarwinProcessType::AdaptiveDaemon))
                scheduler.set_task_qos_policy(process_id, policy.qos_policy());
            if (policy.role() == DarwinProcessRole::FocalUi)
                foreground_processes.push_back(process_id);
            const bool interactive = active_process == process_id ||
                transition_destination == process_id;
            if (!native_a32 && (interactive || runtime->image_activation_pending ||
                    policy.visible().value_or(false) || owns_input(process_id)))
                visible_processes.push_back(process_id);
            bool eviction = false;
            if (quota_sample && large && runtime->jit_cache_reservation &&
                runtime->jit_cache_reservation->shared_slab_bytes() < *large &&
                runtime->cpus->has_execution_resources()) {
                const auto growth = *large - runtime->jit_cache_reservation->shared_slab_bytes();
                eviction = observe_jit_eviction(*runtime, runtime->cpus->jit_recycled_code_bytes(),
                    !runtime->task_suspended &&
                    runtime->jit_cache_activity.idle_for(now) < jit_quota_refresh_period) &&
                    growth <= growth_budget;
                if (eviction)
                    growth_budget -= growth;
            }
            apply_jit_runtime_class(*runtime, JitClassTransition::Live, interactive, now, eviction);
        }
    };
    observed_display_submissions = initial_runtime->kernel->display_submitted_frames();
    auto last_display_submission = std::chrono::steady_clock::now();
    constexpr std::uint64_t internal_stability_vsync_pulses = 60;
    const auto transition_timestamp = [](const auto& timestamp) {
        if (!timestamp)
            return std::string { "none" };
        return std::to_string(timestamp->device_monotonic_time) + "/" +
               std::to_string(timestamp->host_steady_nanoseconds);
    };
    const auto format_transition_process = [](const auto& identity) {
        if (!identity)
            return std::string { "none" };
        return std::to_string(identity->process_id) + "/" +
               std::to_string(identity->incarnation);
    };
    const auto transition_terminal = [](const auto terminal) {
        using Terminal = KernelSharedState::ForegroundTransitionTerminalState;
        switch (terminal) {
        case Terminal::Pending:
            return std::string { "pending" };
        case Terminal::Stable:
            return std::string { "stable" };
        case Terminal::Cancelled:
            return std::string { "cancelled" };
        case Terminal::Superseded:
            return std::string { "superseded" };
        }
        return std::string { "unknown" };
    };
    const auto emit_foreground_transition_snapshot =
        [&](std::string_view phase) {
            const auto snapshot =
                initial_runtime->kernel->foreground_transition_snapshot();
            if (!snapshot) {
                output.marker("[transition-snapshot] phase=" +
                              std::string { phase } + " state=none");
                return;
            }
            output.marker(
                "[transition-snapshot] phase=" + std::string { phase } +
                " generation=" + std::to_string(snapshot->generation) +
                " token=" + std::to_string(snapshot->launch_token) +
                " input-sequence=" + std::to_string(snapshot->input_sequence) +
                " source=" + format_transition_process(snapshot->source) +
                " destination=" + format_transition_process(snapshot->destination) +
                " input-complete=" +
                transition_timestamp(snapshot->input_completed) + " spawned=" +
                transition_timestamp(snapshot->spawned) + " event-port-ready=" +
                transition_timestamp(snapshot->event_port_ready) +
                " lifecycle=" + transition_timestamp(snapshot->lifecycle) +
                " scene-committed=" +
                transition_timestamp(snapshot->scene_committed) +
                " vsync-disabled=" +
                transition_timestamp(snapshot->vsync_disabled) +
                " vsync-enabled=" +
                transition_timestamp(snapshot->vsync_enabled) +
                " destination-first-frame=" +
                transition_timestamp(snapshot->destination_first_frame) +
                " destination-first-frame-sequence=" +
                std::to_string(snapshot->destination_first_frame_sequence) +
                " first-content-change=" +
                transition_timestamp(snapshot->first_content_change) +
                " first-content-revision=" +
                std::to_string(snapshot->first_content_revision) +
                " last-content-change=" +
                transition_timestamp(snapshot->last_content_change) +
                " last-content-revision=" +
                std::to_string(snapshot->last_content_revision) +
                " terminal=" + transition_terminal(snapshot->terminal_state) +
                " terminal-time=" + transition_timestamp(snapshot->terminal));
        };
    const auto observe_transition_stability = [&]() {
        if (!transition_attribution.internal_stability_active.load(
                std::memory_order_acquire)) {
            return;
        }
        const auto vsync_pulses =
            initial_runtime->kernel->display_vsync_pulse_count();
        const auto content_revision =
            initial_runtime->kernel->display_content_revision();
        const auto display_time =
            initial_runtime->kernel->current_absolute_time();
        initial_runtime->kernel->note_foreground_transition_content_change(
            initial_runtime->kernel->display_content_owner_process_id(),
            content_revision);
        std::lock_guard lock { transition_attribution.mutex };
        ++transition_attribution.stability_observation_count;
        transition_attribution.stability_last_observed_content_revision =
            content_revision;
        transition_attribution.stability_last_observed_vsync_pulses =
            vsync_pulses;
        if (!transition_attribution.internal_stability_active.load(
                std::memory_order_relaxed) ||
            transition_attribution.awaiting_first_submission ||
            transition_attribution.first_submission_sequence == 0 ||
            transition_attribution.internal_stability_marker_emitted) {
            return;
        }
        if (!transition_attribution.stability_baseline_set) {
            transition_attribution.latest_content_revision = content_revision;
            transition_attribution.stability_baseline_vsync_pulses =
                vsync_pulses;
            transition_attribution.stability_baseline_display_time =
                display_time;
            transition_attribution.stability_baseline_set = true;
            return;
        }
        if (content_revision !=
            transition_attribution.latest_content_revision) {
            transition_attribution.latest_content_revision = content_revision;
            ++transition_attribution.stability_content_reset_count;
            transition_attribution.stability_baseline_set = false;
            transition_attribution.stability_baseline_display_time = 0;
        }
        if (!transition_attribution.stability_baseline_set) {
            transition_attribution.stability_baseline_vsync_pulses =
                vsync_pulses;
            transition_attribution.stability_baseline_display_time =
                display_time;
            transition_attribution.stability_baseline_set = true;
            return;
        }
        constexpr auto display_period =
            iokit_abi::display_vsync::period_absolute_time;
        constexpr auto internal_stability_display_time =
            internal_stability_vsync_pulses * display_period;
        if (display_time <
                transition_attribution.stability_baseline_display_time ||
            display_time -
                    transition_attribution.stability_baseline_display_time <
                internal_stability_display_time) {
            return;
        }
        transition_attribution.internal_stability_marker_emitted = true;
        transition_attribution.internal_stability_active.store(
            false, std::memory_order_release);
        const auto stable_nanoseconds = steady_nanoseconds();
        initial_runtime->kernel->mark_foreground_transition_stable();
        emit_foreground_transition_snapshot("stable");
        output.marker(
            "[transition] internal-stable id=" +
            std::to_string(transition_attribution.active_transition_id) +
            " sequence=" +
            std::to_string(transition_attribution.first_submission_sequence) +
            " content-revision=" +
            std::to_string(transition_attribution.latest_content_revision) +
            " delivered-vsync-pulses=" + std::to_string(vsync_pulses) +
            " stable-display-periods=" +
            std::to_string(
                (display_time -
                    transition_attribution.stability_baseline_display_time) /
                display_period) +
            " stable-ns=" + std::to_string(stable_nanoseconds) +
            " input-complete-ns=" +
            std::to_string(transition_attribution.input_complete_nanoseconds));
    };
    std::optional<std::chrono::steady_clock::time_point> guest_idle_since;
    std::uint64_t guest_timer_overshoot_samples { };
    std::uint64_t guest_timer_overshoot_total_nanoseconds { };
    std::uint64_t guest_timer_overshoot_max_nanoseconds { };
    std::optional<std::uint64_t> observed_guest_timer_deadline;
    DeadlineQueue<std::uint32_t, std::uint64_t> guest_deadlines;
    if (device_time_policy == DeviceTimePolicy::HostMappedInteractive) {
        realtime_pacer.emplace(
            initial_runtime->kernel->current_absolute_time(),
            options.time_dilation);
        std::optional<execution::ClockOrigin> origin;
        if (native_a32 && options.time_dilation == 1) {
            // Evaluate both domains at the very same instant. Subtracting
            // consecutive host and device samples would accumulate skew.
            const auto instant = std::chrono::steady_clock::now();
            const auto host_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                instant.time_since_epoch()).count();
            if (host_ns >= 0)
                origin = execution::ClockOrigin { static_cast<std::uint64_t>(host_ns),
                    realtime_pacer->device_time_at(instant) };
        }
        initial_runtime->kernel->set_absolute_time_source(
            [pacer = *realtime_pacer] {
                return pacer.allowed_device_monotonic_time();
            }, origin);
        const auto host_wall_time =
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count();
        if (host_wall_time > 0) {
            initial_runtime->kernel->set_wall_time(
                static_cast<std::uint64_t>(host_wall_time));
        }
        output.line("[clock] mode=virtual-rtc seed=host-once rate=1/" +
                    std::to_string(options.time_dilation) +
                    "-realtime timezone=guest");
    }
    // Interactive DeviceMonotonicTime is mapped to host steady time exactly
    // once. CPU execution accounting never advances this domain; after a slow
    // translated slice or host-backed syscall, the next synchronization moves
    // directly to the fixed mapping and services every due device without
    // rebasing it. Deterministic runs intentionally bypass this path.
    // Counter reads advance independently of scheduler rounds. Track the
    // device-service watermark separately so reads cannot skip due events.
    auto last_device_service_time =
        initial_runtime->kernel->current_absolute_time();
#if defined(__ANDROID__)
    JitPanelObserver jit_panel { !native_a32 && realtime_pacer && options.time_dilation == 1 };
    auto& panel_clock = native_a32 ? android_display_clock : jit_panel.clock;
    std::uint64_t next_panel_check {};
    std::int64_t last_panel_sample {};
    std::uint64_t last_panel_period {};
    unsigned panel_clock_reports {};
#endif
    std::uint64_t cached_sibling_local_timer_gen { };
    std::optional<std::uint64_t> next_sibling_local_timer_deadline;
    const auto service_sibling_devices_if_due = [&](std::uint64_t now) {
        if (indexed_polling) {
            auto shared = initial_runtime->kernel->shared_timer_deadline_snapshot();
            const auto local_gen =
                initial_runtime->kernel->local_device_timer_generation_snapshot();
            const bool shared_due = shared.deadline && *shared.deadline <= now;
            const bool local_due =
                cached_sibling_local_timer_gen != local_gen ||
                sibling_list_changed ||
                (next_sibling_local_timer_deadline &&
                    *next_sibling_local_timer_deadline <= now);
            if (!shared_due && !local_due)
                return;
            sibling_list_changed = false;
            std::optional<std::uint64_t> next_local;
            for (auto& runtime : runtimes) {
                if (runtime.get() == initial_runtime || runtime->kernel->process().exited)
                    continue;
                if (const auto due = runtime->kernel->service_sibling_devices_if_due(now, shared)) {
                    if (!next_local || *due < *next_local)
                        next_local = *due;
                }
            }
            next_sibling_local_timer_deadline = next_local;
            const auto after_gen =
                initial_runtime->kernel->local_device_timer_generation_snapshot();
            cached_sibling_local_timer_gen = after_gen == local_gen ? after_gen : 0U;
            return;
        }
        for (auto& runtime : runtimes) {
            if (runtime.get() == initial_runtime || runtime->kernel->process().exited)
                continue;
            runtime->kernel->service_time_dependent_devices(now);
        }
    };
    const auto synchronize_device_time_to_host = [&](std::uint64_t host_time) {
        const PerformanceLatencyScope latency { PerfLatencyKind::RuntimeDeviceService,
            performance_counters().cpu_source_diagnostics_enabled() };
        if (!realtime_pacer)
            return;
        const auto current_time = last_device_service_time;
        if (current_time >= host_time)
            return;
        const auto deficit = host_time - current_time;
        if (display_clock_window) {
            ++display_clock_window->host_sync_count;
            display_clock_window->host_sync_deficit_total_nanoseconds =
                deficit > std::numeric_limits<std::uint64_t>::max() -
                              display_clock_window
                                  ->host_sync_deficit_total_nanoseconds
                    ? std::numeric_limits<std::uint64_t>::max()
                    : display_clock_window
                              ->host_sync_deficit_total_nanoseconds +
                          deficit;
            display_clock_window->host_sync_deficit_max_nanoseconds = std::max(
                display_clock_window->host_sync_deficit_max_nanoseconds,
                deficit);
        }
        initial_runtime->kernel->advance_absolute_time(host_time);
        last_device_service_time = host_time;
#if defined(__ANDROID__)
        if (options.time_dilation == 1 && host_time >= next_panel_check) {
            next_panel_check = host_time + 40'000'000;
            const auto now = std::chrono::steady_clock::now();
            const auto observed = panel_clock.read(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    now.time_since_epoch()).count());
            if (observed.frame_ns != last_panel_sample) {
                // A nonzero sample also covers a verified nominal 60 Hz panel.
                // Re-enable presenter pacing if observations expire on pause.
                if (native_a32 && display_presenter &&
                    (observed.frame_ns != 0) != (last_panel_sample != 0))
                    display_presenter->set_source_paced(observed.frame_ns != 0);
                last_panel_sample = observed.frame_ns;
                const auto period = observed.period_ns ? observed.period_ns
                    : iokit_abi::display_vsync::period_absolute_time;
                // Project an observed edge forward before mapping so a sample
                // from before session start cannot clamp to the clock epoch.
                auto edge = std::chrono::steady_clock::time_point {
                    std::chrono::nanoseconds { observed.frame_ns } };
                const bool valid_edge = observed.frame_ns > 0;
                if (valid_edge) {
                    const auto step = std::chrono::nanoseconds { period };
                    if (edge < now)
                        edge += step * (1 + (now - edge) / step);
                }
                const auto anchor = valid_edge ? realtime_pacer->device_time_at(edge) : 0;
                initial_runtime->kernel->set_panel_cadence(period, anchor);
                if (!native_a32 && display_presenter && observed.period_ns != last_panel_period)
                    display_presenter->set_measured_display_period(
                        std::chrono::nanoseconds { observed.period_ns });
                if ((last_panel_period != observed.period_ns || !panel_clock_reports) &&
                    panel_clock_reports < 6) {
                    ++panel_clock_reports;
                    output.line(std::string(native_a32 ? "[native-a32] display-clock=" : "[jit] display-clock=") +
                        std::string(observed.period_ns ? "choreographer" :
                            (observed.frame_ns ? "nominal" : "fallback")) +
                        " period-ns=" + std::to_string(period));
                }
                last_panel_period = observed.period_ns;
            }
        }
#endif
        service_sibling_devices_if_due(host_time);
    };
    const auto synchronize_scheduler_time = [&](std::uint64_t guest_now) {
        const auto scheduler_time = duration_to_guest_ticks(
            guest_now,
            darwin::mach::thread_policy::absolute_time_units_per_second,
            guest_ticks_per_second);
        scheduler.synchronize_time(scheduler_time);
        scheduler.set_realtime_clock_ticks(scheduler_time);
    };
    const auto jit_work_observation_due =
        [&](std::chrono::steady_clock::time_point now, bool guest_quiet) {
            const auto activity = jit_work_signal->snapshot();
            return jit_work_scheduler.observation_due(
                JitWorkObservationGateRequest { now, activity.generation,
                    guest_quiet, activity.activation_pending,
                    activity.worker_active });
        };
    std::vector<JitWorkCandidate> candidates;
    const auto schedule_jit_profile_work = [&](JitWorkObservation observation,
                                               std::optional<
                                                   HostResourceController::
                                                       Clock::time_point>
                                                   host_compile_deadline,
                                               bool guest_quiet) {
        if (!profile_background_warming_enabled || interaction_throttle_active)
            return;
        if (!jit_work_observation_due(
                std::chrono::steady_clock::now(), guest_quiet)) {
            return;
        }
        const auto transition_destination =
            initial_runtime->kernel->foreground_application_process_id();
        const auto active_process =
            initial_runtime->kernel->active_client_process_id();
        const auto scanout_process =
            display_scanout_owner == nullptr
                ? std::optional<std::uint32_t> { }
                : std::optional<std::uint32_t> {
                      display_scanout_owner->kernel->process().pid
                  };

        candidates.clear();
        candidates.reserve(runtimes.size());
        for (const auto& runtime : runtimes) {
            std::erase_if(runtime->precompile_tasks,
                [](const auto& task) { return task.finished(); });
            const auto process_id = runtime->kernel->process().pid;
            JitWorkCandidate candidate;
            candidate.identity = process_id;
            candidate.exited = runtime->kernel->process().exited;
            candidate.image_activation_pending =
                runtime->image_activation_pending;
            candidate.foreground_transition_destination =
                transition_destination && *transition_destination == process_id;
            candidate.active_client =
                active_process && *active_process == process_id;
            candidate.scanout_owner =
                scanout_process && *scanout_process == process_id;
            candidate.guest_runnable =
                scheduler.process_runnable_count(process_id) != 0U;
            candidate.active_native_workers = static_cast<std::size_t>(
                std::count_if(runtime->precompile_tasks.begin(),
                    runtime->precompile_tasks.end(), [](const auto& task) {
                        return task.target == JitPrecompileTarget::NativeCode;
                    }));
            candidate.active_portable_workers =
                runtime->precompile_tasks.size() -
                candidate.active_native_workers;
            candidate.worker_capacity = runtime->cpus->precompile_lane_count();
            const auto interactive_role =
                candidate.image_activation_pending ||
                candidate.foreground_transition_destination ||
                candidate.active_client || candidate.scanout_owner;
            if (!candidate.exited &&
                runtime->precompile_tasks.size() < candidate.worker_capacity &&
                runtime->cpus->has_execution_resources() &&
                (interactive_role ||
                    (!guest_quiet && candidate.guest_runnable) ||
                    (guest_quiet && profile_offline_warming_enabled))) {
                // Current demand is merged only at a Guest-quiet safe
                // boundary. While Guest code is runnable, the independent
                // executor consumes only the frozen prior-image queue.
                if (guest_quiet && interactive_role)
                    runtime->cpus->refresh_translation_profile();
                if (interactive_role || !candidate.guest_runnable) {
                    if (const auto phase = runtime->cpus->next_precompile_phase(
                            JitPrecompileTarget::NativeCode,
                            JitPrecompileSource::DemandProfile)) {
                        candidate.native_phase_priority =
                            static_cast<std::size_t>(*phase);
                    }
                }
                if (candidate.image_activation_pending ||
                    (guest_quiet && profile_offline_warming_enabled)) {
                    if (const auto phase = runtime->cpus->next_precompile_phase(
                            JitPrecompileTarget::PortableIr,
                            JitPrecompileSource::DemandProfile)) {
                        candidate.portable_phase_priority =
                            static_cast<std::size_t>(*phase);
                    }
                }
            }
            candidates.push_back(candidate);
        }

        const auto schedule = jit_work_scheduler.schedule(
            JitWorkScheduleRequest { candidates, observation, true, true,
                guest_quiet, guest_quiet && profile_offline_warming_enabled,
                translation_lanes });
        record_jit_schedule_skips(schedule);
        for (const auto& planned : schedule.work()) {
            auto* runtime = runtime_index.find(
                static_cast<std::uint32_t>(planned.candidate_identity));
            if (runtime == nullptr || runtime->kernel->process().exited) {
                record_precompile_schedule_skip(
                    PrecompileScheduleSkip::NoRuntime);
                continue;
            }
            if (runtime->precompile_tasks.size() >=
                runtime->cpus->precompile_lane_count()) {
                record_precompile_schedule_skip(
                    PrecompileScheduleSkip::TaskBusy);
                continue;
            }
            if (planned.phase_priority >= jit_precompile_phase_count) {
                record_precompile_schedule_skip(
                    PrecompileScheduleSkip::NoPhase);
                continue;
            }
            const auto phase =
                static_cast<JitPrecompilePhase>(planned.phase_priority);
            const auto target = planned.target == JitScheduledTarget::NativeCode
                                    ? JitPrecompileTarget::NativeCode
                                    : JitPrecompileTarget::PortableIr;
            const auto work_kind =
                planned.work_class == JitWorkClass::OfflinePortable
                    ? HostWorkKind::OfflineCompile
                    : HostWorkKind::BackgroundCompile;
            const auto expected_epoch = runtime->work_epoch.current();
            const auto decision = planned.decision;
            auto precompile_task = host_resources.submit_cancellable(
                work_kind, host_compile_deadline,
                [runtime, expected_epoch, decision, phase, target,
                    &precompile_blocks_by_phase, &precompile_blocks_by_target,
                    &record_precompile_outcomes,
                    jit_work_signal](const HostWorkToken& token) {
                    static thread_local const bool named = [] {
                        name_runtime_thread("ilemu-compile");
                        return true;
                    }();
                    static_cast<void>(named);
                    const auto source = JitPrecompileSource::DemandProfile;
                    const auto result = runtime->cpus->precompile_pending(
                        decision.maximum_blocks, decision.budget_nanoseconds,
                        target,
                        [runtime, expected_epoch, &token] {
                            return token.cancelled() ||
                                   runtime->precompile_stop_requested(
                                       expected_epoch);
                        },
                        source);
                    record_precompile_outcomes(result, source);
                    const auto compiled =
                        target == JitPrecompileTarget::NativeCode
                            ? result.native_compiled
                            : result.portable_generated;
                    precompile_blocks_by_phase[static_cast<std::size_t>(phase)]
                        .fetch_add(compiled, std::memory_order_relaxed);
                    precompile_blocks_by_target[static_cast<std::size_t>(
                                                    target)]
                        .fetch_add(compiled, std::memory_order_relaxed);
                    jit_work_signal->notify_work();
                },
                std::chrono::nanoseconds {
                    static_cast<std::chrono::nanoseconds::rep>(
                        decision.budget_nanoseconds) });
            if (precompile_task) {
                if (std::find(precompiling_runtimes.begin(), precompiling_runtimes.end(),
                        runtime) == precompiling_runtimes.end())
                    precompiling_runtimes.push_back(runtime);
                runtime->precompile_tasks.push_back(
                    RuntimePrecompileTask { std::move(precompile_task), target,
                        jit_work_signal->track(JitWorkActivityKind::Worker) });
                ++precompile_tasks_by_phase[static_cast<std::size_t>(phase)];
                ++precompile_tasks_by_target[static_cast<std::size_t>(target)];
            } else {
                record_precompile_schedule_skip(
                    PrecompileScheduleSkip::HostRejected);
            }
        }
    };
    auto next_catalog_poll = std::chrono::steady_clock::now();
    // Dispatch leases use the guest timeline in bounded sessions. Cache
    // maintenance continues to measure actual host inactivity separately.
    const auto dispatch_clock = [&] {
        using Clock = std::chrono::steady_clock;
        if (lane_policy.host_mapped)
            return Clock::now();
        return Clock::time_point { std::chrono::nanoseconds {
            initial_runtime->kernel->current_absolute_time() } };
    };
    auto last_input_dispatch = dispatch_clock();
    auto last_frame_dispatch = last_input_dispatch;
    auto last_interactive_host_activity = std::chrono::steady_clock::now();
    std::uint64_t interaction_generation { };
    std::optional<std::uint32_t> input_receiver_process;
    const auto cancel_idle_purge = [&] {
#if defined(__ANDROID__) && defined(M_PURGE)
        runtime_reaper.cancel_idle_purge();
#endif
    };
    const auto note_interactive_host_activity = [&]() {
        cancel_idle_purge();
        last_interactive_host_activity = std::chrono::steady_clock::now();
        last_input_dispatch = lane_policy.host_mapped ? last_interactive_host_activity : dispatch_clock();
        input_receiver_process =
            initial_runtime->kernel->graphics_input_receiver_process_id();
        if (++interaction_generation == 0U)
            ++interaction_generation;
        // Native execution has no compiler work to interrupt. Leave the
        // host pool asleep while still recording input activity above.
        if (native_a32)
            return;
        set_interaction_throttle(true);
        jit_work_signal->notify_work();
    };
    auto touch_deadline = std::chrono::steady_clock::time_point {};
    const auto enqueue_sampled_touch = [&](const TouchInput& input) {
        const auto now = std::chrono::steady_clock::now();
        touch_deadline = input.host_sample_time.value_or(now) + std::chrono::milliseconds { 6 };
        if (input.host_sample_time && now > *input.host_sample_time)
            frame_work.touch_delay_us += static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    now - *input.host_sample_time).count());
        ++frame_work.touch_samples;
        const auto timestamp = realtime_pacer && input.host_sample_time
            ? std::optional { realtime_pacer->device_time_at(
                  *input.host_sample_time) }
            : std::nullopt;
        initial_runtime->kernel->enqueue_touch_input(input, timestamp);
    };
    SessionDiagnostics diagnostics { *initial_runtime, runtimes, scheduler,
        display_presenter.get(), output };
    std::vector<XnuScheduledSlice> scheduled_batch;
    scheduled_batch.reserve(execution_channel_count + async_native);
    // The control owner retains these heap pointers from reservation through
    // preparation. No runtime is retired within a dispatch or refill.
    std::vector<Runtime*> reserved_runtimes(async_native ? execution_channel_count + 1 : guest_processor_count);
    // Native batches can reuse a virtual processor. Only JIT diagnostics
    // consume per-processor contexts, so native reservations never index them.
    std::vector<DiagnosticSchedulerDispatchContext> dispatch_contexts(native_a32 ? 0 : guest_processor_count);
    std::optional<XnuThreadId> deferred_same_vm_thread;
    unsigned deferred_same_vm_skips = 0;
    std::vector<PreparedGuestSlice> prepared_slices;
    prepared_slices.reserve(execution_channel_count + async_native);
    std::vector<GuestExecutionRequest*> execution_requests;
    execution_requests.reserve(execution_channel_count);
    std::vector<XnuThreadId> input_receivers;
    std::vector<std::uint32_t> providers;
    // Poll active lanes using the most recent dispatch's IPC priorities.
    std::optional<XnuThreadId> ipc_dependency_thread;
    std::vector<std::uint32_t> ipc_boosted_pids;
    std::vector<std::size_t> pending_event_candidates;
    std::optional<CompatibilityKernel::PollEpoch> previous_poll_epoch;
    unsigned consecutive_poll_epoch_retries { };
    std::uint64_t previous_mach_poll { };
    // Retain the type-erased callback as well as the batch buffers. Converting
    // its captured references to std::function on every run allocates a new
    // callback object at each CPU channel handoff.
    const auto collect_host_events = [&] {
        // The active window owns Guest state. Collect host events only;
        // Guest injection and commands wait until that ownership returns.
        if (display_presenter && !display_presenter->poll_events()) {
            hard_stop = true;
            urgent_host_generation.fetch_add(1, std::memory_order_release);
        }
        if (live_control)
            for (auto& command : live_control->poll()) {
                pending_control_commands.push_back(std::move(command));
                urgent_host_generation.fetch_add(1, std::memory_order_release);
            }
    };
    // An empty callback also disables the coordinator's per-window clock
    // samples and timed frontend polls in headless sessions.
    const std::function<void()> service_host = display_presenter || live_control
        ? std::function<void()> { std::cref(collect_host_events) } : std::function<void()> {};

    std::vector<std::uint32_t> active_ui;
    host.run_guest_control(!native_a32, [&](bool independent_event_owner) {
        control_owner = true;
        name_runtime_thread("ilemu-control");
        auto* physical_input = PhysicalInput::current;
        PhysicalInput::Binding input_binding { physical_input,
            [execution = guest_execution_coordinator.get(), &urgent_host_generation, &cancel_idle_purge] {
                cancel_idle_purge();
                urgent_host_generation.fetch_add(1, std::memory_order_release);
                execution->notify_host_completion();
                interrupt_gles_host_wait();
            } };
        // Native singleton turns always run on this owner. A combined
        // display/control loop can use the same bounded runner exchange
        // as a dedicated owner. The scope restores affinity on return.
        using ControlMode = execution::ExecutorFactory::ControlMode;
        const bool headless = native_a32 && !display_presenter && !live_control;
        const auto execution_scope = native_a32 || independent_event_owner
            ? options.executor_factory.enter_control(native_a32 ? 1U : execution_channel_count,
                  headless ? ControlMode::Headless
                      : native_a32 && guest_processor_count == 1
                          ? ControlMode::InteractiveUniprocessor
                          : ControlMode::Interactive)
            : nullptr;
        bool guest_frame_presented = false;
        bool background_isolated = false;
        if (native_a32) {
            output.marker("[native-a32] initial-host-channels=" +
                std::to_string(execution_channel_count) +
                " guest-processors=" + std::to_string(guest_processor_count));
        } else if (independent_event_owner) {
            output.marker("[execution] separate-event-owner singleton-on-control=1 multi-control-lane=1");
        }
        if (touch_replay)
            touch_replay->start();

    const JitSliceAccounting jit_accounting { scheduler, guest_execution_policy,
        guest_parallelism_policy, guest_dispatch_policy };
    const auto commit_slices = [&](std::span<PreparedGuestSlice> completed,
        std::size_t entered_lanes, bool display_callback_pending, bool display_callback_work_active,
        std::optional<XnuThreadId> display_inflight_callback_thread) {
        std::uint64_t scheduler_round_ticks = 0;
        if (!async_jit_round.active)
            pending_kernel_entries = completed;
        // A remote callback can append a quiesced VM to this suffix. Do not
        // recursively enter its kernel while dispatching the current SVC.
        for (std::size_t i = 0; ; ++i) {
            if (async_native)
                completed = lanes.ready;
            if (i == completed.size())
                break;
            auto& prepared = completed[i];
            if (!async_jit_round.active)
                pending_kernel_entries = pending_kernel_entries.subspan(1);
            if (!native_a32 && prepared.execution.error)
                std::rethrow_exception(prepared.execution.error);
            auto& runtime = *prepared.runtime;
            // This JIT result is now the current entry. Exclude it from
            // pending-tick and remote state queries during its own dispatch.
            if (async_jit_round.active)
                prepared.runtime = nullptr;
            if (native_a32) {
                // A collected result can outlive its slot. Validate its unique
                // reservation before handling even a failed runner completion.
                if (prepared.deferred_svc &&
                    !scheduler.activate_native_slice(prepared.scheduled))
                    continue;
                native_process_runtime.record_runner_started(runtime);
                native_process_runtime.record_low_address_assist(runtime,
                    prepared.execution.result.low_address_assisted_instructions);
                if (native_process_runtime.finish_failed_child(
                        prepared.execution.error, runtime, *initial_runtime, scheduler)) {
                    continue;
                }
            }
            const auto* scheduled = &prepared.scheduled;
            if (prepared.execution.skipped_before_entry && runtime.kernel->process().exited) {
                scheduler.remove_process(runtime.kernel->process().pid);
                guest_execution_policy.forget_process(runtime.kernel->process().pid);
                guest_parallelism_policy.forget_process(runtime.kernel->process().pid);
                continue;
            }
            // Successful native activation above already validated the
            // pending thread. Direct turns can mutate the scheduler in an SVC.
            if (!(native_a32 && prepared.deferred_svc) && !scheduler.contains(scheduled->thread))
                continue;
            if (!native_a32 && !jit_accounting.commit_entry(*scheduled, prepared.execution,
                    prepared.budget, entered_lanes))
                continue;
            if (native_a32) {
                const auto slot = scheduled->thread.thread;
                auto& credit = runtime.native_compute_credits[slot];
                const auto& native_dispatch = *prepared.execution.native_dispatch;
                credit = NativeProcessRuntime::compute_credit(credit, native_dispatch.watchdog_expired,
                    prepared.execution.result.host_execution_ns, native_dispatch.svc_exits,
                    prepared.execution.result.svc.has_value());
            }
            const auto index = prepared.thread_index;
            const bool single_step = prepared.execution.single_step;
            auto& cpu = *prepared.execution.cpu;
            auto quantum_ticks = quantum_elapsed_ticks(prepared.execution);
            auto result = std::move(prepared.execution.result);
            auto host_execution_ns = result.host_execution_ns;
            if (prepared.host_tick_budget_limited &&
                result.ticks_consumed >= prepared.execution.tick_budget)
                result.host_yielded = true;
            if (performance_counters().cpu_source_diagnostics_enabled() &&
                result.svc_calls != 0 && result.ticks_consumed < 10'000U) {
                if (diagnostic_svc_spin_thread != scheduled->thread) {
                    diagnostic_svc_spin_thread = scheduled->thread;
                    diagnostic_svc_spin_calls = 0;
                    diagnostic_svc_spin_report_at = 1'000;
                }
                diagnostic_svc_spin_calls += result.svc_calls;
                if (diagnostic_svc_spin_calls >=
                    diagnostic_svc_spin_report_at) {
                    const auto& registers = cpu.registers();
                    output.line(
                        "[perf] svc-spin pid=" +
                        std::to_string(scheduled->thread.process) +
                        " thread=" + std::to_string(scheduled->thread.thread) +
                        " calls=" + std::to_string(diagnostic_svc_spin_calls) +
                        " r12=" + std::to_string(registers[12]) +
                        " r0=" + std::to_string(registers[0]) +
                        " pc=" + std::to_string(registers[15]) + " lr=" +
                        std::to_string(registers[14]) + " display-pending=" +
                        std::to_string(display_callback_pending));
                    diagnostic_svc_spin_report_at *= 10U;
                }
            } else {
                diagnostic_svc_spin_thread.reset();
                diagnostic_svc_spin_calls = 0;
                diagnostic_svc_spin_report_at = 1'000;
            }
            if (result.file_page_fault)
                runtime.kernel->wait_for_file_page(cpu, *result.file_page_fault);
            if (prepared.deferred_svc && result.svc) {
                // Only the host-mapped JIT policy charges wall time for a
                // deferred syscall. Native credit uses the runner time alone.
                const auto dispatch_started = !native_a32 && lane_policy.host_mapped
                    ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
                const auto cpu_started = thread_cpu_time ? thread_cpu_time() : 0U;
                // Dispatch can join workers, but cannot admit new ones.
                const bool check_peers = lanes.outstanding() != 0;
                const auto pre_reads = check_peers ? runtime.memory->native_shared_read_mask() : 0U;
                const auto pre_writes = check_peers ? runtime.memory->native_shared_write_mask() : 0U;
                active_thread_accounting = std::pair {
                    scheduled->thread, result.ticks_consumed };
                runtime.kernel->dispatch(cpu, *result.svc);
                if (check_peers)
                    lanes.quiesce_conflicts(runtime, pre_reads, pre_writes);
                if (thread_cpu_time)
                    quantum_ticks += cpu_time_ticks(thread_cpu_time() - cpu_started);
                if (!native_a32 && lane_policy.host_mapped)
                    host_execution_ns += static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - dispatch_started).count());
                active_thread_accounting.reset();
                // UserDefined2 is shared by deferred SVC and host cooperation.
                // The explicit host-only marker remains attached to the result;
                // only the reason explicitly requested by the serial kernel
                // dispatch represents the guest thread's scheduler state here.
                result.reason = cpu.consume_requested_halt_reason();
            }
            if (const auto handoff =
                    runtime.kernel->consume_scheduler_handoff(index)) {
                scheduler_handoff_thread = *handoff;
            }
            scheduler_round_ticks =
                std::max(scheduler_round_ticks, result.ticks_consumed);
            stopped_pid = runtime.kernel->process().pid;
            stopped_cpu = index;
            // SessionDiagnostics::stopped only reports these two fields.
            // Do not retain a file-page ticket or copy the entire CPU result.
            stopped_result.fault = result.fault;
            stopped_result.exception = result.exception;
            consumed_ticks += result.ticks_consumed;
            if (bounded_execution) {
                remaining_ticks -=
                    std::min(remaining_ticks, result.ticks_consumed);
            }
            bool debug_stop = result.debug_breakpoint.has_value() ||
                              (single_step && !result.file_page_fault);
            std::uint8_t debug_signal = gdb_signal::trap;
            const auto fatal_result = result.fault ||
                                      result.architectural_exception ||
                                      !result.exception.empty() ||
                                      Dynarmic::Has(result.reason,
                                          Dynarmic::HaltReason::UserDefined4);
            auto fatal_signal = gdb_signal::illegal_instruction;
            if (fatal_result) {
                if (result.fault)
                    fatal_signal = gdb_signal::segmentation_fault;
                else if (result.architectural_exception &&
                    result.architectural_exception->kind == CpuException::Kind::Breakpoint)
                    fatal_signal = gdb_signal::trap;
                const auto& registers = cpu.registers();
                std::ostringstream failure;
                failure << (result.fault || result.architectural_exception
                                   ? "[cpu] exception pid=" : "[cpu] fatal pid=")
                        << runtime.kernel->process().pid
                        << " cpu=" << index << " pc=0x" << std::hex
                        << registers[15] << " lr=0x" << registers[14];
                if (result.fault) {
                    failure << " fault=0x" << result.fault->address
                            << " access=0x"
                            << static_cast<unsigned>(result.fault->access)
                            << " size=0x" << result.fault->size;
                }
                if (!result.exception.empty())
                    failure << " exception=\"" << result.exception << '"';
                if (result.architectural_exception) {
                    failure << " exception-kind="
                            << static_cast<unsigned>(result.architectural_exception->kind)
                            << " exception-pc=0x" << result.architectural_exception->pc;
                }
                output.line(failure.str());
            }
            auto completion = native_a32 ? XnuSliceCompletion::HostCooperate
                                         : XnuSliceCompletion::Continue;
            bool scheduler_completed = false;
            if (Dynarmic::Has(
                    result.reason, Dynarmic::HaltReason::UserDefined5)) {
                completion = runtime.kernel->thread_awaits_host(index)
                    ? XnuSliceCompletion::HostAwait : XnuSliceCompletion::Block;
                if (!native_a32 && completion == XnuSliceCompletion::HostAwait) {
                    const auto display = runtime.kernel->display_vsync_scheduling_snapshot();
                    runtime.frame_continuation.park(display, index,
                        runtime.kernel->host_wait_ticket(index), std::chrono::steady_clock::now());
                }
            } else if (Dynarmic::Has(
                           result.reason, Dynarmic::HaltReason::UserDefined6) &&
                       runtime.pending_exec) {
                quiesce_vm(runtime.kernel->process().pid);
                auto pending = std::move(*runtime.pending_exec);
                runtime.pending_exec.reset();
                const auto path = std::move(pending.image.requested_path);
                const auto image_epoch =
                    runtime.begin_image_transition(host_resources);
                std::erase(preparing_runtimes, &runtime);
                jit_classes_dirty = true;
                try {
                    if (catalog_maintenance)
                        catalog_maintenance->poll(*initial_runtime->kernel, true);
                    debug_target.notify_exec(runtime.kernel->process().pid);
                    runtime_reaper.retire_exec_image(*runtime.memory);
                    ProcessLoader exec_loader { rootfs, *runtime.memory,
                        guest_architecture, session_catalog ? session_catalog->index() : nullptr,
                        darwin_version, pie_floor };
                    auto loaded = exec_loader.load(
                        std::move(pending.image), pending.environment);
                    if (native_a32)
                        runtime.memory->set_native_image_probe_address(loaded.main_header);
                    runtime.kernel->set_process_arguments(
                        loaded.arguments, pending.environment);
                    runtime.kernel->set_process_image(path,
                        loaded.executable.code_signature_entitlements(),
                        &loaded.dynamic_linker, &loaded.executable);
                    runtime.kernel->prepare_exec(pending.processor);
                    auto& exec_cpu = runtime.cpus->cpu(pending.processor);
                    exec_cpu.reset();
                    exec_cpu.registers()[13] = loaded.stack_pointer;
                    exec_cpu.registers()[15] = loaded.entry_point;
                    exec_cpu.set_cpsr(0x10);
                    const auto process_id = runtime.kernel->process().pid;
                    const auto exec_foreground = initial_runtime->kernel->foreground_activity();
                    const bool transition_destination =
                        exec_foreground.transitioning && exec_foreground.process == process_id;
                    const auto exec_active_process =
                        initial_runtime->kernel->active_client_process_id();
                    const auto interactive_activation =
                        transition_destination || exec_active_process == process_id;
                    apply_jit_runtime_class(runtime, JitClassTransition::ReplacedImage,
                        interactive_activation, std::chrono::steady_clock::now());
                    assign_jit_process_profile(runtime, loaded,
                        precompile_phase_for_lifecycle(interactive_activation));
                    runtime.kernel->install_loaded_image_hle(
                        exec_cpu, std::make_shared<MachOImage>(std::move(loaded.executable)));
                    runtime.kernel->install_loaded_image_hle(
                        exec_cpu, std::make_shared<MachOImage>(std::move(loaded.dynamic_linker)));
                    precompile_startup_profile(runtime, loaded.executable_path);
                    observe_runtime_jit_memory_counted(runtime);
                    runtime.activate_image_epoch(image_epoch);
                    static_cast<void>(scheduler.complete_slice(
                        scheduled->thread,
                        XnuSliceCharge { result.ticks_consumed, quantum_ticks },
                        XnuSliceCompletion::Block,
                        XnuTimeAccounting::Deferred));
                    static_cast<void>(scheduler.replace_process_threads(
                        scheduled->thread, runtime.kernel->process().thread_base_priority,
                        pending_thread_ticks));
                    if (native_thread_qos) {
                        const auto& policy = *runtime.kernel->process().execution_policy;
                        scheduler.set_task_qos_policy(process_id, policy.qos_policy());
                        static_cast<void>(scheduler.set_requested_qos(
                            scheduled->thread, policy.main_thread_qos()));
                    } else if (runtime.kernel->process().execution_policy->type() ==
                        DarwinProcessType::LegacyAppleDaemon) {
                        static_cast<void>(scheduler.set_legacy_daemon_background(
                            scheduled->thread, runtime.kernel->process().thread_base_priority,
                            true));
                    }
                    guest_execution_policy.forget_process(
                        runtime.kernel->process().pid);
                    guest_parallelism_policy.forget_process(
                        runtime.kernel->process().pid);
                    std::fill(runtime.allocated.begin(),
                        runtime.allocated.end(), false);
                    runtime.allocated[pending.processor] = true;
                    if (native_a32 && transition_destination)
                        prepare_execution(&runtime, image_epoch, scheduled->thread.thread, transition_destination, false);
                    scheduler_completed = true;
                } catch (const std::exception& error) {
                    output.line("[process] exec failed pid=" +
                                std::to_string(runtime.kernel->process().pid) +
                                " path=" + path +
                                " error=" + error.what());
                    runtime.kernel->exit_process(127);
                    completion = XnuSliceCompletion::Terminate;
                }
            } else if (fatal_result) {
                if (gdb_server) {
                    debug_stop = true;
                    debug_signal = fatal_signal;
                } else if (runtime.kernel->handle_cpu_exception(cpu, result)) {
                    completion = runtime.kernel->process().exited
                        ? XnuSliceCompletion::Terminate
                        : runtime.kernel->cpu_exception_pending(index)
                            ? XnuSliceCompletion::Block : XnuSliceCompletion::Continue;
                } else if (runtime.kernel->process().pid !=
                           initial_runtime->kernel->process().pid) {
                    runtime.kernel->exit_process(
                        0, fatal_signal);
                    completion = XnuSliceCompletion::Terminate;
                } else {
                    if (native_a32)
                        runtime.kernel->exit_process(0, fatal_signal);
                    completion = XnuSliceCompletion::Terminate;
                    hard_stop = true;
                }
            } else if (Dynarmic::Has(result.reason,
                           Dynarmic::HaltReason::CacheInvalidation)) {
                // Dynarmic may return after completing a shared code-cache
                // invalidation at a safe host boundary. This is not a guest
                // wait or scheduler state transition; resume the same runnable
                // slice.
                completion = XnuSliceCompletion::Continue;
            } else if (Dynarmic::Has(
                           result.reason, Dynarmic::HaltReason::UserDefined1)) {
                completion = XnuSliceCompletion::Terminate;
            } else if (Dynarmic::Has(
                           result.reason, Dynarmic::HaltReason::UserDefined8)) {
                if (const auto request =
                        runtime.kernel->consume_scheduler_yield(index);
                    request) {
                    if (performance_counters()
                            .cpu_source_diagnostics_enabled() &&
                        display_callback_pending &&
                        diagnostic_display_yield_count++ < 32U) {
                        output.line(
                            "[perf] display-yield source=" +
                            std::to_string(scheduled->thread.process) + ":" +
                            std::to_string(scheduled->thread.thread) +
                            " handoff=" +
                            (scheduler_handoff_thread
                                    ? std::to_string(
                                          scheduler_handoff_thread->process) +
                                          ":" +
                                          std::to_string(
                                              scheduler_handoff_thread->thread)
                                    : "none") +
                            " depress=" + std::to_string(request->depress));
                    }
                    if (request->depress) {
                        const auto duration_ticks = duration_to_guest_ticks(
                            request->duration_milliseconds,
                            xnu::scheduler::milliseconds_per_second,
                            guest_ticks_per_second);
                        static_cast<void>(scheduler.depress(
                            scheduled->thread, duration_ticks));
                    }
                }
                completion = XnuSliceCompletion::Yield;
            } else if (result.host_yielded) {
                // Host cooperation is not a Guest AST or a guest scheduler
                // yield. Preserve the current quantum and priority while
                // releasing only the emulator's queue-head continuation so an
                // equal-priority peer can run after a wall-time-expensive
                // translation or immediate SVC.
                completion = XnuSliceCompletion::HostCooperate;
            } else if (Dynarmic::Has(
                           result.reason, Dynarmic::HaltReason::UserDefined2)) {
                // XNU AST preemption retains the current quantum. The
                // scheduler requeues this thread at the head of its
                // priority, while a higher priority still wins selection.
                completion = XnuSliceCompletion::Continue;
            } else if (result.ticks_consumed == 0 && !debug_stop &&
                !(native_a32 && result.svc)) {
                // A runnable CPU returning without executing an instruction
                // and without a classified wait/exit/fault would otherwise
                // make the unbounded scheduler spin forever. This is an
                // internal emulation failure, not a normal stop condition.
                std::ostringstream error;
                error << "scheduler made no progress for pid="
                      << runtime.kernel->process().pid << " cpu=" << index
                      << " pc=0x" << std::hex << cpu.registers()[15]
                      << " halt_reason=0x"
                      << static_cast<std::uint64_t>(result.reason);
                throw std::runtime_error { error.str() };
            }
            if (!native_a32 && completion == XnuSliceCompletion::Yield &&
                (runtime.frame_continuation.resumed(index) ||
                    display_inflight_callback_thread == scheduled->thread)) {
                frame_yield.record(scheduled->thread, runtime.kernel->display_vsync_scheduling_snapshot());
            }
            if (native_a32 && completion == XnuSliceCompletion::Yield) {
                native_event_yielded_thread = scheduled->thread;
            } else if (completion == XnuSliceCompletion::Yield &&
                frame_yield.issuer() != scheduled->thread && display_callback_work_active &&
                ((display_urgent_thread &&
                     *display_urgent_thread == scheduled->thread) ||
                    (display_urgent_receiver_thread &&
                        *display_urgent_receiver_thread == scheduled->thread) ||
                    (display_inflight_callback_thread &&
                        *display_inflight_callback_thread ==
                            scheduled->thread))) {
                // A receiver can yield before any frame has begun. Keep
                // this short-lived handoff separate from a frame yield.
                display_yielded_thread = scheduled->thread;
            }
            if (!scheduler_completed) {
                if (!native_a32 && lane_policy.host_mapped) {
                    completion = guest_execution_policy.observe(scheduled->thread,
                        completion, result.translated_code, host_execution_ns,
                        prepared.execution.host_slice_budget, result.ticks_consumed,
                        prepared.execution.host_deadline);
                }
                const auto slice_completed = scheduler.complete_slice(
                    scheduled->thread,
                    XnuSliceCharge { result.ticks_consumed, quantum_ticks }, completion,
                    XnuTimeAccounting::Deferred);
                if (slice_completed && completion == XnuSliceCompletion::Block)
                    runtime.kernel->notify_thread_blocked(index);
                if (completion == XnuSliceCompletion::Terminate &&
                    runtime.kernel->process().exited) {
                    quiesce_vm(runtime.kernel->process().pid);
                    scheduler.remove_process(runtime.kernel->process().pid);
                    guest_execution_policy.forget_process(
                        runtime.kernel->process().pid);
                    guest_parallelism_policy.forget_process(
                        runtime.kernel->process().pid);
                }
            }
            if (gdb_server && gdb_server->poll_interrupt()) {
                debug_stop = true;
                debug_signal = gdb_signal::interrupt;
            }
            if (debug_stop && gdb_server && !hard_stop) {
                const GdbThreadId stopped_thread {
                    runtime.kernel->process().pid,
                    static_cast<std::uint32_t>(index + 1U)
                };
                debug_target.set_current_thread(stopped_thread);
                auto request = gdb_server->command_loop(
                    debug_target, stopped_thread, debug_signal, true);
                if (request.kind == GdbResumeKind::Detach) {
                    debug_target.remove_all_breakpoints();
                    gdb_server->detach();
                    gdb_server.reset();
                    debug_request.reset();
                    for (auto& candidate : runtimes) {
                        for (std::size_t processor = 0;
                            processor < candidate->cpus->size(); ++processor) {
                            candidate->cpus->cpu(processor)
                                .set_debug_breakpoints_enabled(false);
                        }
                    }
                } else if (request.kind == GdbResumeKind::Kill) {
                    hard_stop = true;
                } else {
                    debug_request = request;
                    if (fatal_result &&
                        request.kind == GdbResumeKind::Continue &&
                        runtime.kernel->process().pid !=
                            initial_runtime->kernel->process().pid) {
                        runtime.kernel->exit_process(0,
                            fatal_signal);
                        scheduler.remove_process(
                            runtime.kernel->process().pid);
                        guest_execution_policy.forget_process(
                            runtime.kernel->process().pid);
                        guest_parallelism_policy.forget_process(
                            runtime.kernel->process().pid);
                    }
                }
            }
            if (hard_stop && !async_native)
                break;
        }
        if (!async_jit_round.active)
            pending_kernel_entries = {};
        return scheduler_round_ticks;
    };
    const auto commit_ready = [&] {
        if (lanes.ready.empty())
            return;
        commit_slices(lanes.ready, 0, false, false, {});
        lanes.ready.clear();
    };
    const auto drain_all_and_commit = [&] {
        if (lanes.outstanding())
            lanes.drain();
        commit_ready();
    };
    const auto activation_prepare_lead =
        JitWorkScheduler::activation_preparation_window(translation_lanes);
    using DisplaySnapshot = CompatibilityKernel::DisplayVSyncSchedulingSnapshot;
    const DisplaySnapshot empty_display_snapshot;
    while ((!bounded_execution || remaining_ticks != 0) &&
           !initial_runtime->kernel->process().exited && !hard_stop &&
           !host.stop_requested()) {
        SerialPhaseDiagnostics serial_phase { output };
        // Worker requests reside in stable per-channel storage.
        lanes.try_collect();
        commit_ready();
        if (!async_native) {
            execution_requests.clear();
            prepared_slices.clear();
        }
        scheduled_batch.clear();
        if (!pending_native_trims.empty()) {
            for (const auto pid : pending_native_trims) {
                if (auto* target = runtime_index.find(pid); target && target->task_suspended)
                    trim_native(*target);
            }
            pending_native_trims.clear();
            commit_ready();
        }
        serial_phase.detail("release-execution");
        {
            std::optional<PerformanceLatencyScope> latency;
            if (performance_counters().cpu_source_diagnostics_enabled())
                latency.emplace(PerfLatencyKind::RuntimeHostCompletions);
            guest_execution_coordinator->poll_host_completions();
        }
        // Sample before draining the mailbox. Never rebase at dispatch:
        // publication after the drain must interrupt even an unstarted turn.
        polled_host_activity_generation = host_activity_generation.load(std::memory_order_acquire);
        const auto urgent_observed = urgent_host_generation.load(std::memory_order_acquire);
        auto polled_pages = poll_dirty->page_completions.load(std::memory_order_acquire);
        const auto peer_observed = peer_activity_generation.load(std::memory_order_acquire);
        const auto input_observed = physical_input ? physical_input->generation.generation() : 0U;
        auto loop_host_now = initial_runtime->kernel->sample_host_time();
        // Bound idle maintenance to one quiescent daemon per pass, and defer
        // it while interactive animations or urgent display leases are active
        // so runner unmap IPC never injects VSync delivery hitches.
        const bool native_trim_deferred =
            (display_urgent_lease_deadline && loop_host_now < *display_urgent_lease_deadline) ||
            (interaction_generation != 0U &&
                (loop_host_now - last_input_dispatch < std::chrono::milliseconds { 600 } ||
                    loop_host_now - last_frame_dispatch < std::chrono::milliseconds { 250 }));
        if (native_a32 && loop_host_now >= next_native_trim && !runtimes.empty() &&
            !native_trim_deferred) {
            next_native_trim = loop_host_now + std::chrono::milliseconds { 250 };
            const auto active = initial_runtime->kernel->active_client_process_id();
            const auto foreground = initial_runtime->kernel->foreground_activity().process;
            for (auto remaining = runtimes.size(); remaining; --remaining) {
                trim_cursor %= runtimes.size();
                auto& task = *runtimes[trim_cursor++];
                if (!task.last_native_run || task.task_suspended || task.pending_exec ||
                    loop_host_now - *task.last_native_run < std::chrono::seconds { 10 })
                    continue;
                const auto& daemon = task.kernel->process();
                const auto pid = daemon.pid;
                const auto& policy = *daemon.execution_policy;
                if (daemon.exited || pid == active || pid == foreground ||
                    policy.role() == DarwinProcessRole::FocalUi || policy.visible().value_or(false) ||
                    policy.type() == DarwinProcessType::App || policy.type() == DarwinProcessType::TalApp ||
                    scheduler.process_runnable_count(pid))
                    continue;
                bool waiting = true;
                for (std::size_t slot = 0; slot < task.allocated.size(); ++slot) {
                    if (!task.allocated[slot])
                        continue;
                    const auto* info = scheduler.find_info({ pid, static_cast<std::uint32_t>(slot) });
                    if (!info || info->state != XnuThreadState::Waiting) {
                        waiting = false;
                        break;
                    }
                }
                if (waiting) {
                    trim_native(task);
                    break;
                }
            }
        }
        const auto synchronize_turn = [&] {
            const auto loop_guest_now = realtime_pacer
                ? realtime_pacer->device_time_at(loop_host_now) : initial_runtime->kernel->current_absolute_time();
            synchronize_device_time_to_host(loop_guest_now);
            synchronize_scheduler_time(std::max(loop_guest_now, initial_runtime->kernel->last_absolute_time()));
        };
        synchronize_turn();
        bool host_phase_ran = false;
        serial_phase.detail("host-completions-and-clock");
        observe_transition_stability();
        serial_phase.detail("transition");
        std::optional<XnuThreadId> input_preferred_thread;
        if (display_presenter && !display_presenter->poll_events()) {
            hard_stop = true;
            break;
        }
        if (display_presenter) {
            for (const auto& input : display_presenter->take_text_events()) {
                host_phase_ran = true;
                note_interactive_host_activity();
                static_cast<void>(
                    initial_runtime->kernel->enqueue_text_input(input.utf8));
            }
            for (const auto& input : display_presenter->take_touch_events()) {
                host_phase_ran = true;
                note_interactive_host_activity();
                enqueue_sampled_touch(input);
            }
            for (const auto& input : display_presenter->take_button_events()) {
                host_phase_ran = true;
                note_interactive_host_activity();
                initial_runtime->kernel->enqueue_system_button(input);
            }
            for (const auto& input :
                display_presenter->take_ringer_switch_events()) {
                static_cast<void>(input);
                host_phase_ran = true;
                note_interactive_host_activity();
                initial_runtime->kernel->toggle_ringer_switch();
            }
        }
        if (touch_replay) {
            for (const auto& input : touch_replay->poll()) {
                host_phase_ran = true;
                note_interactive_host_activity();
                enqueue_sampled_touch(input);
            }
        }
        for (const auto& input : live_touch_scheduler.poll()) {
            host_phase_ran = true;
            note_interactive_host_activity();
            enqueue_sampled_touch(input);
        }
        if (pending_touch_input_completion && live_touch_scheduler.empty()) {
            host_phase_ran = true;
            mark_transition_input_complete(*pending_touch_input_completion);
            pending_touch_input_completion.reset();
        }
        for (const auto& input : live_button_scheduler.poll()) {
            host_phase_ran = true;
            note_interactive_host_activity();
            initial_runtime->kernel->enqueue_system_button(input);
            output.marker("[control] scheduled button event queued");
        }
        if (pending_button_input_completion && live_button_scheduler.empty()) {
            host_phase_ran = true;
            mark_transition_input_complete(*pending_button_input_completion);
            pending_button_input_completion.reset();
        }
        serial_phase.detail("frontend");
        if (catalog_maintenance && loop_host_now >= next_catalog_poll) {
            host_phase_ran = true;
            const auto catalog_now = loop_host_now;
            const bool quiet =
                (!physical_input || physical_input->generation.generation() == input_observed) &&
                catalog_now - std::max(last_display_submission,
                    last_interactive_host_activity) >= std::chrono::seconds { 1 };
            catalog_maintenance->poll(*initial_runtime->kernel,
                scheduler.runnable_count() == 0, quiet ? CatalogMaintenance::PollMode::Quiet
                                                       : CatalogMaintenance::PollMode::Interactive);
            next_catalog_poll = catalog_now + std::chrono::milliseconds { 16 };
        }
        serial_phase.detail("catalog");
        if (live_control && !quit_after_snapshots) {
            auto commands = std::move(pending_control_commands);
            pending_control_commands.clear();
            for (auto& command : live_control->poll())
                commands.push_back(std::move(command));
            for (const auto& command : commands) {
                host_phase_ran = true;
                switch (command.kind) {
                case LiveControlCommandKind::InstallApplication:
                    install_session_application(command.installation, rootfs,
                        darwin_version, guest_architecture, runtimes, output);
                    break;
                case LiveControlCommandKind::Text:
                    note_interactive_host_activity();
                    output.marker(initial_runtime->kernel->enqueue_text_input(
                                      command.message)
                                      ? "[control] text queued"
                                      : "[control] text rejected: invalid text "
                                        "or unavailable input route");
                    break;
                case LiveControlCommandKind::Touch:
                    note_interactive_host_activity();
                    enqueue_sampled_touch(command.touch);
                    output.marker("[control] touch queued");
                    mark_transition_input_complete("touch");
                    break;
                case LiveControlCommandKind::Gesture:
                    note_interactive_host_activity();
                    // Display power does not prove that the firmware is awake.
                    // Keep unlock's physical HOME and swipe sequence together.
                    if (command.wake_display) {
                        initial_runtime->kernel->enqueue_system_button(
                            SystemButtonInput {
                                SystemButton::Home, SystemButtonPhase::Down });
                        initial_runtime->kernel->enqueue_system_button(
                            SystemButtonInput {
                                SystemButton::Home, SystemButtonPhase::Up });
                        output.marker(
                            "[control] home requested before unlock gesture");
                    }
                    pending_touch_input_completion = "gesture";
                    live_touch_scheduler.schedule(command.gesture);
                    // Preserve control command order. In particular, "tap"
                    // followed by "lock" begins the touch before the button
                    // barrier even though the remainder of the gesture is paced
                    // over later host iterations.
                    for (const auto& input : live_touch_scheduler.poll()) {
                        enqueue_sampled_touch(input);
                    }
                    output.marker("[control] gesture=" + command.message +
                                " scheduled events=" +
                                std::to_string(command.gesture.size()));
                    if (live_touch_scheduler.empty()) {
                        mark_transition_input_complete(
                            *pending_touch_input_completion);
                        pending_touch_input_completion.reset();
                    }
                    break;
                case LiveControlCommandKind::Button:
                    note_interactive_host_activity();
                    initial_runtime->kernel->enqueue_system_button(
                        command.system_button);
                    output.marker("[control] button event queued");
                    mark_transition_input_complete("button");
                    break;
                case LiveControlCommandKind::ButtonHold:
                    note_interactive_host_activity();
                    initial_runtime->kernel->enqueue_system_button(
                        SystemButtonInput { command.system_button.button,
                            SystemButtonPhase::Down });
                    live_button_scheduler.schedule(
                        command.system_button, command.button_hold);
                    pending_button_input_completion = "button-hold";
                    output.marker("[control] button hold scheduled duration-ms=" +
                                std::to_string(command.button_hold.count()));
                    if (live_button_scheduler.empty()) {
                        mark_transition_input_complete(
                            *pending_button_input_completion);
                        pending_button_input_completion.reset();
                    }
                    break;
                case LiveControlCommandKind::ButtonClicks:
                    note_interactive_host_activity();
                    live_button_scheduler.schedule_clicks(
                        command.system_button.button, command.button_click_count);
                    pending_button_input_completion = "button-clicks";
                    output.marker("[control] button clicks scheduled count=" +
                        std::to_string(command.button_click_count));
                    break;
                case LiveControlCommandKind::UnlockHome: {
                    note_interactive_host_activity();
                    // The panel can still be powered during the lock
                    // transition. Complete the physical wake and delayed
                    // unlock sequence independently of that display state.
                    initial_runtime->kernel->enqueue_system_button(
                        { SystemButton::Home, SystemButtonPhase::Down });
                    initial_runtime->kernel->enqueue_system_button(
                        { SystemButton::Home, SystemButtonPhase::Up });
                    live_button_scheduler.schedule_press(SystemButton::Home,
                        command.button_delay, command.button_hold);
                    pending_button_input_completion = "unlock";
                    output.marker("[control] unlock=press-home wake=1");
                    break;
                }
                case LiveControlCommandKind::Home:
                    note_interactive_host_activity();
                    initial_runtime->kernel->enqueue_system_button(
                        SystemButtonInput {
                            SystemButton::Home, SystemButtonPhase::Down });
                    initial_runtime->kernel->enqueue_system_button(
                        SystemButtonInput {
                            SystemButton::Home, SystemButtonPhase::Up });
                    output.marker("[control] home requested");
                    mark_transition_input_complete("home");
                    break;
                case LiveControlCommandKind::Lock:
                    note_interactive_host_activity();
                    initial_runtime->kernel->enqueue_system_button(
                        SystemButtonInput {
                            SystemButton::Lock, SystemButtonPhase::Down });
                    initial_runtime->kernel->enqueue_system_button(
                        SystemButtonInput {
                            SystemButton::Lock, SystemButtonPhase::Up });
                    output.marker("[control] display lock requested");
                    mark_transition_input_complete("lock");
                    break;
                case LiveControlCommandKind::VolumeUp:
                case LiveControlCommandKind::VolumeDown: {
                    note_interactive_host_activity();
                    const auto button =
                        command.kind == LiveControlCommandKind::VolumeUp
                            ? SystemButton::VolumeUp
                            : SystemButton::VolumeDown;
                    initial_runtime->kernel->enqueue_system_button(
                        SystemButtonInput { button, SystemButtonPhase::Down });
                    initial_runtime->kernel->enqueue_system_button(
                        SystemButtonInput { button, SystemButtonPhase::Up });
                    output.marker(command.kind == LiveControlCommandKind::VolumeUp
                                    ? "[control] volume up requested"
                                    : "[control] volume down requested");
                    mark_transition_input_complete("volume");
                    break;
                }
                case LiveControlCommandKind::RingerRing:
                case LiveControlCommandKind::RingerSilent: {
                    note_interactive_host_activity();
                    const auto active =
                        command.kind == LiveControlCommandKind::RingerRing;
                    initial_runtime->kernel->set_ringer_switch_active(active);
                    output.marker(active ? "[control] ringer set to ring"
                                       : "[control] ringer set to silent");
                    break;
                }
                case LiveControlCommandKind::Snapshot: {
                    snapshots.submit(command.path,
                        initial_runtime->kernel->capture_display_frame());
                    break;
                }
                case LiveControlCommandKind::SnapshotSequence: {
                    if (command.snapshot_count >
                        SessionSnapshots::maximum_scheduled -
                            scheduled_snapshots.size()) {
                        output.marker("[control] error: snapshot schedule is full");
                        break;
                    }
                    const auto start = std::chrono::steady_clock::now();
                    for (std::size_t index = 0; index < command.snapshot_count;
                        ++index) {
                        std::ostringstream suffix;
                        suffix << '-' << std::setfill('0') << std::setw(4)
                               << index << ".ppm";
                        scheduled_snapshots.emplace_back(
                            start + command.snapshot_interval * index,
                            command.path.string() + suffix.str());
                    }
                    std::stable_sort(scheduled_snapshots.begin(),
                        scheduled_snapshots.end(),
                        [](const auto& left, const auto& right) {
                            return left.first < right.first;
                        });
                    output.marker(
                        "[control] snapshot-sequence prefix=" +
                        command.path.string() + " interval-ms=" +
                        std::to_string(command.snapshot_interval.count()) +
                        " count=" + std::to_string(command.snapshot_count));
                    break;
                }
                case LiveControlCommandKind::PerfBegin:
                    if (!performance_counters().enabled()) {
                        output.marker("[control] error: perf-begin requires "
                                    "--perf-summary");
                    } else if (display_performance_window) {
                        output.marker("[control] error: perf window already "
                                    "active label=" +
                                    *display_performance_window);
                    } else {
                        if (display_presenter)
                            display_presenter->flush_presentation();
                        if (!native_code_map_output.empty())
                            capture_native_code_map_begin();
                        if (!performance_counters().begin_display_window()) {
                            output.marker(
                                "[control] error: perf window could not begin");
                        } else {
                            if (performance_counters()
                                    .cpu_source_diagnostics_configured()) {
                                scheduler.set_dispatch_diagnostics(true);
                            }
                            display_performance_window = command.message;
                            if (native_a32)
                                native_process_runtime.begin_display_window();
                            frame_work.consume();
                            execution::native_traps.consume();
                            frame_work_active.store(native_a32, std::memory_order_relaxed);
                            execution::native_traps.active.store(native_a32, std::memory_order_relaxed);
                            // A formal no-content performance window must not
                            // fall back to the headless presenter's per-frame
                            // PNG writes. The first frame was already captured
                            // before the animation window, and explicit
                            // snapshots use their own presenter below.
                            if (frame_file_presenter &&
                                command.message == "animation")
                                frame_file_presenter->set_enabled(false);
                            if (realtime_pacer) {
                                display_clock_window = DisplayClockWindow {
                                    std::chrono::steady_clock::now(),
                                    initial_runtime->kernel
                                        ->current_absolute_time(),
                                    realtime_pacer
                                        ->allowed_device_monotonic_time()
                                };
                            }
                            output.marker("[control] perf-begin label=" +
                                          command.message);
                        }
                    }
                    break;
                case LiveControlCommandKind::PerfEnd:
                    if (!display_performance_window) {
                        output.marker("[control] error: no active perf window");
                    } else {
                        const auto clock_ended_at =
                            std::chrono::steady_clock::now();
                        const auto guest_ended_at =
                            initial_runtime->kernel->current_absolute_time();
                        const auto pacer_ended_at =
                            realtime_pacer
                                ? realtime_pacer
                                      ->allowed_device_monotonic_time()
                                : 0U;
                        if (performance_counters()
                                .cpu_source_diagnostics_configured()) {
                            scheduler.set_dispatch_diagnostics(false);
                        }
                        if (display_presenter)
                            display_presenter->flush_presentation();
                        const auto snapshot =
                            performance_counters().end_display_window();
                        if (snapshot) {
                            auto summary = format_display_performance_summary(
                                *snapshot, *display_performance_window);
                            if (native_a32)
                                summary += native_process_runtime.display_window_summary() + frame_work.consume() +
                                    execution::native_traps.consume();
                            output.line(summary);
                            if (native_a32)
                                native_process_runtime.report_window();
                        } else {
                            output.marker(
                                "[control] error: perf window could not end");
                        }
                        write_native_code_map(*display_performance_window,
                            clock_ended_at);
                        if (display_clock_window) {
                            const auto host_elapsed =
                                static_cast<std::uint64_t>(
                                    std::chrono::duration_cast<
                                        std::chrono::nanoseconds>(
                                        clock_ended_at -
                                        display_clock_window->started_at)
                                        .count());
                            const auto guest_elapsed =
                                guest_ended_at >=
                                        display_clock_window->guest_started_at
                                    ? guest_ended_at -
                                          display_clock_window->guest_started_at
                                    : 0U;
                            const auto pacer_elapsed =
                                pacer_ended_at >=
                                        display_clock_window->pacer_started_at
                                    ? pacer_ended_at -
                                          display_clock_window->pacer_started_at
                                    : 0U;
                            output.marker(
                                "[perf-clock] label=" +
                                *display_performance_window +
                                " host-ns=" + std::to_string(host_elapsed) +
                                " guest-ns=" + std::to_string(guest_elapsed) +
                                " pacer-ns=" + std::to_string(pacer_elapsed) +
                                " host-sync=" +
                                std::to_string(
                                    display_clock_window->host_sync_count) +
                                " host-sync-deficit-total-ns=" +
                                std::to_string(display_clock_window
                                        ->host_sync_deficit_total_nanoseconds) +
                                " host-sync-deficit-max-ns=" +
                                std::to_string(display_clock_window
                                        ->host_sync_deficit_max_nanoseconds));
                        }
                        if (frame_file_presenter)
                            frame_file_presenter->set_enabled(true);
                        report_tiered_statistics();
                        display_clock_window.reset();
                        frame_work_active.store(false, std::memory_order_relaxed);
                        execution::native_traps.active.store(false, std::memory_order_relaxed);
                        display_performance_window.reset();
                    }
                    break;
                case LiveControlCommandKind::Status:
                    diagnostics.status();
                    break;
                case LiveControlCommandKind::Camera:
                    runtime_detail::camera_control(*camera, command.message, output);
                    break;
                case LiveControlCommandKind::Sensor:
                    runtime_detail::sensor_control(*sensors, command.message, output);
                    break;
                case LiveControlCommandKind::Processes:
                    diagnostics.processes(command.message);
                    break;
                case LiveControlCommandKind::Threads:
                    diagnostics.threads(command.message, quiesce_vm);
                    commit_ready();
                    break;
                case LiveControlCommandKind::Help:
                    output.marker(
                        "[control] commands: text TEXT; key "
                        "backspace|return|tab; touch down|move|up|cancel x y; "
                        "tap x y [hold-ms]; unlock; "
                        "drag x1 y1 x2 y2 [duration-ms] [steps]; "
                        "button home|lock|volume-up|volume-down down|up; "
                        "hold BUTTON DURATION-MS; click BUTTON COUNT; home; lock [hold-ms]; "
                        "volume-up; volume-down; snapshot PATH; "
                        "ringer ring|silent; "
                        "snapshot-sequence PATH-PREFIX INTERVAL-MS COUNT; "
                        "perf-begin LABEL; perf-end; "
                        "camera status; "
                        "sensor [status|ambient LUX|acceleration X Y Z|gyro X Y Z|magnetic X Y Z]; "
                        "status; ps [PID|NAME]; threads PID|NAME; quit");
                    break;
                case LiveControlCommandKind::Quit:
                    output.marker("[control] quit requested");
                    scheduled_snapshots.clear();
                    quit_after_snapshots = true;
                    break;
                case LiveControlCommandKind::Error:
                    output.marker("[control] error: " + command.message);
                    break;
                }
                if (quit_after_snapshots)
                    break;
            }
            if (hard_stop)
                break;
        }
        serial_phase.detail("control");
        while (!scheduled_snapshots.empty() &&
               std::chrono::steady_clock::now() >=
                   scheduled_snapshots.front().first) {
            host_phase_ran = true;
            snapshots.submit(scheduled_snapshots.front().second,
                initial_runtime->kernel->capture_display_frame(), true);
            scheduled_snapshots.erase(scheduled_snapshots.begin());
        }
        serial_phase.detail("snapshot-submit");
        if (host_phase_ran) {
            loop_host_now = initial_runtime->kernel->sample_host_time();
            synchronize_turn();
        }
        // Synchronization can queue VSync without a guest slice. Select its
        // owner after servicing the clock so the receive below follows the
        // oldest pending registration, even without a mapped scanout.
        auto next_display_owner =
            initial_runtime->kernel->next_display_vsync_process();
        if (!next_display_owner && display_scanout_owner != nullptr)
            next_display_owner = display_scanout_owner->kernel->process().pid;
        if (next_display_owner != display_urgent_process) {
            display_urgent_process = next_display_owner;
            display_urgent_thread.reset();
            display_urgent_receiver_thread.reset();
            display_urgent_lease_deadline.reset();
        }
        // Only the urgent owner is sampled before delivery. Keep its snapshot
        // stable while dispatch adds other clients, including multi-frame hints.
        std::optional<DisplaySnapshot> urgent_snapshot;
        const auto urgent_display = [&](Runtime& runtime) -> const DisplaySnapshot& {
            if (!urgent_snapshot)
                urgent_snapshot.emplace(runtime.kernel->display_vsync_scheduling_snapshot());
            return *urgent_snapshot;
        };
        bool display_receive_pending = false;
        const auto resolve_display_urgent_threads = [&]() {
            display_receive_pending = false;
            if (!display_urgent_process) {
                display_urgent_receiver_thread.reset();
                return;
            }
            auto* runtime = runtime_index.find(*display_urgent_process);
            if (runtime && !runtime->kernel->process().exited) {
                // Keep the Mach receiver and firmware NotifyFunc continuation
                // as distinct dependencies. After receive copyout, the former
                // remains the dependency processor until NotifyFunc advances
                // its watermark; storing it as the callback would discard the
                // last processor observed at the real callback boundary.
                const auto& display = urgent_display(*runtime);
                if (display_urgent_thread && display.callback != display_urgent_thread->thread &&
                    display.dependency != display_urgent_thread->thread &&
                    std::ranges::none_of(display.inflight, [&](const auto& frame) {
                        return frame.processor == display_urgent_thread->thread;
                    }))
                    display_urgent_thread.reset();
                if (const auto processor = display.dependency; processor) {
                    display_receive_pending = true;
                    const XnuThreadId receiver_thread { *display_urgent_process,
                        static_cast<std::uint32_t>(*processor) };
                    if (!display_urgent_receiver_thread ||
                        *display_urgent_receiver_thread != receiver_thread) {
                        display_urgent_receiver_thread = receiver_thread;
                        // Keep the receive itself preferred until the queued
                        // message has been materialized. The callback lease
                        // starts after delivery.
                        display_urgent_lease_deadline =
                            dispatch_clock() +
                            std::chrono::milliseconds { 50 };
                    }
                }
                if (display.callback_pending) {
                    if (const auto processor = display.callback) {
                        const XnuThreadId callback_thread {
                            *display_urgent_process,
                            static_cast<std::uint32_t>(*processor)
                        };
                        if (!display_urgent_thread ||
                            *display_urgent_thread != callback_thread) {
                            display_urgent_thread = callback_thread;
                            display_urgent_lease_deadline =
                                dispatch_clock() +
                                std::chrono::milliseconds { 50 };
                        }
                    }
                }
            }
            if (!display_receive_pending)
                display_urgent_receiver_thread.reset();
        };
        resolve_display_urgent_threads();
        // Materialize a queued VSync receive before realtime pacing. If guest
        // execution is slightly ahead of the fixed host mapping, sleeping first
        // hides the already-due display callback and turns a small pacing lead
        // into a full submission interval. Delivery does not advance guest
        // time; the urgent display thread below is the only exception that may
        // execute while the guest is ahead.
        snapshots.poll();
        serial_phase.detail("display-resolution-and-snapshot-poll");
        if (quit_after_snapshots && snapshots.empty()) {
            hard_stop = true;
            break;
        }
        commit_ready();
        // The caller owns this VM through both the scan and gate publication.
        // Delivery can append runtimes, so pass the stable heap pointer.
        const auto poll_runtime = [&](Runtime* runtime, std::size_t runtime_slot,
                                      bool file_changed, bool inline_delivery) {
            auto& kernel = *runtime->kernel;
            const auto pid = kernel.process().pid;
            const bool was_exited = inline_delivery && kernel.process().exited;
            const bool deferred_poll = std::exchange(runtime->event_delivery_pending, false);
            using PollMode = CompatibilityKernel::PollMode;
            const auto scan = kernel.pending_event_poll_candidates(pending_event_candidates,
                indexed_polling ? PollMode::Indexed :
                runtime_slot == 0 ? PollMode::Shared : PollMode::Local, file_changed || deferred_poll);
            // Resolve the receiver before the first copyout. Empty scans need
            // neither the kernel/Mach lock pair nor a receive-queue walk.
            const auto display_vsync_receiver = !pending_event_candidates.empty() && display_urgent_process == pid
                ? kernel.display_vsync_receiver_processor() : std::nullopt;
            for (const auto processor : pending_event_candidates) {
                if (processor >= runtime->cpus->size() ||
                    !runtime->allocated[processor]) {
                    continue;
                }
                const XnuThreadId thread { pid, static_cast<std::uint32_t>(processor) };
                auto& waiting_cpu = runtime->cpus->cpu(processor);
                const auto delivered_display_vsync =
                    display_vsync_receiver &&
                    *display_vsync_receiver == processor;
                auto& continuation = runtime->frame_continuation;
                const bool waiting = !native_a32 && continuation.waiting(processor);
                const auto ticket = waiting
                    ? kernel.host_wait_ticket(processor) : HostCompletionTicket { };
                const auto delivery = kernel.deliver_pending_event_outcome(waiting_cpu);
                if (waiting)
                    continuation.delivered(processor, ticket, delivery,
                        kernel.host_wait_ticket(processor));
                if (delivery == EventDelivery::CompletedRunnable) {
                    // Exception replies and failed signal-frame copyout can
                    // terminate a task during continuation completion. Retire
                    // it before selecting a dead queue head with live peers.
                    if (kernel.process().exited) {
                        scheduler.remove_process(thread.process);
                        guest_execution_policy.forget_process(thread.process);
                        guest_parallelism_policy.forget_process(thread.process);
                        break;
                    }
                    if (inline_delivery && (delivered_display_vsync || continuation.resumed(processor)))
                        async_jit_round.request_drain();
                    if (delivered_display_vsync) {
                        auto callback_processor =
                            kernel.display_vsync_callback_processor();
                        if (!callback_processor ||
                            !scheduler.contains(
                                XnuThreadId { pid,
                                    static_cast<std::uint32_t>(
                                        *callback_processor) })) {
                            callback_processor = processor;
                        }
                        display_urgent_thread = XnuThreadId {
                            pid,
                            static_cast<std::uint32_t>(*callback_processor)
                        };
                        // The callback can be a continuation of a different
                        // thread than the one that consumed the Mach receive.
                        // If the callback thread is still waiting, schedule
                        // this exact receiver once instead of guessing with
                        // same-process thread age.
                        display_urgent_receiver_thread = thread;
                        display_urgent_lease_deadline =
                            dispatch_clock() +
                            std::chrono::milliseconds { 50 };
                    }
                    const auto delivered_input =
                        kernel.take_last_delivered_graphics_input(processor);
                    // Every delivered event wakes its blocked guest receiver.
                    // Input attribution is a separate diagnostic concern;
                    // keeping the wake inside that conditional left pure
                    // Mach/VSync receivers Waiting.
                    const auto made_runnable = scheduler.make_runnable(thread);
                    if (!native_a32 && made_runnable &&
                        scheduler.host_continuation_allowed(thread))
                        guest_execution_policy.host_completed(thread);
                    if (made_runnable && delivered_input &&
                        (native_a32 || delivered_input->physical_sequence)) {
                        // A just-delivered input event is a generic interactive
                        // wakeup, not a process-specific priority. Let its
                        // receiver run once before ordinary runnable
                        // continuations consume another slice. The preference
                        // is scoped to this host-loop iteration and does not
                        // alter Guest priority, quantum, wait/wake state, or
                        // clocks.
                        input_preferred_thread = thread;
                        if (inline_delivery) {
                            async_input_thread = thread;
                            async_jit_round.request_drain();
                        }
                        if (const auto sequence = delivered_input->physical_sequence)
                            performance_counters().record_diagnostic_input_runnable(
                                *sequence, thread.process, thread.thread);
                    }
                }
            }
            // Inline JIT delivery happens after selection. Its diagnostics
            // still refer to the original dispatch snapshot for this round.
            if (!inline_delivery && !pending_event_candidates.empty() && display_urgent_process == pid)
                urgent_snapshot.reset();
            if (indexed_polling) {
                const auto outcome = pending_event_candidates.empty()
                    ? scan : kernel.finish_event_poll_delivery();
                poll_index.record(runtime_slot, kernel.event_poll_gate(), outcome);
            }
            if (inline_delivery && (runtime->pending_exec || (!was_exited && kernel.process().exited)))
                async_jit_round.request_drain();
        };
        bool poll_complete = false;
        // Bound retries so a continuously busy producer cannot starve host input.
        for (unsigned retry = 0; retry < 8; ++retry) {
            if (retry) {
                loop_host_now = initial_runtime->kernel->sample_host_time();
                resolve_display_urgent_threads();
            }
            const auto polled_mach_generation =
                initial_runtime->kernel->mach_message_generation();
            // A completed syscall can publish a child runtime. Keep the current
            // poll batch fixed and retain heap pointers across vector growth.
            const auto polled_runtime_count = runtimes.size();
            // Sample once BEFORE service. Never acknowledge an epoch published
            // during the traversal, including the shared socket commit below.
            const auto poll_epoch = initial_runtime->kernel->poll_epoch();
            const bool io_changed = !previous_poll_epoch || previous_poll_epoch->io != poll_epoch.io;
            const bool vnode_changed = !previous_poll_epoch || previous_poll_epoch->vnode != poll_epoch.vnode;
            const bool process_changed = !previous_poll_epoch || previous_poll_epoch->process != poll_epoch.process;
            const bool fsevents_changed = !previous_poll_epoch || previous_poll_epoch->fsevents != poll_epoch.fsevents;
            const bool hid_changed = !previous_poll_epoch || previous_poll_epoch->hid != poll_epoch.hid;
            const bool file_changed = indexed_polling &&
                (!previous_poll_epoch || previous_poll_epoch->file != poll_epoch.file);
            // Registration may add a receiver to a previously uninterested task.
            // Only these rare topology changes require rebuilding every mask.
            const bool receivers_changed = !previous_poll_epoch ||
                previous_poll_epoch->receivers != poll_epoch.receivers;
            const bool graphics_changed = !previous_poll_epoch ||
                previous_poll_epoch->graphics != poll_epoch.graphics;
            const auto mach_since = std::exchange(previous_mach_poll, polled_mach_generation);
            previous_poll_epoch = poll_epoch;
            if (indexed_polling)
                initial_runtime->kernel->service_shared_events();
            const auto poll_now = initial_runtime->kernel->last_absolute_time();
            const auto poll_host_now_ns = !indexed_polling ? 0 :
                EventPollGate::host_ns(loop_host_now);
            // A generation is visible to kernel caches before its last dirty bit
            // is published. In that gap visit every task regardless of the bits.
            const bool full_poll = !indexed_polling || poll_reindex || receivers_changed ||
                polled_runtime_count > PollDirtySet::capacity ||
                !initial_runtime->kernel->mach_notification_complete_for(polled_mach_generation) ||
                initial_runtime->kernel->mach_topology_changed_since(mach_since);
            if (full_poll)
                poll_index.selections.full += polled_runtime_count;
            if (indexed_polling) {
                if (poll_reindex || indexed_runtime_count != polled_runtime_count) {
                    // reindex acquires any notification sent before the slot
                    // existed. Force its first visit even without a producer.
                    for (auto slot = poll_reindex ? 0U : indexed_runtime_count;
                         slot < polled_runtime_count; ++slot) {
                        runtimes[slot]->kernel->set_event_poll_slot(slot);
                        if (!full_poll)
                            poll_dirty->words[slot / 64].fetch_or(
                                std::uint64_t { 1 } << (slot % 64), std::memory_order_release);
                    }
                    indexed_runtime_count = polled_runtime_count;
                    poll_reindex = false;
                }
                poll_index.begin(*poll_dirty, full_poll, io_changed, hid_changed, file_changed,
                    vnode_changed, process_changed, fsevents_changed, graphics_changed,
                    mach_since != polled_mach_generation);
                if (!full_poll) {
                    poll_index.include_deadlines(poll_now, poll_host_now_ns);
                }
            }
            for (std::size_t runtime_slot = full_poll ? 0 : poll_index.next();
                runtime_slot < polled_runtime_count;
                runtime_slot = full_poll ? runtime_slot + 1 : poll_index.next()) {
                // A preceding delivery may have quiesced another VM.
                commit_ready();
                auto* runtime = runtimes[runtime_slot].get();
                if (lanes.has_active_lane(*runtime)) {
                    runtime->event_delivery_pending = true;
                    const auto& task = runtime->kernel->process();
                    if (display_urgent_process == task.pid || input_receiver_process == task.pid ||
                        task.execution_policy->role() == DarwinProcessRole::FocalUi || task.pid == 1 ||
                        (ipc_dependency_thread && ipc_dependency_thread->process == task.pid) ||
                        (!ipc_boosted_pids.empty() &&
                            std::ranges::find(ipc_boosted_pids, task.pid) != ipc_boosted_pids.end()))
                        lanes.interrupt_all_lanes(*runtime);
                    continue;
                }
                poll_runtime(runtime, runtime_slot, file_changed, false);
            }
            commit_ready();
            serial_phase.detail("event-poll-and-delivery");
            serial_phase.checkpoint(PerfLatencyKind::RuntimePacing);
            // Completing a blocked send can make receivers ready after their
            // candidate lists were sampled. Revisit that generation before
            // advancing idle time or running a syscall without its copyout.
            if (initial_runtime->kernel->mach_message_generation() != polled_mach_generation)
                continue;
            if (indexed_polling && initial_runtime->kernel->poll_epoch() != poll_epoch) {
                if (consecutive_poll_epoch_retries < 2U) {
                    ++consecutive_poll_epoch_retries;
                    continue;
                }
                if (scheduler.runnable_count() == 0)
                    continue;
                // Keep the sampled epoch so the next pass sees the pending change.
            }
            poll_complete = true;
            break;
        }
        if (!poll_complete) {
            // A busy producer must not keep a finished worker uncollected.
            if (lanes.outstanding()) {
                lanes.try_collect();
                commit_ready();
            }
            continue;
        }
        consecutive_poll_epoch_retries = 0;
        if (!native_a32 && realtime_pacer) {
            const auto display_urgent_runnable = [&]() {
                const auto is_runnable = [&](const auto& thread) {
                    return thread && scheduler.is_runnable(*thread);
                };
                // A waiting callback can have a runnable receive dependency. Do
                // not let realtime pacing sleep through that handoff; the
                // receiver must execute before the callback can become
                // runnable.
                return is_runnable(display_urgent_thread) ||
                       is_runnable(display_urgent_receiver_thread);
            }();
            const auto guest_ahead_delay =
                display_urgent_runnable
                    ? std::chrono::nanoseconds::zero()
                    : realtime_pacer->delay_until(
                          initial_runtime->kernel->current_absolute_time());
            if (guest_ahead_delay > std::chrono::nanoseconds::zero()) {
                const auto sleep_delay = realtime_pacer->limit_delay(
                    guest_ahead_delay, next_host_control_deadline());
                if (sleep_delay > std::chrono::nanoseconds::zero()) {
                    wait_for_host_activity(sleep_delay);
                }
                // A due host control should wake the polling loop, not make a
                // guest that is still ahead appear eligible to execute.
                continue;
            }
        }
        serial_phase.checkpoint(PerfLatencyKind::RuntimeLifecycle);
        // XNU keeps a compact zombie process record until its parent waits, but
        // the dead task's translated host code has no guest-visible lifetime.
        // Give the compositor a short, generic grace interval before background
        // reclamation: destroying a large JIT immediately after Home otherwise
        // competes with the exit animation for host CPU. Retire the entire
        // Runtime together so its CPU, AddressSpace and exclusive monitor keep
        // their normal ownership order without a second queue admission.
        constexpr auto execution_reclaim_grace =
            std::chrono::milliseconds { 1500 };
        const auto reclaim_now = loop_host_now;
        std::erase_if(precompiling_runtimes, [](Runtime* runtime) {
            std::erase_if(runtime->precompile_tasks,
                [](const auto& task) { return task.finished(); });
            return runtime->precompile_tasks.empty();
        });
        // Keep the completed token until the activation hold is released.
        // A deferred release must remain eligible on the next pass.
        std::erase_if(preparing_runtimes, [&](Runtime* runtime) {
            if (!runtime->execution_prepare_task)
                return true;
            if (!runtime->execution_prepare_task->finished())
                return false;
            if (runtime->kernel->process().exited)
                poll_dirty->exits_pending.store(true, std::memory_order_release);
            if (runtime->resume_after_execution_prepare &&
                !runtime->kernel->process().exited) {
                if (runtime->image_activation_pending) {
                    const auto foreground_destination =
                        initial_runtime->kernel->launching_application_process_id() ==
                        runtime->kernel->process().pid;
                    if (!runtime->activation_release_deadline) {
                        runtime->activation_release_deadline =
                            reclaim_now + activation_prepare_lead;
                    }
                    const auto activation_work_remaining =
                        runtime->cpus->next_precompile_phase(
                            JitPrecompileTarget::NativeCode,
                            JitPrecompileSource::DemandProfile) ||
                        runtime->cpus->next_precompile_phase(
                            JitPrecompileTarget::PortableIr,
                            JitPrecompileSource::DemandProfile);
                    const auto activation_ready =
                        runtime->precompile_tasks.empty() &&
                        (foreground_destination || !activation_work_remaining);
                    if (!activation_ready && !interaction_throttle_active &&
                        reclaim_now < *runtime->activation_release_deadline)
                        return false;
                    runtime->set_image_activation_pending(false);
                    jit_classes_dirty = true;
                    runtime->activation_release_deadline.reset();
                }
                static_cast<void>(scheduler.resume_thread(
                    XnuThreadId { runtime->kernel->process().pid, runtime->preparation_thread },
                    XnuThreadSuspension::Preparation));
            }
            runtime->execution_prepare_task.reset();
            runtime->resume_after_execution_prepare = false;
            return true;
        });
        const auto precompile_finished = [&](Runtime& runtime) {
            std::erase_if(runtime.precompile_tasks,
                [](const auto& task) { return task.finished(); });
            if (runtime.precompile_tasks.empty())
                return true;
            static_cast<void>(runtime.begin_image_transition(host_resources));
            return false;
        };
        if (!indexed_polling || consume_poll_flag(poll_dirty->exits_pending)) {
            jit_classes_dirty = true;
            for (auto& runtime : runtimes) {
                if (runtime->kernel->process().exited &&
                    (native_a32 || runtime->cpus->has_execution_resources())) {
                    if (runtime->execution_prepare_task &&
                        !runtime->execution_prepare_task->finished()) {
                        if (!runtime->execution_prepare_task->cancelled()) {
                            static_cast<void>(runtime->work_epoch.begin_transition());
                            runtime->execution_prepare_task->cancel();
                            host_resources.wake();
                        }
                        continue;
                    }
                    if (!runtime->retirement_after) {
                        if (runtime->kernel->process().termination_signal != 0)
                            diagnostics.threads(std::to_string(
                                runtime->kernel->process().pid));
                        runtime->retirement_after = native_a32
                            ? reclaim_now : reclaim_now + execution_reclaim_grace;
                        if (!next_retirement || *runtime->retirement_after < *next_retirement)
                            next_retirement = runtime->retirement_after;
                    }
                }
            }
        }
        // Every new wait publishes note_wait(). Rebuild in runtime order only
        // on registration, retaining busy parents until their maps are safe.
        if (!indexed_polling || consume_poll_flag(poll_dirty->waits_pending)) {
            waiting_parents.clear();
            for (const auto& parent : runtimes)
                if (lanes.has_active_lane(*parent) || !parent->kernel->pending_waits().empty())
                    waiting_parents.push_back(parent.get());
        }
        std::erase_if(waiting_parents, [&](Runtime* parent) {
            if (lanes.has_active_lane(*parent))
                return false;
            const auto& pending_waits = parent->kernel->pending_waits();
            for (auto wait = pending_waits.begin(); wait != pending_waits.end();) {
                // Completion erases only this invocation. Advance first.
                const auto processor = (wait++)->first;
                if (parent->kernel->complete_wait(parent->cpus->cpu(processor))) {
                    static_cast<void>(scheduler.make_runnable(
                        XnuThreadId { parent->kernel->process().pid,
                            static_cast<std::uint32_t>(processor) }));
                }
            }
            return pending_waits.empty() || parent->kernel->process().exited;
        });
        if (!indexed_polling || (next_retirement && reclaim_now >= *next_retirement)) {
            drain_all_and_commit();
            next_retirement.reset();
            for (auto runtime = runtimes.begin(); runtime != runtimes.end();) {
                if (runtime->get() != initial_runtime &&
                    (*runtime)->kernel->process().exited &&
                    (*runtime)->retirement_after &&
                    reclaim_now >= *(*runtime)->retirement_after &&
                    scheduler.process_runnable_count(
                        (*runtime)->kernel->process().pid) == 0 &&
                    (!(*runtime)->execution_prepare_task ||
                        (*runtime)->execution_prepare_task->finished())) {
                    if (runtime->get() == display_scanout_owner)
                        display_scanout_owner = nullptr;
                    if (!precompile_finished(**runtime)) {
                        next_retirement = reclaim_now;
                        ++runtime;
                        continue;
                    }
                    // drain_all_and_commit above joined every native lane.
                    account_runtime_jit_memory(**runtime);
                    guest_deadlines.erase((*runtime)->kernel->process().pid);
                    runtime_index.erase(**runtime);
                    std::erase(precompiling_runtimes, runtime->get());
                    std::erase(preparing_runtimes, runtime->get());
                    std::erase(waiting_parents, runtime->get());
                    runtime_reaper.retire(std::move(*runtime));
                    runtime = runtimes.erase(runtime);
                    sibling_list_changed = poll_reindex = true;
                    jit_classes_dirty = true;
                } else {
                    const auto deadline = (*runtime)->retirement_after;
                    if (deadline && (!next_retirement || *deadline < *next_retirement))
                        next_retirement = deadline;
                    ++runtime;
                }
            }
        }
        commit_ready();
        serial_phase.checkpoint(PerfLatencyKind::RuntimeDispatch);
        // Event delivery may have advanced NotifyFunc or SwapEnd. Validate
        // the parked identity on every decision, including after an epoch
        // retry. An unrelated submission cannot renew or retire this lease.
        const auto dispatch_host_now = initial_runtime->kernel->sample_host_time();
        // Bounded device time cannot advance between selection and execution.
        // Use the same guest sample for dispatch leases and both VSync limits.
        const auto dispatch_guest_now = lane_policy.host_mapped ? 0U
            : initial_runtime->kernel->current_absolute_time();
        const auto dispatch_now = lane_policy.host_mapped ? dispatch_host_now
            : std::chrono::steady_clock::time_point { std::chrono::nanoseconds { dispatch_guest_now } };
        std::optional<XnuThreadId> display_inflight_callback_thread;
        std::optional<XnuThreadId> frame_continuation_thread;
        const auto frame_now = dispatch_host_now;
        boost::container::small_vector<std::pair<std::uint32_t, DisplaySnapshot>, 4> display_snapshots;
        const auto display_snapshot = [&](Runtime& runtime) -> const DisplaySnapshot& {
            const auto pid = runtime.kernel->process().pid;
            if (display_urgent_process == pid)
                return urgent_display(runtime);
            for (const auto& item : display_snapshots)
                if (item.first == pid)
                    return item.second;
            return display_snapshots.emplace_back(pid, runtime.kernel->display_vsync_scheduling_snapshot()).second;
        };
        if (const auto yielded = frame_yield.issuer()) {
            if (auto* owner = runtime_index.find(yielded->process); owner && !owner->kernel->process().exited)
                frame_yield.observe(display_snapshot(*owner));
            else
                frame_yield = { };
        }
        const auto observe_frame = [&](Runtime& runtime, const auto& display) {
            auto& continuation = runtime.frame_continuation;
            const auto current = continuation.observe(display, frame_now);
            const auto pid = runtime.kernel->process().pid;
            if (current && display_urgent_process == pid)
                display_inflight_callback_thread = XnuThreadId { pid, static_cast<std::uint32_t>(*current) };
            if (!native_a32 && !frame_continuation_thread) {
                if (const auto resumed = continuation.preferred())
                    frame_continuation_thread = XnuThreadId { pid, static_cast<std::uint32_t>(*resumed) };
            }
        };
        // Resolve owners after retirement. Their addresses stay stable through
        // selection even if several hints refer to the same process.
        auto* urgent_runtime = display_urgent_process ? runtime_index.find(*display_urgent_process) : nullptr;
        const bool live_urgent = urgent_runtime && !urgent_runtime->kernel->process().exited;
        const auto& display_dispatch_snapshot = live_urgent
            ? urgent_display(*urgent_runtime) : empty_display_snapshot;
        if (live_urgent)
            observe_frame(*urgent_runtime, display_dispatch_snapshot);
        const auto display_callback_pending = display_dispatch_snapshot.callback_pending;
        const bool display_inflight_callback_active = display_inflight_callback_thread.has_value();
        const auto display_callback_work_active =
            display_receive_pending || display_callback_pending ||
            display_inflight_callback_active;
        if (!display_callback_work_active)
            display_yielded_thread.reset();
        const auto yielded_thread = frame_yield.issuer() ? frame_yield.issuer() : display_yielded_thread;
        if (performance_counters().cpu_source_diagnostics_enabled() &&
            display_callback_pending) {
            const auto now = dispatch_host_now;
            if (!display_callback_pending_since)
                display_callback_pending_since = now;
            if (!display_callback_pending_reported &&
                now - *display_callback_pending_since >=
                    std::chrono::milliseconds { 100 }) {
                const auto format_thread = [&](const auto& thread) {
                    if (!thread)
                        return std::string { "none" };
                    const auto* info = scheduler.find_info(*thread);
                    return std::to_string(thread->process) + ":" +
                           std::to_string(thread->thread) + ":" +
                           (info ? std::to_string(
                                       static_cast<unsigned>(info->state))
                                 : "missing");
                };
                output.line("[perf] display-callback-pending duration-ms=100 "
                            "callback=" +
                            format_thread(display_urgent_thread) +
                            " receiver=" +
                            format_thread(display_urgent_receiver_thread));
                display_callback_pending_reported = true;
            }
        } else {
            display_callback_pending_since.reset();
            display_callback_pending_reported = false;
        }
        if (display_urgent_lease_deadline && !display_receive_pending &&
            !display_callback_pending &&
            dispatch_now >= *display_urgent_lease_deadline) {
            display_urgent_thread.reset();
            display_urgent_receiver_thread.reset();
            display_urgent_lease_deadline.reset();
        }
        const auto debugger_thread =
            debug_request && debug_request->thread &&
                    debug_request->thread->thread != 0
                ? std::optional<XnuThreadId> { XnuThreadId {
                      debug_request->thread->process,
                      debug_request->thread->thread - 1U } }
                : std::nullopt;
        const auto foreground = initial_runtime->kernel->foreground_activity();
        if (native_a32 || lane_policy.host_mapped)
            initial_runtime->kernel->collect_foreground_ipc_boosts(dispatch_now, ipc_boosted_pids);
        if (!native_a32) {
            observe_transition(foreground);
            if (foreground.transitioning && !foreground_transition_throttle_started)
                foreground_transition_throttle_started = dispatch_now;
        }
        auto transition_process = foreground.launching ? foreground.process : std::nullopt;
        // A queued VSync can outlive its receiver's scheduling lease when
        // the run loop is busy waiting for another guest thread. Keep the
        // receiver identity until delivery, but stop preferring it through
        // either the frame dependency or the realtime dispatch path.
        const bool display_lease_expired = display_urgent_lease_deadline &&
            dispatch_now >= *display_urgent_lease_deadline;
        if (transition_process) {
            if (const auto* runtime = runtime_index.find(*transition_process)) {
                const auto role = runtime->kernel->process().execution_policy->role();
                if (role != DarwinProcessRole::Default)
                    transition_process.reset();
            }
        }
        const auto& hid_queue = initial_runtime->kernel->hid_event_queue();
        // A physical callback can outlive its queue entry. A queued report
        // can also depend on completion of an ordinary sensor callback.
        const bool hid_pending = hid_queue.has_pending_events();
        const auto callbacks = indexed_polling
            ? poll_dirty->interactive_callbacks.load(std::memory_order_acquire)
            : hid_queue.delivery_generation_snapshot();
        // Inline delivery happens after this turn's selection. Carry its
        // physical input preference through the drain to the next selection.
        if (async_input_thread) {
            if (!input_preferred_thread && scheduler.is_runnable(*async_input_thread))
                input_preferred_thread = async_input_thread;
            async_input_thread.reset();
        }
        std::optional<XnuThreadId> queued_input_thread;
        if (!input_preferred_thread && (hid_pending || callbacks)) {
            input_receivers.clear();
            const auto visit = [&](Runtime& runtime) {
                runtime.kernel->visit_interactive_input_processors(
                    [&input_receivers, process = runtime.kernel->process().pid](
                        std::size_t processor) {
                        input_receivers.push_back({ process,
                            static_cast<std::uint32_t>(processor) });
                    });
            };
            // Native queues have exactly one consumer and no observers. In
            // the serial dispatch phase we can resolve that task directly.
            // A pending report can promote a sensor callback, so a nonempty
            // result alone does not prove we found all physical callbacks.
            const auto consumer = hid_queue.consumer();
            const bool exclusive = consumer &&
                consumer->client_delivery == HidEventQueue::ClientDelivery::NativeQueues;
            auto* owner = exclusive ? runtime_index.find(consumer->process) : nullptr;
            bool complete = false;
            if (indexed_polling && owner && (!hid_pending || !callbacks)) {
                visit(*owner);
                complete = !callbacks || input_receivers.size() == callbacks;
            }
            if (!complete) {
                input_receivers.clear();
                for (const auto& runtime : runtimes)
                    visit(*runtime);
            }
            // A continuously active receiver must not hide later receivers.
            // Reuse their scheduler FIFO age within the existing input share.
            input_preferred_thread = scheduler.oldest_runnable_thread(
                std::span<const XnuThreadId> { input_receivers });
            if (!input_preferred_thread && hid_pending) {
                const auto consider = [&](std::uint32_t pid, std::size_t processor) {
                    const XnuThreadId thread { pid, static_cast<std::uint32_t>(processor) };
                    if (scheduler.is_runnable(thread))
                        queued_input_thread = thread;
                };
                if (owner) {
                    consider(consumer->process, consumer->processor);
                } else {
                    for (const auto& runtime : runtimes) {
                        const auto pid = runtime->kernel->process().pid;
                        if (const auto processor = hid_queue.pending_processor(pid))
                            consider(pid, *processor);
                        if (queued_input_thread)
                            break;
                    }
                }
            }
        }
        const auto active_process =
            initial_runtime->kernel->active_client_process_id();
        auto* active_runtime = active_process == display_urgent_process ? urgent_runtime
            : active_process ? runtime_index.find(*active_process) : nullptr;
        std::optional<XnuThreadId> frame_dependency_thread;
        const auto prefer_display_dependency = [&](Runtime& runtime,
                                                    bool follow_inflight) {
            const auto pid = runtime.kernel->process().pid;
            if (display_lease_expired && display_urgent_process == pid)
                return;
            const auto prefer_runnable = [&](std::optional<std::size_t> processor) {
                if (!processor)
                    return;
                const XnuThreadId thread { pid,
                    static_cast<std::uint32_t>(*processor) };
                if (scheduler.is_runnable(thread))
                    frame_dependency_thread = thread;
            };
            const auto& display = display_urgent_process == pid
                ? display_dispatch_snapshot
                : display_snapshot(runtime);
            if (!native_a32 && display_urgent_process != pid)
                observe_frame(runtime, display);
            if (native_a32)
                prefer_runnable(display.preceding_receiver);
            if (!frame_dependency_thread)
                prefer_runnable(display.dependency);
            if (!frame_dependency_thread && display.callback_pending)
                prefer_runnable(display.callback);
            if (!frame_dependency_thread && follow_inflight) {
                if (native_a32 && !display.inflight.empty())
                    prefer_runnable(display.inflight.front().processor);
                else if (display_inflight_callback_thread &&
                    display_inflight_callback_thread->process == pid && !frame_continuation_thread)
                    prefer_runnable(display_inflight_callback_thread->thread);
            }
        };
        const bool interacting = interaction_generation != 0U &&
            dispatch_now - last_input_dispatch < std::chrono::milliseconds { 300 };
        // Host cooperation and optional compilation can stay quiet longer
        // than the XNU dispatch preference.
        const bool recent_input = interaction_generation != 0U &&
            dispatch_now - last_input_dispatch < std::chrono::milliseconds { 600 };
        const bool recently_submitted_frame = !native_a32 &&
            ((observed_display_submissions != 0U &&
                 dispatch_now - last_frame_dispatch < std::chrono::milliseconds { 250 }) ||
                initial_runtime->kernel->display_submitted_frames() != observed_display_submissions);
        const bool bounded_transition_throttle = foreground.transitioning &&
            foreground_transition_throttle_started &&
            dispatch_now - *foreground_transition_throttle_started <
                std::chrono::milliseconds { 2500 };
        // Bound the animation tail to the originating interaction. Continuous
        // boot frames and passive refreshes cannot renew the compiler throttle.
        const JitActivity activity {
            .submitted_frame = recently_submitted_frame,
            .display_callback = display_inflight_callback_active ||
                (!display_lease_expired && (display_receive_pending || display_callback_pending)),
            .recent_input = recent_input,
            .transition = bounded_transition_throttle,
            .urgent_input = input_preferred_thread || queued_input_thread,
            .interactive_animation = interaction_generation && recently_submitted_frame &&
                dispatch_now - last_input_dispatch < std::chrono::milliseconds { 1500 },
        };
        // Native execution has no compiler throttle. Bound its UI preference
        // to real input and the ensuing animation, never passive boot frames.
        const bool native_interaction = native_a32 && interaction_generation &&
            (recent_input || (dispatch_now - last_input_dispatch < std::chrono::milliseconds { 1500 } &&
                dispatch_now - last_frame_dispatch < std::chrono::milliseconds { 250 }));
        const bool display_on = initial_runtime->kernel->display_powered_on();
        // Power-off also advances the sequence. Only a guest present clears the boot logo.
        if (!guest_frame_presented && observed_display_submissions != 0)
            guest_frame_presented = !display_state->showing_boot_logo();
        const bool isolate_background = display_presenter && display_on && guest_frame_presented;
        if (execution_scope && isolate_background != background_isolated) {
            execution_scope->set_background_isolated(isolate_background);
            background_isolated = isolate_background;
        }
#if defined(__ANDROID__) && defined(M_PURGE)
        const bool defer_idle_purge = native_trim_deferred || foreground.transitioning ||
            activity.urgent_input || activity.display_callback || display_urgent_lease_deadline;
        if (defer_idle_purge)
            cancel_idle_purge();
#endif
        const bool boost_ui = (native_a32 ? native_interaction : activity.prioritize_display()) &&
            scheduler.runnable_count() > 1U &&
            display_on;
        set_interaction_throttle(!native_a32 && activity.throttle());
        const bool interactive_window = !native_a32 && activity.bounded_interaction();
        // Observe runnable peers before choose_next removes this batch from
        // the run queues. Never restrict the only work that can make progress.
        const auto runnable = [&](std::optional<std::uint32_t> pid) {
            return pid && scheduler.process_runnable_count(*pid) != 0U;
        };
        const bool has_foreground_runnable = interactive_window &&
            (runnable(active_process) || runnable(foreground.process) ||
                runnable(input_receiver_process) ||
                (display_scanout_owner && runnable(display_scanout_owner->kernel->process().pid)) ||
                std::any_of(visible_processes.begin(), visible_processes.end(), runnable));
        // Direct CoreSurface scanout and IOMFB layer composition have
        // different owners. The latter publishes the submitting PID with the
        // display content. Never use that fallback to refresh a raw mapping.
        auto* panel_owner = display_scanout_owner;
        if (!panel_owner && native_a32 && boost_ui) {
            const auto pid = initial_runtime->kernel->display_content_owner_process_id();
            auto* owner = pid ? runtime_index.find(pid) : nullptr;
            if (owner && !owner->kernel->process().exited)
                panel_owner = owner;
        }
        // A remote client can receive its own VSync without producing panel
        // pixels. Give the real scanout owner's pending receiver or callback
        // the existing bounded frame dependency turns while it services the
        // panel. Retain the active client's hint when the panel has no work.
        if ((native_a32 || boost_ui) && panel_owner &&
            panel_owner->kernel->process().pid != active_process &&
            !panel_owner->kernel->process().exited &&
            display_on) {
            prefer_display_dependency(*panel_owner, true);
        }
        if (!frame_dependency_thread && active_runtime)
            prefer_display_dependency(*active_runtime, false);
        if (boost_ui) {
            active_ui = foreground_processes;
            const auto include = [&](std::optional<std::uint32_t> pid) {
                if (pid && std::find(active_ui.begin(), active_ui.end(), *pid) == active_ui.end())
                    active_ui.push_back(*pid);
            };
            if (panel_owner)
                include(panel_owner->kernel->process().pid);
            include(active_process);
            if (recent_input)
                include(input_receiver_process);
            if (interactive_window) {
                sample_input_owners();
                include(system_input_owner);
                include(digitizer_owner);
            }
        }
        ipc_dependency_thread.reset();
        providers.clear();
        if (const auto client = foreground.process) {
            auto* runtime = client == active_process ? active_runtime
                : client == display_urgent_process ? urgent_runtime : runtime_index.find(*client);
            if (runtime) {
                runtime->kernel->queued_mach_dependency_providers(providers);
                ipc_dependency_thread = scheduler.oldest_runnable_thread(
                    std::span<const std::uint32_t> { providers });
            }
        }
        if (!ipc_dependency_thread && frame_continuation_thread &&
            frame_continuation_thread->process != foreground.process) {
            if (auto* issuer = runtime_index.find(frame_continuation_thread->process)) {
                issuer->kernel->queued_mach_dependency_providers(providers);
                ipc_dependency_thread = scheduler.oldest_runnable_thread(
                    std::span<const std::uint32_t> { providers });
            }
        }
        if ((native_a32 || boost_ui) && !ipc_dependency_thread && panel_owner &&
            scheduler.process_runnable_count(
                panel_owner->kernel->process().pid) == 0U) {
            panel_owner->kernel->queued_mach_dependency_providers(providers);
            ipc_dependency_thread = scheduler.oldest_runnable_thread(
                std::span<const std::uint32_t> { providers });
        }
        const auto direct_dependency_thread = ipc_dependency_thread;
        if (!ipc_dependency_thread && !ipc_boosted_pids.empty() &&
            (((native_a32 || foreground.process) && !runnable(foreground.process)) ||
                (boost_ui && panel_owner &&
                    !runnable(panel_owner->kernel->process().pid)))) {
            ipc_dependency_thread = scheduler.oldest_runnable_thread(
                std::span<const std::uint32_t> { ipc_boosted_pids });
        }
        const auto host_continuation = native_a32 || !lane_policy.host_mapped
            ? std::nullopt : guest_execution_policy.host_continuation(scheduler, dispatch_now);
        auto dispatch_active_process = active_process;
        if (native_a32 && !dispatch_active_process && panel_owner &&
            !panel_owner->kernel->process().exited &&
            display_on) {
            dispatch_active_process = panel_owner->kernel->process().pid;
        }
        // Pair only architectural UI owners and direct, queued dependencies.
        // A generic importance donation or transient spawn boost is insufficient.
        const auto lane_role = [&](const Runtime& runtime) {
            const auto& task = runtime.kernel->process();
            const auto pid = task.pid;
            return JitLaneRole {
                .role = task.execution_policy->role(),
                .scanout = &runtime == panel_owner,
                .foreground = active_process == pid ||
                    (bounded_transition_throttle && foreground.process == pid),
                .input = owns_input(pid) ||
                    (input_preferred_thread && input_preferred_thread->process == pid) ||
                    (queued_input_thread && queued_input_thread->process == pid),
                .callback = display_callback_work_active && display_urgent_process == pid,
                .provider = std::find(providers.begin(), providers.end(), pid) != providers.end(),
            };
        };
        const bool protect_frame = interactive_window &&
            (display_callback_work_active || recently_submitted_frame || activity.urgent_input);
        std::optional<XnuThreadId> frame_preference;
        std::optional<std::chrono::steady_clock::time_point> client_deadline;
        if (boost_ui && native_a32 && panel_owner) {
            // Follow only a runnable receiver/callback on this edge. The
            // original enqueue time bounds the preference across reschedules,
            // coalescing and switches of foreground owner.
            const auto scanout = panel_owner->kernel->process().pid;
            // A non-urgent panel lives in the growable client cache. Only
            // that case needs a copy across subsequent client insertions.
            const auto panel_copy = display_urgent_process == scanout
                ? std::nullopt : std::optional { display_snapshot(*panel_owner) };
            const auto& panel = panel_copy ? *panel_copy : display_dispatch_snapshot;
            const auto prefer = [&](std::uint32_t pid, std::optional<std::size_t> processor) {
                if (!processor || frame_preference)
                    return;
                const XnuThreadId thread { pid, static_cast<std::uint32_t>(*processor) };
                if (thread != native_event_yielded_thread && scheduler.is_runnable(thread))
                    frame_preference = thread;
            };
            // Drain the physical HID handoff before granting another render
            // turn. Do not renew this budget on guest callbacks or IPC.
            const bool tracking = frame_now < touch_deadline;
            if (tracking) {
                for (auto thread : { input_preferred_thread, queued_input_thread })
                    if (thread)
                        prefer(thread->process, thread->thread);
                if (frame_preference)
                    client_deadline = touch_deadline;
            }
            const auto client = [&](std::uint32_t pid) {
                if (pid == scanout || frame_preference || !scheduler.process_runnable_count(pid))
                    return;
                auto* runtime = pid == active_process ? active_runtime
                    : pid == display_urgent_process ? urgent_runtime : runtime_index.find(pid);
                if (!runtime || runtime->kernel->process().exited)
                    return;
                const auto& tick = display_urgent_process == pid
                    ? display_dispatch_snapshot
                    : display_snapshot(*runtime);
                if (const auto end = NativeProcessRuntime::shared_pulse_deadline(
                        panel, tick.pending_pulse, frame_now)) {
                    prefer(pid, tick.preceding_receiver);
                    // After Mach copyout the receiver may already be doing
                    // unrelated work. Prefer the live callback for this edge
                    // when runnable, retaining the receiver as its fallback.
                    if (tick.callback_pending)
                        prefer(pid, tick.callback);
                    prefer(pid, tick.dependency);
                    if (frame_preference)
                        client_deadline = end;
                }
                for (const auto& frame : tick.inflight) {
                    if (frame_preference)
                        break;
                    if (const auto end = NativeProcessRuntime::shared_pulse_deadline(
                            panel, frame.pulse, frame_now)) {
                        prefer(pid, frame.processor);
                        if (frame_preference)
                            client_deadline = end;
                    }
                }
                // Tracking can submit without a VSync callback. Follow the
                // runnable UI task after HID copyout, preserving its own QoS.
                if (tracking && !frame_preference) {
                    if (auto thread = scheduler.highest_priority_runnable_thread(
                            pid, native_event_yielded_thread)) {
                        frame_preference = thread;
                        client_deadline = touch_deadline;
                    }
                }
            };
            if (active_process)
                client(*active_process);
            for (const auto pid : foreground_processes)
                if (pid != active_process)
                    client(pid);
            NativeProcessRuntime::prefer_panel(panel, scanout, frame_now, prefer);
        }
        if (frame_preference) {
            if (frame_preference->process == panel_owner->kernel->process().pid)
                ++frame_work.panel_turns;
            else
                ++frame_work.client_turns;
        }
        if (protect_frame) {
            const auto critical = [&](XnuThreadId thread) {
                const auto* runtime = runtime_index.find(thread.process);
                return runtime && thread != yielded_thread && lane_role(*runtime).critical();
            };
            frame_preference = scheduler.peek_matching_any_processor(critical);
        }
        const GuestDispatchObservation dispatch_observation {
            .now = dispatch_now,
            .debugger_thread = debugger_thread,
            .explicit_handoff_thread = scheduler_handoff_thread,
            .realtime_process = display_urgent_process,
            .realtime_callback_thread =
                display_lease_expired ? std::nullopt : display_urgent_thread,
            .realtime_receiver_thread =
                display_lease_expired ? std::nullopt : display_urgent_receiver_thread,
            .realtime_yielded_thread = native_a32
                ? native_event_yielded_thread : yielded_thread,
            .realtime_inflight_thread = display_inflight_callback_thread,
            .frame_dependency_thread = frame_dependency_thread,
            .frame_continuation_thread = frame_continuation_thread,
            .input_target_thread = input_preferred_thread,
            .queued_input_thread = queued_input_thread,
            .ipc_dependency_thread = ipc_dependency_thread,
            .frame_preference_thread = frame_preference,
            .deferred_thread = !native_a32 && deferred_same_vm_skips >= 2U
                ? deferred_same_vm_thread : std::nullopt,
            .input_receiver_process = input_receiver_process,
            .foreground_transition_process = transition_process,
            .active_process = dispatch_active_process,
            .foreground_processes = boost_ui ? active_ui : foreground_processes,
            .interaction_generation = interaction_generation,
            .realtime_notification_pending =
                display_receive_pending || display_callback_pending,
            .realtime_work_pending = display_callback_work_active,
            .realtime_inflight = display_inflight_callback_active,
            .realtime_lease_active = display_urgent_lease_deadline &&
                dispatch_now < *display_urgent_lease_deadline,
            .boost_ui = boost_ui,
        };
        const auto dispatch = native_a32 ? GuestDispatchDecision { }
            : guest_dispatch_policy.decide(scheduler, dispatch_observation,
                host_continuation);
        if (dispatch.explicit_handoff_stale)
            scheduler_handoff_thread.reset();
        if (dispatch.reason == GuestDispatchReason::Debugger ||
            dispatch.reason == GuestDispatchReason::ExplicitHandoff)
            static_cast<void>(guest_execution_policy.host_continuation(
                scheduler, dispatch_now, true));
        const auto preferred_thread = dispatch.preferred_thread;
        const auto urgent_receiver = [&](XnuThreadId thread) {
            return input_preferred_thread == thread || queued_input_thread == thread ||
                (!display_lease_expired && display_receive_pending &&
                    display_urgent_receiver_thread == thread) ||
                (dispatch.preferred_thread == thread &&
                    dispatch.reason == GuestDispatchReason::RealtimeReceiver);
        };
        const auto is_interactive_or_essential_process = [&](const Runtime& runtime) {
            const auto& task = runtime.kernel->process();
            const auto pid = task.pid;
            const auto& policy = *task.execution_policy;
            return &runtime == initial_runtime || &runtime == panel_owner ||
                input_receiver_process == pid || active_process == pid ||
                foreground.process == pid || policy.role() == DarwinProcessRole::FocalUi ||
                runtime.image_activation_pending || policy.visible().value_or(false) ||
                (runtime.spawn_boost_until && dispatch_now < *runtime.spawn_boost_until) ||
                std::find(ipc_boosted_pids.begin(), ipc_boosted_pids.end(), pid) !=
                    ipc_boosted_pids.end() ||
                (preferred_thread && preferred_thread->process == pid) ||
                std::find(providers.begin(), providers.end(), pid) != providers.end() ||
                policy.importance()->boosted() || owns_input(pid) ||
                runtime.jit_cache_class == JitCodeCacheClass::BootCritical;
        };
        const bool debugger_only =
            dispatch.reason == GuestDispatchReason::Debugger;
        const bool explicit_handoff = dispatch.reason == GuestDispatchReason::ExplicitHandoff;
        const auto* preferred_info =
            preferred_thread ? scheduler.find_info(*preferred_thread) : nullptr;
        const bool preferred_runnable = preferred_info && preferred_info->state == XnuThreadState::Runnable;
        const auto preferred_processor = preferred_info &&
                preferred_info->bound_processor
            ? *preferred_info->bound_processor
            : 0U;
        // Keep the scanout owner identity across scheduler iterations.  The
        // realtime pacer can take the `guest ahead` path below without
        // executing a guest slice; clearing this identity here would then make
        // the next host-synchronized VSync wake an ordinary runnable thread
        // instead of allowing resolve_display_urgent_threads() to select its
        // receiver. Ownership is refreshed after guest execution and stale
        // identities are harmless because resolution still requires a live
        // matching runtime and a pending VSync receive.
        const auto display_vsync_deadline =
            initial_runtime->kernel->next_display_vsync_deadline();
        const auto host_control_deadline = next_host_control_deadline();
        const auto selection_time = !native_a32 && !async_jit && lane_policy.host_mapped
            ? std::chrono::steady_clock::now() : dispatch_host_now;
        const auto panel_host_deadline = realtime_pacer && display_vsync_deadline
            ? std::optional { realtime_pacer->host_deadline_for(*display_vsync_deadline) } : std::nullopt;
        auto lane_deadline = host_control_deadline.value_or(JitLanePolicy::Clock::time_point::max());
        if (panel_host_deadline)
            lane_deadline = std::min(lane_deadline, *panel_host_deadline);
        const bool host_awaiting = scheduler.host_await_count() != 0;
        guest_execution_coordinator->arm_host_completions(host_awaiting);
        if (native_a32) {
            const auto peer_rank = [&](const Runtime& peer) -> unsigned {
                if (&peer == panel_owner)
                    return 3;
                const auto& task = peer.kernel->process();
                const auto pid = task.pid;
                if (display_urgent_process == pid || input_receiver_process == pid ||
                    active_process == pid || foreground.process == pid)
                    return 3;
                const auto& policy = *task.execution_policy;
                if (policy.role() == DarwinProcessRole::FocalUi)
                    return 3;
                if (&peer == initial_runtime || peer.jit_cache_class == JitCodeCacheClass::BootCritical ||
                    (ipc_dependency_thread && ipc_dependency_thread->process == pid) ||
                    policy.visible().value_or(false) || policy.importance()->boosted() ||
                    (!ipc_boosted_pids.empty() &&
                        std::ranges::find(ipc_boosted_pids, pid) != ipc_boosted_pids.end()))
                    return 2;
                return policy.type() == DarwinProcessType::App || policy.type() == DarwinProcessType::TalApp ||
                    policy.type() == DarwinProcessType::InteractiveDaemon ||
                    (peer.spawn_boost_until && dispatch_now < *peer.spawn_boost_until) ? 1U : 0U;
            };
            if (async_native) {
                native_process_runtime.admit_async(scheduler, scheduler_handoff_thread,
                    guest_dispatch_policy, dispatch_observation, runtime_index, scheduled_batch,
                    lanes.available(), [&](const Runtime& vm) { return lanes.eligible(vm); }, peer_rank,
                    [](const Runtime& vm) { return vm.worker_processors; }, reserved_runtimes);
            } else {
                const bool near_deadline = guest_processor_count > 1 &&
                    lane_deadline != JitLanePolicy::Clock::time_point::max() &&
                    lane_deadline <= std::chrono::steady_clock::now() + std::chrono::microseconds { 400 };
                native_process_runtime.admit(scheduler, *guest_execution_coordinator,
                    scheduler_handoff_thread, guest_dispatch_policy, dispatch_observation,
                    runtime_index, scheduled_batch, false, !explicit_handoff, near_deadline, peer_rank);
            }
            if (native_event_yielded_thread && !scheduled_batch.empty() &&
                (scheduled_batch.size() > 1 || scheduled_batch.front().thread != native_event_yielded_thread))
                native_event_yielded_thread.reset();
            // The diagnostic's default timestamp samples the host clock.
            auto& counters = performance_counters();
            if (counters.display_window_active() &&
                (counters.frame_content_diagnostics_enabled() || counters.cpu_source_diagnostics_enabled())) {
                for (const auto& next : scheduled_batch)
                    counters.record_diagnostic_input_execute(next.thread.process, next.thread.thread);
            }
        }
        const auto hard_serial = [&](XnuThreadId thread) {
            return debugger_only || (debug_request && debug_request->kind == GdbResumeKind::Step) ||
                explicit_handoff || urgent_receiver(thread) ||
                guest_execution_policy.needs_progress_step(thread) ||
                guest_parallelism_policy.should_serialize(thread);
        };
        auto lane_limit = native_a32 || async_jit ? execution_channel_count
            : lane_policy.width(execution_channel_count, interactive_window, selection_time, lane_deadline);
        if (!native_a32 && !async_jit && !lane_policy.host_mapped && display_vsync_deadline) {
            const auto reserve = interactive_window ? JitLanePolicy::interactive_reserve
                : std::chrono::microseconds { 1000 };
            if (*display_vsync_deadline - std::min(dispatch_guest_now, *display_vsync_deadline) <
                static_cast<std::uint64_t>(std::chrono::nanoseconds { reserve }.count()))
                lane_limit = 1;
        }
        const auto primary_serial = [&](const XnuScheduledSlice& slice) {
            const auto thread = slice.thread;
            if (lane_limit == 1 || hard_serial(thread))
                return true;
            if (!interactive_window)
                return false;
            const auto* runtime = reserved_runtimes[slice.processor];
            return !runtime || !lane_role(*runtime).critical();
        };
        const auto has_ui_peer = [&](const AddressSpace* memory) {
            if (!scheduler.runnable_count())
                return false;
            const auto peer = [&](XnuThreadId thread) {
                const auto* runtime = runtime_index.find(thread.process);
                return runtime && runtime->memory.get() != memory &&
                    (interactive_window ? lane_role(*runtime).relevant_peer()
                                        : is_interactive_or_essential_process(*runtime));
            };
            return scheduler.any_runnable_matching(peer);
        };
        const auto reserve_guest_slice = [&](std::size_t processor,
                                             std::optional<XnuThreadId> hint,
                                             std::optional<XnuThreadId> ordinary_head) {
            const bool cpu_diagnostics = performance_counters().cpu_source_diagnostics_enabled();
            const auto* ordinary_info = cpu_diagnostics && ordinary_head
                ? scheduler.find_info(*ordinary_head) : nullptr;
            const auto ordinary_priority = ordinary_info ? ordinary_info->scheduled_priority : -1;
            auto scheduled = scheduler.reserve_slice(processor, hint);
            if (!scheduled && hint && !async_jit && !debugger_only && scheduled_batch.empty())
                scheduled = scheduler.reserve_slice(processor);
            if (scheduled && cpu_diagnostics) {
                const auto* info = scheduler.find_info(scheduled->thread);
                dispatch_contexts[processor] = {
                    .dispatched_at = std::chrono::steady_clock::now(),
                    .selected_priority = info ? info->scheduled_priority : -1,
                    .processor = static_cast<std::uint32_t>(processor),
                    .ordinary_process = ordinary_head ? ordinary_head->process : 0U,
                    .ordinary_thread = ordinary_head ? ordinary_head->thread : 0U,
                    .ordinary_priority = ordinary_priority,
                    .reason = static_cast<std::uint32_t>(dispatch.reason),
                    .preferred = preferred_thread == scheduled->thread,
                };
            }
            return scheduled;
        };
        // Visit every free processor, including queues whose head is a
        // sibling of a running thread. Each selected VM owns slot zero in
        // its own cluster, independently of the host channel carrying it.
        const auto reserve_async_lanes = [&](bool refill) {
            scheduled_batch.clear();
            const auto yielded = frame_yield.issuer() ? frame_yield.issuer() : display_yielded_thread;
            bool global_peer_exhausted = false;
            for (std::size_t lane = 0; lane < scheduler.processor_count() &&
                    scheduler.runnable_count(); ++lane) {
                const auto processor = lane == 0U ? preferred_processor
                    : lane <= preferred_processor ? lane - 1U : lane;
                if (async_jit_round.lanes[processor].runtime)
                    continue;
                const bool primary = !refill && scheduled_batch.empty();
                const auto eligible = [&](XnuThreadId thread) {
                    if (yielded == thread && (!primary || scheduler.runnable_count() > 1U))
                        return false;
                    const auto* runtime = runtime_index.find(thread.process);
                    if (!runtime || async_jit_round.has_active_lane(runtime) || runtime->kernel->process().exited)
                        return false;
                    // An exec boundary or recovery instruction can only run
                    // as the sole immediate control-owner turn.
                    if (primary)
                        return true;
                    if (runtime->pending_exec || guest_execution_policy.needs_progress_step(thread))
                        return false;
                    if (std::ranges::find(async_jit_round.awaiting_delivery, thread) !=
                        async_jit_round.awaiting_delivery.end())
                        return false;
                    // Each VM uniquely owns its memory and cluster. A stale
                    // position from a prior batch cannot match unless this
                    // pass has already reserved the very same VM there.
                    const auto pos = runtime->jit_reservation_index;
                    return pos >= scheduled_batch.size() ||
                        reserved_runtimes[scheduled_batch[pos].processor] != runtime;
                };
                const bool use_preferred = primary && processor == preferred_processor &&
                    preferred_runnable && eligible(*preferred_thread);
                const auto hint = use_preferred
                    ? preferred_thread
                    : scheduler.peek_matching_for_processor(
                        processor, eligible, SIZE_MAX, !global_peer_exhausted);
                if (!hint) {
                    if (!use_preferred)
                        global_peer_exhausted = true;
                    continue;
                }
                const auto ordinary = performance_counters().cpu_source_diagnostics_enabled()
                    ? scheduler.peek_next_for_processor(processor) : std::nullopt;
                if (auto selected = reserve_guest_slice(processor, hint, ordinary)) {
                    auto* chosen_runtime = runtime_index.find(hint->process);
                    chosen_runtime->jit_reservation_index = scheduled_batch.size();
                    scheduled_batch.push_back(*selected);
                    reserved_runtimes[processor] = chosen_runtime;
                    if (primary && (chosen_runtime->pending_exec ||
                            guest_execution_policy.needs_progress_step(*hint)))
                        break;
                }
            }
        };
        if (async_jit)
            reserve_async_lanes(false);
        const bool async_batch = async_jit && scheduled_batch.size() > 1U;
        auto reservable_ticks = remaining_ticks;
        std::optional<XnuThreadId> skipped_same_vm;
        std::array<const AddressSpace*, maximum_virtual_processors> selected_memories;
        bool global_peer_exhausted = false;
        for (std::size_t lane = 0;
            !native_a32 && !async_jit && lane < guest_processor_count; ++lane) {
            if (bounded_execution && reservable_ticks == 0)
                break;
            // Admit a bound preference first so a serial cut cannot skip
            // its processor. Visit the remaining processors in queue order.
            const auto processor = lane == 0U ? preferred_processor
                : lane <= preferred_processor ? lane - 1U : lane;
            auto hint = processor == preferred_processor ? preferred_thread : std::nullopt;
            const bool cpu_diagnostics =
                performance_counters().cpu_source_diagnostics_enabled();
            const auto ordinary_head = cpu_diagnostics || !scheduled_batch.empty()
                ? scheduler.peek_next_for_processor(processor) : std::nullopt;
            if (!scheduled_batch.empty()) {
                if (!ordinary_head)
                    continue;
                const auto eligible = [&](XnuThreadId thread) {
                    if (thread == yielded_thread)
                        return false;
                    const auto* runtime = runtime_index.find(thread.process);
                    if (!runtime)
                        return false;
                    const auto* memory = runtime->memory.get();
                    for (std::size_t i = 0; i < scheduled_batch.size(); ++i) {
                        const auto* used = selected_memories[i];
                        if (!used || used == memory) {
                            if (thread == ordinary_head && !skipped_same_vm)
                                skipped_same_vm = thread;
                            return false;
                        }
                    }
                    const bool cold = lane_policy.host_mapped &&
                        selection_time < runtime->peer_translation_cooldown;
                    if (interactive_window && cold)
                        return false;
                    const auto role = interactive_window ? lane_role(*runtime) : JitLaneRole { };
                    if (interactive_window && !role.relevant_peer())
                        return false;
                    return JitLanePolicy::admit_peer(interactive_window, true,
                        hard_serial(thread), role, cold);
                };
                // Look past an ineligible head without dequeuing it. A bound
                // thread on a later processor may still own an independent VM.
                if (eligible(*ordinary_head)) {
                    hint = ordinary_head;
                } else {
                    hint = scheduler.peek_matching_for_processor(
                        processor, eligible, SIZE_MAX, !global_peer_exhausted);
                    if (!hint) {
                        // Only the local queue changes until the next admission.
                        global_peer_exhausted = true;
                        continue;
                    }
                }
            }
            const auto scheduled = reserve_guest_slice(processor, hint, ordinary_head);
            if (scheduled) {
                scheduled_batch.push_back(*scheduled);
                auto* admitted_runtime = runtime_index.find(scheduled->thread.process);
                reserved_runtimes[processor] = admitted_runtime;
                if (bounded_execution) {
                    reservable_ticks -=
                        std::min(reservable_ticks, scheduled->tick_budget);
                }
                if (scheduled_batch.size() >= lane_limit ||
                    (scheduled_batch.size() == 1U && primary_serial(*scheduled))) {
                    break;
                }
                selected_memories[scheduled_batch.size() - 1] =
                    admitted_runtime ? admitted_runtime->memory.get() : nullptr;
                global_peer_exhausted = false;
                if (interactive_window) {
                    // The dispatch hint can belong to another UI client.
                    // Only the admitted primary can nominate a provider.
                    admitted_runtime->kernel->queued_mach_dependency_providers(providers);
                }
            }
            // A debugger-selected thread is the only thread allowed to make
            // progress for this resume request. Other handoff hints consume
            // one processor; the remaining processors still select from XNU's
            // run queues independently.
            if (debugger_only)
                break;
        }
        if (!native_a32 && !async_jit) {
            // A singleton input turn cannot consume a deferred grant.
            if (deferred_same_vm_thread && !scheduled_batch.empty() &&
                scheduled_batch.front().thread != deferred_same_vm_thread &&
                primary_serial(scheduled_batch.front())) {
                if (scheduler.is_runnable(*deferred_same_vm_thread))
                    skipped_same_vm = deferred_same_vm_thread;
            }
            if (deferred_same_vm_thread != skipped_same_vm)
                deferred_same_vm_skips = 0;
            deferred_same_vm_thread = skipped_same_vm;
            if (skipped_same_vm && deferred_same_vm_skips < 2U)
                ++deferred_same_vm_skips;
        }

        std::optional<std::uint64_t> display_vsync_tick_budget;
        if (!native_a32 && display_vsync_deadline) {
            const auto now = lane_policy.host_mapped
                ? initial_runtime->kernel->current_absolute_time() : dispatch_guest_now;
            if (*display_vsync_deadline > now) {
                display_vsync_tick_budget = std::max<std::uint64_t>(
                    1, duration_to_guest_ticks(*display_vsync_deadline - now,
                           darwin::mach::thread_policy::
                               absolute_time_units_per_second,
                           guest_ticks_per_second));
            }
        }
        auto batch_ticks = remaining_ticks;
        const bool plan_jit_budget = !native_a32 && lane_policy.host_mapped;
        const auto host_control_delay =
            plan_jit_budget && host_control_deadline
                ? std::optional<std::chrono::nanoseconds> { std::chrono::
                          duration_cast<std::chrono::nanoseconds>(
                              *host_control_deadline - std::chrono::steady_clock::now()) }
                : std::nullopt;
        const auto display_deadline_delay =
            plan_jit_budget && realtime_pacer && display_vsync_deadline
                ? std::optional<std::chrono::nanoseconds> { realtime_pacer
                          ->delay_until(*display_vsync_deadline) }
                : std::nullopt;
        const auto measured_jit_block = std::chrono::nanoseconds {
            static_cast<std::chrono::nanoseconds::rep>(
                plan_jit_budget ? performance_counters().jit_block_compile_p99_nanoseconds() : 0)
        };
        const auto prepare_guest_slice = [&](PreparedGuestSlice& prepared,
                                             const XnuScheduledSlice& scheduled_value,
                                             Runtime* selected_runtime,
                                             JitLanePolicy::Clock::time_point budget_now) {
            const auto index =
                static_cast<std::size_t>(scheduled_value.thread.thread);
            auto& cpu = selected_runtime->cpus->cpu(index);
            const bool background_throttled = plan_jit_budget && interactive_window &&
                (protect_frame || has_foreground_runnable) &&
                !lane_role(*selected_runtime).critical() &&
                scheduled_value.thread != direct_dependency_thread;
            // The runner can hand off directly between signal frames. Cap
            // latency-sensitive work instead of sending an untagged timeout
            // that could arrive in the command loop or a subsequent RUN.
            const bool short_native_turn = async_native
                ? urgent_receiver(scheduled_value.thread) ||
                    ((boost_ui || display_callback_work_active) &&
                        (selected_runtime == panel_owner || active_process == scheduled_value.thread.process ||
                            input_receiver_process == scheduled_value.thread.process ||
                            display_urgent_process == scheduled_value.thread.process ||
                            selected_runtime->kernel->process().execution_policy->role() == DarwinProcessRole::FocalUi))
                : native_a32 && (boost_ui || display_callback_work_active) &&
                scheduled_value.thread != ipc_dependency_thread &&
                scheduled_value.thread.process != transition_process &&
                !lane_role(*selected_runtime).relevant_peer();
            const auto budget = native_a32
                ? GuestExecutionPolicy::Budget { .duration = short_native_turn
                        ? std::chrono::microseconds { 750 }
                        : async_native && selected_runtime->native_compute_credits[index] >= 2 &&
                                !boost_ui && !display_callback_work_active
                            ? NativeProcessRuntime::compute_checkpoint_interval
                            : NativeProcessRuntime::checkpoint_interval }
                : !lane_policy.host_mapped ? GuestExecutionPolicy::Budget { }
                : guest_execution_policy.plan_budget(scheduler, GuestExecutionBudgetRequest {
                    .thread = scheduled_value.thread,
                    .jit_block_p99 = measured_jit_block,
                    .host_control_delay = host_control_delay,
                    .guest_realtime_deadline_delay = display_deadline_delay,
                    .latency_sensitive = display_callback_work_active ||
                        (input_preferred_thread && *input_preferred_thread == scheduled_value.thread),
                    .now = budget_now,
                    .interacting = interacting && has_foreground_runnable,
                    .background_throttled = background_throttled,
                });
            auto slice = native_a32 ? std::numeric_limits<std::uint64_t>::max()
                : bounded_execution ? std::min(batch_ticks,
                                                 scheduled_value.tick_budget)
                                           : scheduled_value.tick_budget;
            if (display_vsync_tick_budget &&
                *display_vsync_tick_budget < slice) {
                performance_counters().record_display_vsync_budget(
                    slice, *display_vsync_tick_budget);
                slice = *display_vsync_tick_budget;
            }
            if (bounded_execution)
                batch_ticks -= slice;
            prepared.scheduled = scheduled_value;
            prepared.runtime = selected_runtime;
            prepared.thread_index = index;
            prepared.deferred_svc = false;
            prepared.host_tick_budget_limited = false;
            prepared.budget = budget;
            prepared.host_continuation.reset();
            prepared.admitted_at = budget_now;
            // Only async JIT lanes reuse request storage. All other slices
            // were just emplaced with a fresh result and empty callbacks.
            auto& execution = prepared.execution;
            if (async_batch)
                execution = {};
            execution.cpu = &cpu;
            execution.execution_slot = scheduled_value.processor;
            execution.tick_budget = slice;
            execution.host_slice_budget = budget.duration;
            execution.single_step = debug_request && debug_request->kind == GdbResumeKind::Step;
            execution.new_host_turn = budget.new_turn;
            execution.progress_step = !native_a32 &&
                guest_execution_policy.needs_progress_step(scheduled_value.thread);
        };
        // The direct owner commits first. Construct it in its final, reserved
        // slot so neither the request nor its self-referencing continuation
        // has to move when the remaining reservations go to workers.
        const bool direct = async_native && !scheduled_batch.empty() &&
            !reserved_runtimes.front()->pending_exec;
        for (std::size_t i = 0; !async_batch && i < scheduled_batch.size(); ++i) {
            const auto& scheduled_value = scheduled_batch[i];
            // Native reservation and preparation are contiguous on the
            // control owner. Commit still validates the exact execution token.
            if (!native_a32 && !scheduler.contains(scheduled_value.thread))
                continue;
            auto* selected_runtime = async_native ? reserved_runtimes[i]
                : native_a32 ? runtime_index.find(scheduled_value.thread.process)
                             : reserved_runtimes[scheduled_value.processor];
            if (selected_runtime == nullptr ||
                scheduled_value.thread.thread >=
                    selected_runtime->cpus->size()) {
                throw std::runtime_error {
                    "scheduler selected an unknown guest thread"
                };
            }
            // Async admission already checked the owner. No guest execution
            // or lifecycle work intervenes between reservation and preparation.
            if (!async_native && selected_runtime->kernel->process().exited) {
                scheduler.remove_process(
                    selected_runtime->kernel->process().pid);
                guest_execution_policy.forget_process(
                    selected_runtime->kernel->process().pid);
                guest_parallelism_policy.forget_process(
                    selected_runtime->kernel->process().pid);
                continue;
            }
            auto& storage = direct && i == 0 ? lanes.ready : prepared_slices;
            prepare_guest_slice(storage.emplace_back(), scheduled_value, selected_runtime,
                plan_jit_budget ? std::chrono::steady_clock::now() : dispatch_host_now);
        }

        // Serial selection can stop after its first lane. Bound that lane too,
        // including syscall-density recovery, so short compute phases do not
        // finish before the policy can reconsider parallel execution. When
        // probing a batch, bound stable peers as well.
        std::optional<std::uint64_t> measurement_tick_limit;
        if (!native_a32 && !async_jit && guest_processor_count > 1U) {
            for (const auto& prepared : prepared_slices) {
                if (prepared_slices.size() == 1U &&
                    !guest_parallelism_policy.should_serialize(
                        prepared.scheduled.thread))
                    continue;
                if (const auto limit =
                        guest_parallelism_policy.measurement_tick_limit(
                            prepared.scheduled.thread))
                    measurement_tick_limit =
                        measurement_tick_limit
                            ? std::min(*measurement_tick_limit, *limit)
                            : *limit;
            }
        }
        if (measurement_tick_limit) {
            for (auto& prepared : prepared_slices) {
                if (prepared.execution.tick_budget > *measurement_tick_limit) {
                    prepared.execution.tick_budget = *measurement_tick_limit;
                    prepared.host_tick_budget_limited = true;
                }
            }
        }

        // Check the final batch again before granting exclusive VM leases.
        // An SVC-dense thread always uses the immediate serial path.
        const auto independent_memory = [&] {
            for (auto current = prepared_slices.begin();
                current != prepared_slices.end(); ++current) {
                if (std::any_of(prepared_slices.begin(), current,
                        [&](const auto& earlier) {
                            return earlier.runtime->memory == current->runtime->memory;
                        }))
                    return false;
            }
            return true;
        };
        // A recovery step, like a debugger step, runs without a parallel
        // memory lease. Keep it out of concurrent JIT batches.
        const bool parallel_safe = !native_a32 && prepared_slices.size() > 1 &&
            prepared_slices.size() <= execution_channel_count && independent_memory() &&
            std::none_of(prepared_slices.begin(), prepared_slices.end(), [&](const auto& prepared) {
                return hard_serial(prepared.scheduled.thread);
            });
        const auto admission_time = native_a32 || async_batch
            ? dispatch_host_now : std::chrono::steady_clock::now();
        if (!native_a32)
            lane_policy.finalize_batch(scheduler, prepared_slices, parallel_safe,
                interactive_window, admission_time, lane_deadline);
        const bool async_turn = async_native && !direct;
        const auto parallel_guest_batch = async_turn || (!direct && prepared_slices.size() > 1U);
        const bool interactive_pair = lane_policy.host_mapped && interactive_window && parallel_guest_batch;
        if (physical_input && (parallel_guest_batch || async_batch))
            guest_execution_coordinator->arm_host_completions(true);
        if (!native_a32 && parallel_guest_batch) {
            // A nearly exhausted Guest quantum must not leave its lane idle
            // for a full peer quantum before the kernel commit window closes.
            // Bound work at admission; native time budgets and channel entry
            // remain independent. A shortened slice is host cooperation, not
            // Guest quantum expiration, and consumed ticks are never padded.
            const auto shortest = std::min_element(prepared_slices.begin(),
                prepared_slices.end(), [](const auto& left, const auto& right) {
                    return left.execution.tick_budget <
                        right.execution.tick_budget;
                })->execution.tick_budget;
            for (auto& prepared : prepared_slices) {
                if (prepared.execution.tick_budget > shortest) {
                    prepared.execution.tick_budget = shortest;
                    prepared.host_tick_budget_limited = true;
                }
            }
        }
        // A serial continuation lives only until this turn returns. Borrow
        // the larger native predicate so std::function can keep it inline.
        const auto native_peer_runnable = [&] {
            return lanes.refill_due() ||
                peer_activity_generation.load(std::memory_order_acquire) != peer_observed ||
                NativeProcessRuntime::has_runnable_peer(scheduler, dispatch_observation);
        };
        bool panel_deferred = false;
        const auto configure_slice = [&](PreparedGuestSlice& prepared, bool worker) {
            auto& cpu = *prepared.execution.cpu;
            if (!native_a32) {
                prepared.admitted_at = admission_time;
                cpu.set_parallel_svc_handler({});
            }
            cpu.clear_halt();
            // A completed image preparation resumes at the lifecycle commit,
            // before any further instruction from the old address space.
            if (prepared.runtime->pending_exec &&
                prepared.runtime->pending_exec->processor == prepared.thread_index)
                cpu.halt(Dynarmic::HaltReason::UserDefined6);
            if (!native_a32 && !options.executor_factory && !tiered_execution) {
                auto& execution = prepared.execution;
                execution.host_channel = prepared.scheduled.processor;
                execution.scheduled_processor = prepared.scheduled.processor;
                // Each runtime owns a single CpuCluster. Serial windows reuse
                // slot zero even when a recovery step split a selected batch.
                execution.execution_slot = 0;
                if (parallel_guest_batch) {
                    for (const auto& prior : prepared_slices) {
                        if (&prior == &prepared)
                            break;
                        if (prior.runtime->cpus == prepared.runtime->cpus)
                            ++execution.execution_slot;
                    }
                }
            }
            // Concurrent workers publish execution state and dirty memory.
            // The control owner enters a singleton's syscalls directly.
            prepared.deferred_svc = parallel_guest_batch || worker;
            // Independent processes can each own their address space for this
            // slice. Only threads executing in the same VM need lane-local
            // memory tables. Shared writable backings still use checked access.
            const auto shared_vm = !native_a32 && parallel_guest_batch &&
                std::any_of(prepared_slices.begin(), prepared_slices.end(),
                    [&](const auto& peer) {
                        return &peer != &prepared &&
                            peer.runtime->memory == prepared.runtime->memory;
                    });
            prepared.execution.exclusive_memory =
                !native_a32 && !shared_vm && !tiered_execution &&
                    prepared.runtime->precompile_tasks.empty()
                ? prepared.runtime->memory.get() : nullptr;
            prepared.execution.cpu->set_parallel_memory_allowed(
                !native_a32 && (shared_vm || tiered_execution) &&
                prepared.runtime->precompile_tasks.empty());
            prepared.execution.cpu->set_svc_dispatch_mode(
                prepared.deferred_svc ? SvcDispatchMode::Deferred
                                     : SvcDispatchMode::Immediate);
            if (native_a32) {
                const auto now = std::chrono::steady_clock::now();
                const auto panel = panel_host_deadline.value_or(std::chrono::steady_clock::time_point {});
                // Recheck after preparation, before switching the UP context.
                if (native_up && native_process_runtime.defer_for_panel(scheduler,
                        prepared.scheduled, panel_host_deadline && panel <= now)) {
                    panel_deferred = true;
                    return;
                }
                if (native_process_runtime.switch_thread(prepared.scheduled.thread,
                        prepared.scheduled.processor, prepared.deferred_svc))
                    prepared.execution.cpu->clear_exclusive_state(
                        prepared.scheduled.processor);
                // Revisit input, GPU completions and panel work within 500 us.
                // Only extend a singleton turn when
                // no input or frame dependency is ready to run.
                const bool serial_scanout = native_interaction && !prepared.deferred_svc &&
                    prepared.runtime == panel_owner && !gdb_server &&
                    panel > now &&
                    (!host_control_deadline || *host_control_deadline > now) &&
                    !NativeProcessRuntime::has_runnable_peer(scheduler, dispatch_observation);
                prepared.execution.continue_until_host_deadline = serial_scanout;
                const auto host_limit = serial_scanout
                    ? std::chrono::microseconds { 500 }
                    : prepared.execution.host_slice_budget;
                prepared.execution.host_deadline = now + host_limit;
                if (client_deadline && prepared.scheduled.thread == frame_preference)
                    prepared.execution.host_deadline = std::min(
                        prepared.execution.host_deadline, *client_deadline);
                if (host_control_deadline)
                    prepared.execution.host_deadline = std::min(
                        prepared.execution.host_deadline, *host_control_deadline);
                // Hardware execution uses a wall-clock checkpoint. Give the
                // control owner the same upcoming panel deadline as the JIT.
                if (panel > now)
                    prepared.execution.host_deadline = std::min(
                        prepared.execution.host_deadline, panel);
            } else if (lane_policy.host_mapped) {
                // Dispatch and the memory lease must not consume a fresh
                // cooperation budget. Continuations keep their fixed turn.
                auto& execution = prepared.execution;
                if (!execution.new_host_turn || execution.single_step)
                    execution.host_deadline = prepared.budget.deadline;
                execution.host_deadline = std::min(execution.host_deadline, lane_deadline);
            }
            if (lane_policy.host_mapped && !prepared.deferred_svc && (direct || prepared_slices.size() == 1) &&
                !gdb_server && (direct || scheduler.host_await_count() == 0)) {
                prepared.host_continuation.emplace(*prepared.runtime->kernel,
                    scheduler, prepared.scheduled.thread,
                    prepared.execution.continue_until_host_deadline, disable_scheduler_preemption);
                if (!native_a32) {
                    prepared.host_continuation->peer_runnable =
                        [&has_ui_peer, memory = prepared.runtime->memory.get()] {
                            return has_ui_peer(memory);
                        };
                } else {
                    prepared.host_continuation->peer_runnable = std::cref(native_peer_runnable);
                }
                prepared.execution.continuation = &*prepared.host_continuation;
            }
        };
        if (direct)
            configure_slice(lanes.ready.front(), false);
        for (auto& prepared : prepared_slices) {
            configure_slice(prepared, direct);
            if (panel_deferred)
                break;
        }

        if (panel_deferred)
            continue;

        if (!native_a32)
            lane_policy.configure_execution(prepared_slices, interactive_window, admission_time);

        // Retain the accumulated prefix while a serial window resumes. Kernel
        // statistics and retirement queries reuse the existing pending-tick view.
        if (direct) {
            lanes.set_direct_owner(lanes.ready.front().runtime);
            pending_kernel_entries = lanes.ready;
            if (!prepared_slices.empty()) {
                lanes.submit(prepared_slices, 1);
                prepared_slices.clear();
            }
        } else if (!async_turn) {
            pending_kernel_entries = prepared_slices;
        }
        serial_phase.checkpoint(PerfLatencyKind::RuntimeGuestExecution);
        const Cpu::SerialInput serial_input {
            physical_input ? &physical_input->generation : nullptr, input_observed };
        struct RestoreInput {
            const Cpu::SerialInput* previous { Cpu::serial_input };
            ~RestoreInput() { Cpu::serial_input = previous; }
        };
        if (async_turn) {
            lanes.submit(prepared_slices);
            prepared_slices.clear();
            if (lanes.outstanding() && lanes.ready.empty())
                lanes.try_collect();
            if (lanes.outstanding() && lanes.ready.empty()) {
                auto deadline = std::min(lane_deadline,
                    std::chrono::steady_clock::now() + std::chrono::milliseconds { 1 });
                if (realtime_pacer) {
                    auto guest_deadline = poll_index.next_guest_deadline();
                    if (next_sibling_local_timer_deadline)
                        guest_deadline = std::min(guest_deadline, *next_sibling_local_timer_deadline);
                    if (const auto timer = initial_runtime->kernel->shared_timer_deadline_snapshot().deadline)
                        guest_deadline = std::min(guest_deadline, *timer);
                    if (guest_deadline != EventPollGate::never)
                        deadline = std::min(deadline, realtime_pacer->host_deadline_for(guest_deadline));
                }
                if (poll_index.next_host_deadline() != EventPollGate::no_probe)
                    deadline = std::min(deadline, std::chrono::steady_clock::time_point {
                        std::chrono::nanoseconds { poll_index.next_host_deadline() } });
                lanes.wait(deadline);
            }
            if (lanes.ready.empty() && lanes.outstanding())
                continue;
        } else if (native_a32) {
            if (direct || !prepared_slices.empty()) {
                auto& first = direct ? lanes.ready.front() : prepared_slices.front();
                if ((!direct && prepared_slices.size() != 1) || !scheduler.activate_native_slice(first.scheduled))
                    throw std::logic_error { "invalid native singleton reservation" };
                auto& request = first.execution;
                auto* kernel = first.runtime->kernel.get();
                auto& entry = native_process_runtime.entry(0);
                const bool install_service = !gdb_server && !request.single_step && !request.progress_step;
                if (install_service)
                    kernel->prepare_thread_entry(*request.cpu, entry);
                GlesCopyAssist assist { request.continuation != nullptr };
                const RestoreInput restore;
                if (physical_input && request.continuation)
                    Cpu::serial_input = &serial_input;
                if (direct)
                    lanes.start_direct_turn();
                {
                    // Keep the callable small enough for std::function's inline storage.
                    struct DirectService {
                        CompatibilityKernel* kernel;
                        Cpu* cpu;
                        NativeAsyncLanes* lanes;
                    } direct_service { kernel, request.cpu, &lanes };
                    struct ClearService {
                        execution::KernelEntry& entry;
                        ~ClearService() { entry.service = {}; }
                    } clear_service { entry };
                    if (install_service) {
                        entry.service = [&direct_service](std::uint32_t svc) {
                            const auto& [owner, cpu, active_lanes] = direct_service;
                            const bool handled = owner->try_thread_dispatch(*cpu, svc);
                            if (handled && active_lanes->refill_due())
                                cpu->request_host_checkpoint();
                            return handled;
                        };
                    }
                    native_process_runtime.run_singleton(*guest_execution_coordinator, request, service_host);
                }
                lanes.set_direct_owner(nullptr);
                first.runtime->last_native_run = std::chrono::steady_clock::now();
                native_process_runtime.account_calls(*kernel, request);
                if (native_turn_timing)
                    native_process_runtime.report_turn(first.scheduled.thread.process, request);
            }
        } else if (parallel_guest_batch) {
            for (auto& prepared : prepared_slices)
                execution_requests.push_back(&prepared.execution);
            if (independent_event_owner)
                guest_execution_coordinator->run_with_control_lane(
                    execution_requests, service_host);
            else
                guest_execution_coordinator->run(execution_requests, service_host);
        } else if (!prepared_slices.empty()) {
            auto& prepared = prepared_slices.front();
            const auto* info = scheduler.find_info(prepared.scheduled.thread);
            if (!info || info->state != XnuThreadState::Running ||
                prepared.runtime->kernel->process().exited) {
                prepared.execution.skipped_before_entry = true;
            } else {
                auto& execution = prepared.execution;
                const auto enter_serial = [&] {
                    jit_accounting.activate(prepared.scheduled);
                    // A skipped turn cannot invalidate the previous ARM exclusive monitor.
                    if ((options.executor_factory || tiered_execution) && guest_processor_count == 1 &&
                        last_serial_thread != prepared.scheduled.thread) {
                        execution.cpu->clear_exclusive_state(prepared.scheduled.processor);
                        last_serial_thread = prepared.scheduled.thread;
                    }
                };
                execution.on_serial_entry = std::cref(enter_serial);
                GlesCopyAssist assist { execution.continuation != nullptr && independent_event_owner };
                std::array<GuestExecutionRequest*, 1> request { &execution };
                if (independent_event_owner) {
                    // Preserve the coordinator's own signal whenever armed.
                    // Its absence permits serial graphics/file continuations.
                    const RestoreInput restore;
                    if (physical_input && !host_awaiting && execution.continuation)
                        Cpu::serial_input = &serial_input;
                    else if (physical_input)
                        guest_execution_coordinator->arm_host_completions(true);
                    guest_execution_coordinator->run_on_control_owner(execution, service_host);
                } else
                    guest_execution_coordinator->run(request, service_host);
                execution.on_serial_entry = {};
            }
        }

        if (interactive_pair)
            lane_policy.observe(prepared_slices.front().execution.completed_at,
                std::chrono::steady_clock::now());
        if (!async_batch)
            serial_phase.checkpoint(PerfLatencyKind::RuntimeKernelCommit);
        // A VM's profile publication is safe once its sole worker returns.
        const auto observe_jit_entry = [&](const PreparedGuestSlice& prepared) {
            if (scheduler_handoff_thread == prepared.scheduled.thread)
                scheduler_handoff_thread.reset();
            if (performance_counters().cpu_source_diagnostics_enabled() &&
                prepared.scheduled.runnable_since != std::chrono::steady_clock::time_point { }) {
                const auto* scheduled = &prepared.scheduled;
                const auto& context = dispatch_contexts[scheduled->processor];
                const auto dispatched_at = context.dispatched_at;
                const auto nanoseconds = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        dispatched_at - scheduled->runnable_since).count());
                performance_counters().record_diagnostic_scheduler_dispatch(
                    scheduled->thread.process, scheduled->thread.thread,
                    scheduled->runnable_generation,
                    scheduled->front_continuation, nanoseconds, &context);
                // Transition-localization probe. It records only severe
                // runnable starvation while CPU source diagnostics are
                // explicitly active.
                if (nanoseconds >= 50'000'000U) {
                    const auto* info = scheduler.find_info(scheduled->thread);
                    const auto transition =
                        initial_runtime->kernel
                            ->foreground_transition_snapshot();
                    output.line(
                        "[perf] scheduler-stall pid=" +
                        std::to_string(scheduled->thread.process) +
                        " thread=" +
                        std::to_string(scheduled->thread.thread) +
                        " wait-ns=" + std::to_string(nanoseconds) +
                        " dispatched-ns=" + std::to_string(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(
                                dispatched_at.time_since_epoch()).count()) +
                        " runnable-generation=" +
                        std::to_string(scheduled->runnable_generation) +
                        " dispatch-reason=" +
                        std::to_string(static_cast<unsigned>(dispatch.reason)) +
                        " priority=" +
                        (info ? std::to_string(info->scheduled_priority)
                              : "none") +
                        " base-priority=" +
                        (info ? std::to_string(info->base_priority)
                              : "none") +
                        " transition-destination=" +
                        (transition && transition->destination
                                ? std::to_string(
                                      transition->destination->process_id)
                                : "none") +
                        " preferred=" +
                        std::to_string(
                            preferred_thread &&
                            *preferred_thread == scheduled->thread) +
                        " display-pending=" +
                        std::to_string(display_callback_pending) +
                        " receive-pending=" +
                        std::to_string(display_receive_pending) +
                        " realtime-process=" +
                        (display_urgent_process
                                ? std::to_string(*display_urgent_process)
                                : "none") +
                        " receiver-thread=" +
                        (display_urgent_receiver_thread
                                ? std::to_string(
                                      display_urgent_receiver_thread->thread)
                                : "none") +
                        " callback-thread=" +
                        (display_urgent_thread
                                ? std::to_string(
                                      display_urgent_thread->thread)
                                : "none") +
                        " dependency-processor=" +
                        (display_dispatch_snapshot.dependency
                                ? std::to_string(
                                      *display_dispatch_snapshot.dependency)
                                : "none") +
                        " transition-terminal=" +
                        (transition
                                ? std::to_string(static_cast<unsigned>(
                                      transition->terminal_state))
                                : "none"));
                }
            }
            auto& runtime = *prepared.runtime;
            const auto& slice_result = prepared.execution.result;
            const auto thread = prepared.scheduled.thread;
            // Only actual service by a different thread honors the callback's yield.
            frame_yield.executed(thread, slice_result.ticks_consumed);
            if (display_yielded_thread && *display_yielded_thread != thread &&
                slice_result.ticks_consumed != 0)
                display_yielded_thread.reset();
            performance_counters().record_diagnostic_input_execute(
                thread.process, thread.thread, prepared.admitted_at);
            // Immediate and deferred dispatch publish wait changes at the
            // mutation itself. Faults can install a new exception continuation.
            if (lane_policy.host_mapped && slice_result.translated_code && slice_result.host_execution_ns >
                    static_cast<std::uint64_t>(std::chrono::nanoseconds { JitLanePolicy::late }.count()))
                runtime.peer_translation_cooldown =
                    std::chrono::steady_clock::now() + JitLanePolicy::cooldown;
            if (prepared.execution.error != nullptr ||
                slice_result.file_page_fault.has_value() ||
                slice_result.fault.has_value() ||
                slice_result.architectural_exception.has_value() ||
                !slice_result.exception.empty() ||
                slice_result.debug_breakpoint.has_value()) {
                runtime.kernel->invalidate_event_poll();
            }
            const auto generation =
                runtime.memory->translation_profile_mapping_generation();
            if (generation != runtime.translation_profile_mapping_generation) {
                runtime.translation_profile_mapping_generation = generation;
                runtime.cpus->retry_deferred_translation_profile();
                if (runtime.jit_work_signal)
                    runtime.jit_work_signal->notify_work();
            }
        };
        std::uint64_t async_round_ticks = 0;
        if (async_batch) {
            using Clock = JitLanePolicy::Clock;
            const auto round_start = Clock::now();
            auto round_deadline = std::min(lane_deadline,
                round_start + JitLanePolicy::async_round_limit(interactive_window));
            // Read process-local timer state before admitting any lanes. A
            // later rearm in any task requires a fresh serial device pass.
            const auto local_timer_generation =
                initial_runtime->kernel->local_device_timer_generation_snapshot();
            const auto initial_device_deadline =
                initial_runtime->kernel->next_local_device_timer_deadline();
            const auto clamp_timers = [&](const CompatibilityKernel& kernel) {
                auto guest = next_sibling_local_timer_deadline.value_or(EventPollGate::never);
                if (initial_device_deadline)
                    guest = std::min(guest, *initial_device_deadline);
                if (const auto timer = kernel.shared_timer_deadline_snapshot().deadline)
                    guest = std::min(guest, *timer);
                if (guest != EventPollGate::never)
                    round_deadline = std::min(round_deadline, realtime_pacer->host_deadline_for(guest));
            };
            clamp_timers(*initial_runtime->kernel);
            const auto processes_at_entry = next_pid;
            auto next_host_service = round_start + std::chrono::milliseconds { 1 };
            async_jit_round.open = true;
            async_jit_round.draining = false;
            pending_kernel_entries = async_jit_round.lanes;
            const auto admit_async_lanes = [&](bool refill, Clock::time_point now) {
                for (const auto& scheduled : scheduled_batch) {
                    const auto channel = scheduled.processor;
                    auto& lane = async_jit_round.lanes[channel];
                    auto* runtime = reserved_runtimes[channel];
                    prepare_guest_slice(lane, scheduled, runtime, now);
                    lane.deferred_svc = true;
                    auto& execution = lane.execution;
                    execution.host_channel = channel;
                    execution.scheduled_processor = scheduled.processor;
                    execution.execution_slot = 0;
                    execution.exclusive_memory = runtime->precompile_tasks.empty()
                        ? runtime->memory.get() : nullptr;
                    execution.host_deadline = execution.new_host_turn ? round_deadline
                        : std::min(round_deadline, lane.budget.deadline);
                    execution.absolute_deadline = round_deadline;
                    execution.cpu->clear_halt();
                    execution.cpu->set_parallel_memory_allowed(false);
                    execution.cpu->set_svc_dispatch_mode(SvcDispatchMode::Deferred);
                    // IPC wakes must latch on execution_pending even if this
                    // carrier has not entered Cpu::run yet.
                    const auto qos = scheduler.publish_reserved_slice_with_qos(scheduled);
                    if (!qos)
                        throw std::logic_error { "JIT reservation is no longer pending" };
                    async_jit_round.submit(channel, *qos, refill);
                }
            };
            const auto deliver_async_wakes = [&] {
                auto& pending = async_jit_round.awaiting_delivery;
                if (async_jit_round.draining || pending.empty())
                    return;

                // Delivery may append wakes or synchronously quiesce peers.
                // Visit only the original prefix and retain no iterators.
                const auto ready_to_remove = [&](XnuThreadId thread) {
                    auto* runtime = runtime_index.find(thread.process);
                    if (runtime && async_jit_round.has_active_lane(runtime))
                        return false;
                    if (!runtime || runtime->kernel->process().exited ||
                        thread.thread >= runtime->cpus->size() ||
                        thread.thread >= runtime->allocated.size() || !runtime->allocated[thread.thread])
                        return true;
                    const auto info = scheduler.dispatch_info(thread);
                    if (!info)
                        return true;
                    if (info->delivery_blocked)
                        return false;
                    auto& kernel = *runtime->kernel;
                    if (!kernel.has_pending_event(thread.thread))
                        return true;
                    if (runtime->frame_continuation.waiting(thread.thread) ||
                        display_urgent_process == thread.process) {
                        async_jit_round.request_drain();
                        return false;
                    }
                    const auto delivery = kernel.deliver_pending_event_outcome(
                        runtime->cpus->cpu(thread.thread));
                    if (delivery != EventDelivery::CompletedRunnable)
                        return !async_jit_round.draining && !kernel.has_pending_event(thread.thread);
                    if (kernel.process().exited) {
                        scheduler.remove_process(thread.process);
                        guest_execution_policy.forget_process(thread.process);
                        guest_parallelism_policy.forget_process(thread.process);
                        async_jit_round.request_drain();
                        return true;
                    }
                    const auto delivered_input = kernel.take_last_delivered_graphics_input(thread.thread);
                    const auto made_runnable = scheduler.make_runnable(thread);
                    if (made_runnable && scheduler.host_continuation_allowed(thread))
                        guest_execution_policy.host_completed(thread);
                    if (made_runnable && delivered_input && delivered_input->physical_sequence) {
                        performance_counters().record_diagnostic_input_runnable(
                            *delivered_input->physical_sequence, thread.process, thread.thread);
                        input_preferred_thread = thread;
                        async_input_thread = thread;
                        async_jit_round.request_drain();
                    }
                    return true;
                };
                for (unsigned pass = 0; pass < 4U && !pending.empty(); ++pass) {
                    bool progress = false;
                    std::size_t index = 0;
                    for (auto remaining = pending.size(); remaining; --remaining) {
                        if (ready_to_remove(pending[index])) {
                            pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(index));
                            progress = true;
                        } else {
                            ++index;
                        }
                        if (async_jit_round.draining)
                            return;
                    }
                    if (!progress)
                        break;
                }
            };
            const auto drain_due = [&] {
                return hard_stop || host.stop_requested() || !pending_control_commands.empty() ||
                    initial_runtime->kernel->local_device_timer_generation_snapshot() != local_timer_generation ||
                    next_pid != processes_at_entry ||
                    urgent_host_generation.load(std::memory_order_acquire) != urgent_observed ||
                    (physical_input && physical_input->generation.generation() != input_observed) ||
                    display_state->presented_frames() != observed_display_submissions ||
                    (!async_jit_round.has_active_lane(initial_runtime) && initial_runtime->kernel->process().exited);
            };
            // Keep the outer epoch intact. It covers other shared interests
            // (Mach topology, HID, vnode changes) that require a serial pass.
            auto async_epoch = *previous_poll_epoch;
            bool retry_shared = false;
            const auto service_async_host_completions = [&](Clock::time_point now, std::uint64_t guest_now) {
                // Sample the coordinator first: a producer racing this pass
                // either joins our snapshot or leaves the next wait signalled.
                async_jit_round.coordinator.poll_host_completions();
                const auto activity = host_activity_generation.load(std::memory_order_acquire);
                const auto pages = poll_dirty->page_completions.load(std::memory_order_acquire);
                const bool shared = retry_shared || activity != polled_host_activity_generation ||
                    pages != polled_pages;
                const auto host_ns = EventPollGate::host_ns(now);
                const bool probe_due = host_ns >= poll_index.next_host_deadline() ||
                    guest_now >= poll_index.next_guest_deadline();
                if (!shared && !probe_due && std::ranges::none_of(poll_dirty->words, [](const auto& word) {
                        return word.load(std::memory_order_acquire) != 0;
                    }))
                    return;
                if (poll_reindex || indexed_runtime_count != runtimes.size() ||
                    runtimes.size() > PollDirtySet::capacity) {
                    async_jit_round.request_drain();
                    return;
                }
                // Shared service can also retire task-local rename effects.
                // Borrow an idle kernel, even when launchd itself is running.
                const auto idle = std::ranges::find_if(runtimes, [&](const auto& vm) {
                    return !async_jit_round.has_active_lane(vm.get());
                });
                if (idle == runtimes.end())
                    return; // Keep all bits and generations for the next commit.
                auto& kernel = *(*idle)->kernel;
                bool io_changed = false;
                bool file_changed = false;
                if (shared) {
                    polled_host_activity_generation = activity;
                    polled_pages = pages;
                    kernel.service_shared_events();
                    const auto epoch = kernel.poll_epoch();
                    io_changed = epoch.io != async_epoch.io;
                    file_changed = epoch.file != async_epoch.file;
                    async_epoch = epoch;
                }
                // begin exchanges producer words before scanning. Re-publish
                // skipped slots, including those selected only by a shared
                // epoch. Their next idle pass must defeat cached file waits.
                poll_index.begin(*poll_dirty, false, io_changed, false, file_changed,
                    false, false, false);
                if (probe_due)
                    poll_index.include_deadlines(guest_now, host_ns);
                const auto count = runtimes.size();
                for (auto slot = poll_index.next(); slot < count; slot = poll_index.next()) {
                    auto* vm = runtimes[slot].get();
                    if (async_jit_round.draining || async_jit_round.has_active_lane(vm)) {
                        vm->event_delivery_pending = true;
                        // Active lanes re-publish their dirty bit once committed,
                        // avoiding a self-loop on poll_dirty while they stay busy.
                        if (async_jit_round.draining)
                            poll_dirty->words[slot / 64].fetch_or(
                                std::uint64_t { 1 } << (slot % 64), std::memory_order_release);
                        continue;
                    }
                    poll_runtime(vm, slot, file_changed, true);
                }
                // Retiring a file FIFO head may immediately admit another
                // task without a new host wake.
                const auto after = kernel.poll_epoch();
                retry_shared = after.file != async_epoch.file || after.io != async_epoch.io;
                clamp_timers(kernel);
            };
            try {
                admit_async_lanes(false, round_start);
                while (async_jit_round.active) {
                    if (!async_jit_round.draining && drain_due())
                        async_jit_round.request_drain();
                    auto wait_deadline = std::min(next_host_service, round_deadline);
                    if (async_jit_round.active < runtimes.size()) {
                        if (poll_index.next_host_deadline() != EventPollGate::no_probe)
                            wait_deadline = std::min(wait_deadline, Clock::time_point {
                                std::chrono::nanoseconds { poll_index.next_host_deadline() } });
                        if (poll_index.next_guest_deadline() != EventPollGate::never)
                            wait_deadline = std::min(wait_deadline,
                                realtime_pacer->host_deadline_for(poll_index.next_guest_deadline()));
                    }
                    async_jit_round.wait_until(wait_deadline);
                    const auto now = Clock::now();
                    if (now >= next_host_service) {
                        collect_host_events();
                        next_host_service = now + std::chrono::milliseconds { 1 };
                    }
                    if (!async_jit_round.draining && (now >= round_deadline || drain_due()))
                        async_jit_round.request_drain();

                    // Commit the entire collected set, including any peers
                    // joined by a remote SVC, before reserving replacements.
                    while (auto* lane = async_jit_round.take_ready_lane()) {
                        auto* committed_runtime = lane->runtime;
                        serial_phase.checkpoint(PerfLatencyKind::RuntimeKernelCommit);
                        if (jit_accounting.resolve_async(lane->scheduled, lane->execution)) {
                            observe_jit_entry(*lane);
                            async_round_ticks = std::max(async_round_ticks,
                                commit_slices(std::span { lane, 1U }, async_jit_round.active, display_callback_pending,
                                    display_callback_work_active, display_inflight_callback_thread));
                            async_jit_round.finish_suspend_quiesces();
                            committed_runtime->jit_cache_activity.note_execution(now);
                        } else {
                            lane->runtime = nullptr;
                            // A superseded reservation has no kernel commit to
                            // consume a retained page ticket or exception.
                            lane->execution.result = {};
                            lane->execution.error = nullptr;
                        }
                        if (committed_runtime->pending_exec || committed_runtime->kernel->process().exited)
                            async_jit_round.request_drain();
                        --async_jit_round.active;
                        if (committed_runtime->event_delivery_pending) {
                            const auto slot = committed_runtime->kernel->event_poll_slot();
                            if (slot < PollDirtySet::capacity)
                                poll_dirty->words[slot / 64].fetch_or(
                                    std::uint64_t { 1 } << (slot % 64), std::memory_order_release);
                        }
                        serial_phase.checkpoint(PerfLatencyKind::RuntimeGuestExecution);
                    }
                    if (async_jit_round.draining)
                        continue;
                    if (scheduler_handoff_thread || drain_due()) {
                        async_jit_round.request_drain();
                        continue;
                    }
                    const auto guest_now = realtime_pacer->device_time_at(now);
                    service_async_host_completions(now, guest_now);
                    deliver_async_wakes();
                    async_jit_round.finish_suspend_quiesces();
                    if (now >= round_deadline || scheduler_handoff_thread || drain_due())
                        async_jit_round.request_drain();
                    if (async_jit_round.draining || async_jit_round.active > async_jit_round.in_flight ||
                        scheduler.runnable_count() < (async_jit_round.active ? 1U : 2U))
                        continue;
                    synchronize_scheduler_time(guest_now);
                    if (async_jit_round.active == async_jit_round.lanes.size())
                        continue;
                    reserve_async_lanes(true);
                    if (!async_jit_round.active && scheduled_batch.size() == 1) {
                        // Runnable siblings are not independent VMs. Return
                        // the lone reservation for immediate serial dispatch.
                        JitLanePolicy::release_reservation(scheduler, scheduled_batch.front());
                        scheduled_batch.clear();
                    } else {
                        admit_async_lanes(true, now);
                    }
                }
            } catch (...) {
                async_jit_round.drain();
                throw;
            }
            pending_kernel_entries = {};
            async_jit_round.open = false;
            async_jit_round.awaiting_delivery.clear();
        }

        std::size_t entered_lanes = 0;
        for (auto& prepared : prepared_slices) {
            if (native_a32)
                break;
            jit_accounting.resolve(prepared.scheduled, prepared.execution, parallel_guest_batch);
            if (prepared.execution.skipped_before_entry)
                continue;
            ++entered_lanes;
            observe_jit_entry(prepared);
        }

        if (direct)
            lanes.try_collect();
        auto& completed_slices = async_native ? lanes.ready : prepared_slices;
        const bool ran_thread = async_batch || !completed_slices.empty();
        const auto scheduler_round_ticks = async_batch ? async_round_ticks
            : commit_slices(completed_slices, entered_lanes, display_callback_pending,
                  display_callback_work_active, display_inflight_callback_thread);
        lanes.ready.clear();
        serial_phase.checkpoint(PerfLatencyKind::RuntimeDisplayRefresh);
        if (device_time_policy == DeviceTimePolicy::DeterministicExecution) {
            // Bounded runs derive DeterministicTime from executed guest ticks.
            // CPU usage and quantum accounting already happened in
            // complete_slice(); this advances only their deterministic
            // scheduler/device timeline.
            scheduler.advance_time(scheduler_round_ticks);
            if (scheduler_round_ticks != 0) {
                initial_runtime->kernel->advance_time_by(
                    guest_tick_clock.absolute_time_units(
                        scheduler_round_ticks));
                const auto advanced_time =
                    initial_runtime->kernel->current_absolute_time();
                service_sibling_devices_if_due(advanced_time);
            }
        }
        if (scheduler_round_ticks != 0 || (native_a32 && ran_thread)) {
            // IOMobileFramebuffer scans its reserved CoreSurface directly;
            // firmware does not unlock or swap that front buffer. Cache the
            // publishing task after the first lookup; imported task-local
            // mappings retain the producer provenance and cannot steal
            // ownership.
            if (display_scanout_owner == nullptr ||
                display_scanout_owner->kernel->process().exited ||
                !display_scanout_owner->kernel->owns_display_scanout()) {
                display_scanout_owner = nullptr;
                const auto producer =
                    initial_runtime->kernel->display_scanout_producer();
                auto* runtime = producer ? runtime_index.find(*producer) : nullptr;
                // Importers can keep a shared backing alive after the producer
                // releases its own mapping or exits.
                if (runtime != nullptr && !runtime->kernel->process().exited &&
                    runtime->kernel->owns_display_scanout()) {
                    display_scanout_owner = runtime;
                    output.line("[display] scanout-owner pid=" +
                        std::to_string(*producer));
                }
            }
            if (display_scanout_owner != nullptr && !lanes.has_active_lane(*display_scanout_owner))
                static_cast<void>(
                    display_scanout_owner->kernel->refresh_display_scanout());
        }
        refresh_jit_runtime_classes();
        const auto display_submissions =
            initial_runtime->kernel->display_submitted_frames();
        if (display_submissions != observed_display_submissions) {
            cancel_idle_purge();
            observed_display_submissions = display_submissions;
            last_display_submission = std::chrono::steady_clock::now();
            last_frame_dispatch = lane_policy.host_mapped ? last_display_submission : dispatch_clock();
            display_urgent_thread.reset();
            display_urgent_receiver_thread.reset();
            display_yielded_thread.reset();
            display_urgent_lease_deadline.reset();
        }
        // JIT windows have fully retired here. Native peers may still be
        // active and never participate in JIT cache quota checks.
        const auto quota_now = native_a32 ? dispatch_host_now : std::chrono::steady_clock::now();
        for (const auto& prepared : prepared_slices)
            if (!native_a32 && !prepared.execution.skipped_before_entry)
                prepared.runtime->jit_cache_activity.note_execution(quota_now);
        if (!native_a32 && quota_now - last_jit_quota_refresh >= jit_quota_refresh_period) {
            last_jit_quota_refresh = quota_now;
            latest_host_memory_budget = host.memory_budget_snapshot();
            const auto memory_pressured =
                host_memory_is_pressured(latest_host_memory_budget);
#if defined(__ANDROID__)
            if (memory_pressured && !native_retention_pressure_applied) {
                JitArtifactStore::suspend_native_session_retention();
                native_retention_reclaim_pending = true;
            }
            native_retention_pressure_applied = memory_pressured;
            if (native_retention_reclaim_pending) {
                // Immutable, unexecuted templates can be dropped while Guest
                // tasks are runnable; existing active-JIT reclamation keeps
                // its separate idle/quiescence requirements below.
                if (host_resources.submit(HostWorkKind::Maintenance,
                        std::nullopt, [] {
                            JitArtifactStore::reclaim_native_session_retention();
                        }))
                    native_retention_reclaim_pending = false;
            }
#endif
            jit_code_cache_governor.set_pressure_limited(memory_pressured);
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
            if (immutable_code_cache && immutable_code_cache->loaded.load())
                jit_code_cache_governor.refresh_actual(*immutable_code_cache->reservation,
                    immutable_code_cache->slab->code_cache_used());
#endif
            for (const auto& runtime : runtimes) {
                if (runtime->jit_cache_reservation &&
                    runtime->cpus->has_execution_resources()) {
                    jit_code_cache_governor.refresh_actual(
                        *runtime->jit_cache_reservation,
                        runtime->cpus->jit_code_cache_bytes());
                }
            }
            const auto shared_cache = options.executor_factory.shared_cache();
            const auto pending_retirement =
                runtime_reaper.pending_jit_code_bytes();
            const auto pending_bytes = pending_retirement.value_or(0U);
            const auto budget = jit_code_cache_governor.total_budget();
            const auto runtime_code = jit_code_cache_governor.total_actual();
            const std::uint64_t available =
                budget - std::min(budget, runtime_code);
            const auto shared_bytes =
                shared_cache ? shared_cache->retained_bytes() : 0U;
            jit_cache_pressure = memory_pressured || runtime_code > budget ||
                pending_bytes > available ||
                shared_bytes > available - std::min(available, pending_bytes);
            if (shared_cache)
                shared_cache->set_pressure_limited(jit_cache_pressure);
            // Resample endpoint ownership and sustained eligibility even when
            // neither the foreground identity nor the runtime list changed.
            refresh_jit_runtime_classes(true, jit_cache_pressure ? 0U
                : available - pending_bytes - shared_bytes);

            jit_artifacts->set_writeback_pressure(memory_pressured);
            if (memory_pressured && !ran_thread &&
                !pressure_reclamation_applied) {
                // Host memory pressure also calls for optional work and
                // artifact cleanup at the existing global idle boundary.
                for (auto& runtime : runtimes) {
                    bool active_precompile { };
                    for (const auto& task : runtime->precompile_tasks) {
                        if (!task.finished()) {
                            task.cancel();
                            active_precompile = true;
                        }
                    }
                    if (active_precompile) {
                        runtime->cpus->quiesce_precompilation();
                        for (const auto& task : runtime->precompile_tasks)
                            task.wait_finished();
                    }
                    runtime->precompile_tasks.clear();
                }
                pressure_trim.emplace();
                pressure_reclamation_applied = true;
            } else if (!memory_pressured) {
                pressure_reclamation_applied = false;
                pressure_trim.reset();
            }

            const bool over_budget = memory_pressured || runtime_code > budget;
#if defined(__ANDROID__)
            const bool check_suspended = !hid_queue.has_pending_events() &&
                live_touch_scheduler.empty() && live_button_scheduler.empty() &&
                (!physical_input || physical_input->generation.generation() == input_observed);
#else
            constexpr bool check_suspended = false;
#endif
            if (!pending_retirement && (over_budget || check_suspended)) {
                Runtime* victim = nullptr;
                std::size_t victim_bytes { };
                bool victim_segment_only { };
                std::tuple<bool, bool, bool, std::size_t> victim_rank { };
                for (const auto& runtime : runtimes) {
                    const bool cold_suspended = check_suspended &&
                        runtime->jit_cache_class == JitCodeCacheClass::Background &&
                        runtime->jit_cache_activity.suspended_retirement_due(
                            quota_now, runtime->task_suspended);
                    if (!over_budget && !cold_suspended)
                        continue;
                    const auto& candidate_process = runtime->kernel->process();
                    if (!runtime->jit_cache_reservation ||
                        !runtime->cpus->has_execution_resources() ||
                        candidate_process.exited || runtime->pending_exec ||
                        (runtime->execution_prepare_task &&
                            !runtime->execution_prepare_task->finished()) ||
                        runtime->jit_cache_activity.idle_for(quota_now) <
                            jit_quota_refresh_period ||
                        scheduler.process_runnable_count(candidate_process.pid) != 0U) {
                        continue;
                    }
                    const auto bytes = cold_suspended
                        ? runtime->cpus->jit_code_cache_bytes()
                        : jit_code_cache_governor.reclaimable_bytes(
                              *runtime->jit_cache_reservation);
                    if (bytes == 0U ||
                        std::ranges::any_of(runtime->precompile_tasks,
                            [](const auto& task) { return !task.finished(); })) {
                        continue;
                    }
                    const auto full_retirement =
                        runtime->jit_cache_activity.full_retirement_due(
                            quota_now);
                    // A suspended app cannot execute its private slab. Retire it
                    // with its indexes on the reaper, preserving shared code.
                    const auto segment_bytes = cold_suspended ? 0U :
                        runtime->cpus->reclaimable_jit_code_segment_bytes();
                    const auto segment_only = segment_bytes != 0U;
                    if (!segment_only && !full_retirement)
                        continue;
                    const auto candidate_bytes =
                        segment_only ? segment_bytes : bytes;
                    // Exhaust cold segments before retiring whole slabs. Within
                    // each group prefer tasks past their refault grace period.
                    const auto rank = std::tuple { segment_only, full_retirement,
                        runtime->task_suspended, candidate_bytes };
                    if (rank > victim_rank) {
                        victim_rank = rank;
                        victim = runtime.get();
                        victim_bytes = candidate_bytes;
                        victim_segment_only = segment_only;
                    }
                }
                if (victim) {
                    if (victim_segment_only) {
                        victim_bytes = victim->cpus->reclaim_jit_code_segment();
                    } else {
                        auto retired = victim->cpus->retire_jit_code_cache();
                        victim->jit_cache_activity.note_full_retirement(
                            quota_now);
                        if (retired) {
                            victim_bytes = retired->code_cache_used();
                            runtime_reaper.retire_jit_code_cache(
                                std::move(retired), victim_bytes);
                        }
                    }
                    victim->last_recycled_code_bytes = victim->cpus->jit_recycled_code_bytes();
                    jit_code_cache_governor.refresh_actual(
                        *victim->jit_cache_reservation,
                        victim->cpus->jit_code_cache_bytes());
                    if (victim_bytes != 0U)
                        output.line(std::string { victim_segment_only
                                ? "[jit-pressure] native-segment-retired-pid="
                                : "[jit-pressure] native-retired-pid=" } +
                            std::to_string(victim->kernel->process().pid) +
                            " native-retired-bytes=" + std::to_string(victim_bytes) +
                            " live-code-bytes=" +
                            std::to_string(jit_code_cache_governor.total_actual()) +
                            " live-code-budget-bytes=" + std::to_string(budget));
                }
            }
        }
        if (pressure_trim && quota_now >= next_pressure_trim) {
            // Re-arm even when input defers this slice.
            next_pressure_trim = quota_now + std::chrono::milliseconds { 4 };
            if (!hid_queue.has_pending_events() && live_touch_scheduler.empty() &&
                live_button_scheduler.empty() &&
                jit_artifacts->trim_resident_bytes(*pressure_trim, [&] {
                    return physical_input &&
                        physical_input->generation.generation() != input_observed;
                })) {
                output.line("[jit-pressure] writeback=throttled artifact-reclaimed-bytes=" +
                    std::to_string(pressure_trim->reclaimed) +
                    " target-resident-bytes=" + std::to_string(*pressure_trim->target));
                pressure_trim.reset();
            }
        }
        if (ran_thread) {
            guest_idle_since.reset();
        } else if (!guest_idle_since) {
            guest_idle_since = std::chrono::steady_clock::now();
#if defined(__ANDROID__) && defined(M_PURGE)
            if (native_a32 && !defer_idle_purge &&
                observed_display_submissions && display_on && (active_process || foreground.process) &&
                *guest_idle_since - std::max(last_display_submission, last_interactive_host_activity) >=
                    std::chrono::seconds { 2 }) {
                runtime_reaper.request_idle_purge(physical_input, input_observed);
            }
#endif
            // A blocked display client can resume as soon as its compositor
            // replies. Keep the bounded handoff window across short gaps in
            // input and animation, but withdraw it during sustained idle.
            constexpr auto interactive_gap = std::chrono::nanoseconds {
                3 * iokit_abi::display_vsync::period_absolute_time };
            if (execution_scope && *guest_idle_since -
                    std::max(last_display_submission, last_interactive_host_activity) >=
                    interactive_gap)
                execution_scope->on_idle();
        }
        if (ran_thread && profile_background_warming_enabled && !interaction_throttle_active) {
            const auto now = std::chrono::steady_clock::now();
            std::optional<HostResourceController::Clock::time_point>
                host_compile_deadline = next_host_control_deadline();
            if (realtime_pacer) {
                const auto display_deadline =
                    initial_runtime->kernel->next_display_vsync_deadline();
                if (display_deadline) {
                    const auto host_display_deadline =
                        realtime_pacer->host_deadline_for(*display_deadline);
                    if (!host_compile_deadline ||
                        host_display_deadline < *host_compile_deadline) {
                        host_compile_deadline = host_display_deadline;
                    }
                }
            }
            host_resources.set_next_deadline(host_compile_deadline);
            JitWorkObservation observation;
            observation.memory_pressure = jit_cache_pressure;
            observation.realtime_work_pending =
                display_callback_work_active || input_preferred_thread;
            observation.display_started = observed_display_submissions != 0U;
            if (now >= last_display_submission)
                observation.display_quiet_for = now - last_display_submission;
            if (host_compile_deadline) {
                observation.deadline_remaining =
                    *host_compile_deadline > now
                        ? std::chrono::duration_cast<std::chrono::nanoseconds>(
                              *host_compile_deadline - now)
                        : std::chrono::nanoseconds::zero();
            }
            if (now >= last_interactive_host_activity) {
                observation.interaction_quiet_for =
                    now - last_interactive_host_activity;
            }
            observation.block_compile_p95_nanoseconds =
                performance_counters().jit_block_compile_p95_nanoseconds();
            observation.block_compile_p99_nanoseconds =
                performance_counters().jit_block_compile_p99_nanoseconds();
            // Guest-busy admission is intentionally role-only. Generic
            // prediction and portable persistence remain idle-bound.
            schedule_jit_profile_work(
                observation, host_compile_deadline, false);
        }
        serial_phase.checkpoint(PerfLatencyKind::Count);
        if (!ran_thread) {
            if (gdb_server && gdb_server->poll_interrupt()) {
                const auto stopped_thread =
                    debug_target.current_thread().value_or(
                        GdbThreadId { 1, 1 });
                auto request = gdb_server->command_loop(
                    debug_target, stopped_thread, gdb_signal::interrupt, true);
                if (request.kind == GdbResumeKind::Detach) {
                    debug_target.remove_all_breakpoints();
                    gdb_server->detach();
                    gdb_server.reset();
                    debug_request.reset();
                    for (auto& runtime : runtimes) {
                        for (std::size_t processor = 0;
                            processor < runtime->cpus->size(); ++processor) {
                            runtime->cpus->cpu(processor)
                                .set_debug_breakpoints_enabled(false);
                        }
                    }
                } else if (request.kind == GdbResumeKind::Kill) {
                    hard_stop = true;
                } else {
                    debug_request = request;
                }
                continue;
            }
            // Sample live execution pools at most 20 Hz. Lifecycle transitions
            // and final retirement take immediate snapshots so short-lived
            // runtimes are still represented without turning the idle loop into
            // a queue probe.
            observe_runtime_jit_memory_if_due();
            std::optional<std::uint64_t> next_deadline;
            const auto shared_timer_deadline =
                initial_runtime->kernel->shared_timer_deadline_snapshot();
            for (const auto& runtime : runtimes) {
                const auto process_id = runtime->kernel->process().pid;
                // An exited Runtime may remain here while asynchronous image
                // work drains. Its timers no longer have Guest-visible
                // lifetime, so retire the keyed cache entry immediately rather
                // than letting a past deadline spin the host loop.
                if (runtime->kernel->process().exited) {
                    guest_deadlines.erase(process_id);
                    continue;
                }
                const auto deadline =
                    runtime->kernel->timer_deadline_snapshot(
                        shared_timer_deadline);
                if (!runtime->timer_deadline_observed ||
                    runtime->timer_deadline_generation != deadline.generation) {
                    if (deadline.deadline) {
                        guest_deadlines.upsert(process_id, *deadline.deadline);
                    } else {
                        guest_deadlines.erase(process_id);
                    }
                    runtime->timer_deadline_generation = deadline.generation;
                    runtime->timer_deadline_observed = true;
                }
            }
            // Device publications invalidate the whole batch before sleeping.
            if (initial_runtime->kernel->shared_timer_deadline_snapshot()
                    .generation != shared_timer_deadline.generation)
                continue;
            next_deadline = guest_deadlines.next_deadline();
            const auto next_host_deadline = next_host_control_deadline();
            std::optional<HostResourceController::Clock::time_point>
                host_compile_deadline;
            if (realtime_pacer && next_deadline) {
                const auto delay = realtime_pacer->delay_until(*next_deadline);
                if (delay > std::chrono::nanoseconds::zero()) {
                    host_compile_deadline =
                        realtime_pacer->host_deadline_for(*next_deadline);
                }
            }
            if (next_host_deadline &&
                (!host_compile_deadline ||
                    *next_host_deadline < *host_compile_deadline)) {
                host_compile_deadline = *next_host_deadline;
            }
            // Host maintenance remains deadline-aware even when profile warming
            // is disabled. The profile branch may submit optional compile work,
            // but it must not own publication of the deadline used by the
            // controller.
            host_resources.set_next_deadline(host_compile_deadline);
            const auto schedule_artifact_compaction = [&]() {
                const auto now = std::chrono::steady_clock::now();
                const auto input_deadline_pending =
                    (touch_replay &&
                        touch_replay->next_deadline().has_value()) ||
                    live_button_scheduler.next_deadline().has_value() ||
                    live_touch_scheduler.next_deadline().has_value();
                const ArtifactCompactionAdmissionSnapshot admission_snapshot {
                    now, scheduler.runnable_count(), input_deadline_pending,
                    host_compile_deadline &&
                        *host_compile_deadline <=
                            now + artifact_compaction_deadline_reserve,
                    host_memory_is_pressured(latest_host_memory_budget),
                    host_resources.accepting_work()
                };
                if (artifact_compaction_task) {
                    if (!artifact_compaction_task->finished()) {
                        if (artifact_compaction_admission.observe(
                                admission_snapshot, true) ==
                            ArtifactCompactionAdmissionDecision::CancelActive) {
                            if (!artifact_compaction_task->cancelled()) {
                                const auto requested = steady_nanoseconds();
                                if (artifact_compaction_record &&
                                    artifact_compaction_record
                                        ->request_cancellation(requested)) {
                                    artifact_compaction_task->cancel();
                                    artifact_compaction_admission
                                        .note_cancellation_request(now);
                                    artifact_compaction_telemetry
                                        .cancellation_requests.fetch_add(
                                            1U, std::memory_order_relaxed);
                                }
                            }
                            host_resources.wake();
                        }
                        return;
                    }
                    if (artifact_compaction_record &&
                        artifact_compaction_record->state() ==
                            ArtifactCompactionTaskState::Queued &&
                        artifact_compaction_task->cancelled()) {
                        const auto terminal_time = steady_nanoseconds();
                        if (artifact_compaction_record->publish_terminal(
                                ArtifactCompactionTaskState::
                                    CancelledBeforeStart,
                                terminal_time)) {
                            observe_compaction_terminal(
                                *artifact_compaction_record,
                                ArtifactCompactionTaskState::
                                    CancelledBeforeStart,
                                terminal_time, terminal_time, 0U, 0U, 0U, 0U,
                                0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U);
                        }
                    }
                    artifact_compaction_task.reset();
                    artifact_compaction_record.reset();
                    artifact_compaction_admission.note_task_terminal(now);
                }
                if (artifact_compaction_admission.observe(
                        admission_snapshot, false) !=
                        ArtifactCompactionAdmissionDecision::Eligible ||
                    !artifact_compaction_admission.store_probe_due(now)) {
                    return;
                }
                if (!jit_artifacts->compaction_needed()) {
                    artifact_compaction_admission.note_store_probe_miss(now);
                    return;
                }
                const auto task_id =
                    artifact_compaction_telemetry.next_task_id.fetch_add(
                        1U, std::memory_order_relaxed);
                const auto task_record =
                    std::make_shared<ArtifactCompactionTaskRecord>(
                        task_id, steady_nanoseconds());
                artifact_compaction_telemetry.admitted.fetch_add(
                    1U, std::memory_order_relaxed);
                artifact_compaction_telemetry.outstanding.fetch_add(
                    1U, std::memory_order_relaxed);
                const auto task = host_resources.submit_cancellable(
                    HostWorkKind::ArtifactCompaction, host_compile_deadline,
                    [jit_artifacts, &observe_compaction_execution,
                        &observe_compaction_terminal, &steady_nanoseconds,
                        task_record](const HostWorkToken& token) {
                        const auto started = std::chrono::steady_clock::now();
                        const auto started_nanoseconds = steady_nanoseconds();
                        if (!task_record->mark_running(started_nanoseconds))
                            return;
                        const auto result = jit_artifacts->compact_with_result(
                            [&token] { return token.cancelled(); });
                        const auto elapsed = static_cast<std::uint64_t>(
                            std::chrono::duration_cast<
                                std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count());
                        observe_compaction_execution(elapsed);
                        const auto terminal_time = steady_nanoseconds();
                        const auto terminal =
                            result.cancelled
                                ? ArtifactCompactionTaskState::
                                      CancelledInProgress
                                : (result.completed
                                          ? ArtifactCompactionTaskState::
                                                Completed
                                          : ArtifactCompactionTaskState::
                                                Failed);
                        if (task_record->publish_terminal(
                                terminal, terminal_time)) {
                            const auto cancellation_observed =
                                result.first_cancellation_observed_nanoseconds !=
                                        0U
                                    ? result
                                          .first_cancellation_observed_nanoseconds
                                    : terminal_time;
                            observe_compaction_terminal(*task_record, terminal,
                                terminal_time, cancellation_observed,
                                result.bytes_before_cancel,
                                result.records_before_cancel,
                                result.temporary_cleanup_attempts,
                                result.temporary_cleanup_successes,
                                result.temporary_cleanup_failures,
                                result.temporary_residues,
                                result.lock_wait_nanoseconds,
                                result.snapshot_nanoseconds,
                                result.save_nanoseconds,
                                result.cleanup_nanoseconds,
                                result.rename_nanoseconds,
                                result.return_nanoseconds);
                        }
                    },
                    artifact_compaction_deadline_reserve);
                if (task) {
                    artifact_compaction_admission.note_task_admitted();
                    artifact_compaction_task = task;
                    artifact_compaction_record = task_record;
                } else {
                    artifact_compaction_telemetry.admitted.fetch_sub(
                        1U, std::memory_order_relaxed);
                    artifact_compaction_telemetry.outstanding.fetch_sub(
                        1U, std::memory_order_relaxed);
                    artifact_compaction_admission.note_submission_rejected(now);
                    artifact_compaction_telemetry.rejected.fetch_add(
                        1U, std::memory_order_relaxed);
                }
            };
            if (profile_background_warming_enabled && !interaction_throttle_active) {
                const auto now = std::chrono::steady_clock::now();
                JitWorkObservation observation;
                observation.memory_pressure = jit_cache_pressure;
                observation.realtime_work_pending =
                    display_callback_work_active || input_preferred_thread;
                observation.display_started =
                    observed_display_submissions != 0U;
                if (now >= last_display_submission) {
                    observation.display_quiet_for =
                        now - last_display_submission;
                }
                if (guest_idle_since && now >= *guest_idle_since) {
                    observation.guest_idle_for = now - *guest_idle_since;
                }
                if (now >= last_interactive_host_activity) {
                    observation.interaction_quiet_for =
                        now - last_interactive_host_activity;
                }
                if (realtime_pacer) {
                    auto available = std::chrono::nanoseconds::max();
                    if (next_deadline) {
                        available = realtime_pacer->delay_until(*next_deadline);
                    }
                    available = realtime_pacer->limit_delay(
                        available, next_host_control_deadline());
                    if (available != std::chrono::nanoseconds::max()) {
                        observation.deadline_remaining = available;
                    }
                }
                observation.block_compile_p95_nanoseconds =
                    performance_counters().jit_block_compile_p95_nanoseconds();
                observation.block_compile_p99_nanoseconds =
                    performance_counters().jit_block_compile_p99_nanoseconds();
                schedule_jit_profile_work(
                    observation, host_compile_deadline, true);
            }
            // Artifact maintenance is independent of profile warming.
            if (jit_artifacts)
                schedule_artifact_compaction();
            if (next_deadline) {
                if (realtime_pacer) {
                    const auto guest_ahead_delay =
                        realtime_pacer->delay_until(*next_deadline);
                    if (guest_ahead_delay <= std::chrono::nanoseconds::zero()) {
                        if (!observed_guest_timer_deadline ||
                            *observed_guest_timer_deadline != *next_deadline) {
                            const auto allowed =
                                realtime_pacer->allowed_device_monotonic_time();
                            if (allowed > *next_deadline) {
                                const auto overshoot = allowed - *next_deadline;
                                ++guest_timer_overshoot_samples;
                                guest_timer_overshoot_total_nanoseconds =
                                    overshoot >
                                            std::numeric_limits<
                                                std::uint64_t>::max() -
                                                guest_timer_overshoot_total_nanoseconds
                                        ? std::numeric_limits<
                                              std::uint64_t>::max()
                                        : guest_timer_overshoot_total_nanoseconds +
                                              overshoot;
                                guest_timer_overshoot_max_nanoseconds =
                                    std::max(
                                        guest_timer_overshoot_max_nanoseconds,
                                        overshoot);
                            }
                            observed_guest_timer_deadline = *next_deadline;
                        }
                    } else {
                        observed_guest_timer_deadline.reset();
                    }
                    if (guest_ahead_delay > std::chrono::nanoseconds::zero()) {
                        const auto sleep_delay = realtime_pacer->limit_delay(
                            guest_ahead_delay, next_host_control_deadline());
                        if (sleep_delay > std::chrono::nanoseconds::zero()) {
                            wait_for_host_activity(sleep_delay, true);
                        }
                        // Keep guest-time advancement gated by the raw pacing
                        // result. A clipped host sleep only makes input polling
                        // responsive.
                        continue;
                    }
                }
                initial_runtime->kernel->advance_absolute_time(*next_deadline);
                service_sibling_devices_if_due(*next_deadline);
                continue;
            }
            constexpr auto touch_replay_quiet_period =
                std::chrono::seconds { 2 };
            if (bounded_execution && touch_replay &&
                !touch_replay->settled(touch_replay_quiet_period)) {
                // A finite headless run must not terminate during a guest idle
                // window while host-time UI automation still has events
                // scheduled or the guest is draining the final event. Keep the
                // same low-overhead idle behavior as the unbounded interactive
                // loop.
                auto replay_deadline = touch_replay->next_deadline();
                if (!replay_deadline) {
                    replay_deadline = touch_replay->settled_deadline(
                        touch_replay_quiet_period);
                }
                if (replay_deadline) {
                    const auto now = std::chrono::steady_clock::now();
                    wait_for_host_activity(
                        *replay_deadline > now
                            ? std::chrono::duration_cast<
                                  std::chrono::nanoseconds>(
                                  *replay_deadline - now)
                            : std::chrono::nanoseconds::zero());
                }
                continue;
            }
            if (bounded_execution) {
                // A host-backed syscall/HLE can be the last runnable thread.
                // Finish its existing wait protocol before declaring the
                // finite guest run idle; do not invent instruction ticks.
                const auto host_call_pending =
                    std::ranges::any_of(runtimes, [](const auto& runtime) {
                        if (runtime->kernel->process().exited)
                            return false;
                        for (std::size_t slot = 0;
                            slot < runtime->allocated.size(); ++slot)
                            if (runtime->allocated[slot] &&
                                runtime->kernel->thread_wait_uninterruptible(
                                    slot))
                                return true;
                        return false;
                    });
                if (!host_call_pending)
                    break;
            }
            // An interactive emulator remains alive while every guest thread
            // is blocked: wait for the next automation deadline or control
            // input. Standalone window sessions block on host events; GDB
            // and mixed control sessions retain the bounded compatibility
            // fallback.
            auto delay = std::chrono::nanoseconds::max();
            if (const auto deadline = next_host_control_deadline()) {
                const auto now = std::chrono::steady_clock::now();
                if (*deadline > now) {
                    delay =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            *deadline - now);
                } else {
                    delay = std::chrono::nanoseconds::zero();
                }
            } else if ((!live_control || live_control->closed()) &&
                       (display_presenter || gdb_server)) {
                delay = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    host_event_poll_fallback);
            }
            if (realtime_pacer)
                delay = realtime_pacer->limit_delay(
                    delay, next_host_control_deadline());
            wait_for_host_activity(delay, true);
        }
    }
    cancel_idle_purge();
    drain_all_and_commit();
    });
    snapshots.cancel();
    output.line(
        "[display-attribution] vsync-pulses=" +
        std::to_string(initial_runtime->kernel->display_vsync_pulse_count()) +
        " content-revision=" +
        std::to_string(initial_runtime->kernel->display_content_revision()) +
        " submitted-frames=" +
        std::to_string(initial_runtime->kernel->display_submitted_frames()) +
        " stability-active=" +
        (transition_attribution.internal_stability_active.load(
             std::memory_order_relaxed)
                ? "1"
                : "0") +
        " active-transition-id=" +
        std::to_string(transition_attribution.active_transition_id) +
        " stability-observations=" +
        std::to_string(transition_attribution.stability_observation_count) +
        " stability-resets=" +
        std::to_string(transition_attribution.stability_content_reset_count) +
        " stability-baseline-vsync=" +
        std::to_string(transition_attribution.stability_baseline_vsync_pulses) +
        " stability-baseline-display-time=" +
        std::to_string(transition_attribution.stability_baseline_display_time) +
        " stability-last-vsync=" +
        std::to_string(
            transition_attribution.stability_last_observed_vsync_pulses) +
        " stability-last-content=" +
        std::to_string(
            transition_attribution.stability_last_observed_content_revision));
    diagnostics.stopped(stopped_pid, stopped_cpu, consumed_ticks, stopped_result);
    if (native_a32)
        native_process_runtime.report();
    if (baseband_capture_stream) {
        baseband_capture_stream->flush();
        if (!*baseband_capture_stream) {
            throw std::runtime_error {
                "cannot flush baseband capture output: " + *baseband_output_path
            };
        }
        output.line("[baseband] capture output=" + *baseband_output_path +
                    " bytes=" + std::to_string(baseband_capture_bytes));
    }
    const auto report_performance = options.report_performance;
    if (display_presenter)
        display_presenter->flush_presentation();
    PerformanceSnapshot stopped_guest;
    FilePageCacheStats file_cache_stats;
    std::uint64_t file_page_cache_bytes { };
    // Guest and display pacing have stopped, so the last interactive deadline
    // is no longer meaningful. Let already-admitted bounded host work drain
    // instead of leaving it permanently ineligible behind a stale deadline.
    host_resources.set_next_deadline(std::nullopt);
    host_resources.wait_idle();
    if (catalog_maintenance) {
        catalog_maintenance->poll(*initial_runtime->kernel, true, CatalogMaintenance::PollMode::Drain);
        catalog_maintenance->publish_stable(*initial_runtime->kernel);
    }
    host_resources.wait_idle();
    report_tiered_statistics();
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
    if (immutable_code_cache) {
        const auto& slab = *immutable_code_cache->slab;
        std::fprintf(stderr,
            "[jit-immutable-slab] used-bytes=%zu hits=%llu imports=%llu sealed=%u"
            " domain-verified=%llu domain-retry=%llu domain-rejected=%llu"
            " cert-failed=%llu excluded-pages-marked=%llu active-revoked=%llu excluded-already=%llu\n",
            static_cast<std::size_t>(slab.code_cache_used()),
            static_cast<unsigned long long>(slab.immutable_hit_count()),
            static_cast<unsigned long long>(slab.immutable_import_count()),
            static_cast<unsigned>(slab.immutable_sealed()),
            static_cast<unsigned long long>(immutable_code_cache->domain_verified_count.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(immutable_code_cache->domain_retry_count.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(immutable_code_cache->domain_rejected_count.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(immutable_code_cache->cert_failed_count.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(immutable_code_cache->excluded_pages_marked.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(immutable_code_cache->active_revoked_count.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(immutable_code_cache->excluded_already_count.load(std::memory_order_relaxed)));
    }
#endif
    if (artifact_compaction_task && artifact_compaction_record &&
        artifact_compaction_record->state() ==
            ArtifactCompactionTaskState::Queued &&
        artifact_compaction_task->cancelled()) {
        const auto terminal_time = steady_nanoseconds();
        if (artifact_compaction_record->publish_terminal(
                ArtifactCompactionTaskState::CancelledBeforeStart,
                terminal_time)) {
            observe_compaction_terminal(*artifact_compaction_record,
                ArtifactCompactionTaskState::CancelledBeforeStart,
                terminal_time, terminal_time, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U,
                0U, 0U, 0U, 0U);
        }
    }
    artifact_compaction_task.reset();
    artifact_compaction_record.reset();
    const auto compaction_terminal_count =
        artifact_compaction_telemetry.completed.load(
            std::memory_order_relaxed) +
        artifact_compaction_telemetry.cancelled_before_start.load(
            std::memory_order_relaxed) +
        artifact_compaction_telemetry.cancelled_in_progress.load(
            std::memory_order_relaxed) +
        artifact_compaction_telemetry.failures.load(std::memory_order_relaxed);
    const auto compaction_admitted =
        artifact_compaction_telemetry.admitted.load(std::memory_order_relaxed);
    const auto compaction_outstanding =
        artifact_compaction_telemetry.outstanding.load(
            std::memory_order_relaxed);
    if (compaction_admitted != compaction_terminal_count ||
        compaction_outstanding != 0U) {
        throw std::runtime_error {
            "artifact compaction terminal accounting invariant failed"
        };
    }
    if (report_performance) {
        stopped_guest = performance_counters().snapshot();
        file_cache_stats = initial_runtime->memory->file_page_cache_stats();
        file_page_cache_bytes =
            static_cast<std::uint64_t>(
                initial_runtime->memory->cached_file_page_count()) *
            AddressSpace::page_size;
    }
    if (catalog_maintenance)
        catalog_maintenance->report_watch_stats();
    output.line(
        "[host-maintenance] artifact-compaction-admitted=" +
        std::to_string(artifact_compaction_telemetry.admitted.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-rejected=" +
        std::to_string(artifact_compaction_telemetry.rejected.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-cancel-requests=" +
        std::to_string(artifact_compaction_telemetry.cancellation_requests.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-cancelled=" +
        std::to_string(
            artifact_compaction_telemetry.cancelled_before_start.load(
                std::memory_order_relaxed) +
            artifact_compaction_telemetry.cancelled_in_progress.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-cancelled-before-start=" +
        std::to_string(
            artifact_compaction_telemetry.cancelled_before_start.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-cancelled-in-progress=" +
        std::to_string(artifact_compaction_telemetry.cancelled_in_progress.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-completed=" +
        std::to_string(artifact_compaction_telemetry.completed.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-failures=" +
        std::to_string(artifact_compaction_telemetry.failures.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-outstanding=" +
        std::to_string(artifact_compaction_telemetry.outstanding.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-terminal-conserved=" +
        std::to_string(compaction_admitted == compaction_terminal_count &&
                               compaction_outstanding == 0U
                           ? 1U
                           : 0U) +
        " artifact-compaction-worker-execution-count=" +
        std::to_string(
            artifact_compaction_telemetry.worker_execution_count.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-worker-execution-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.worker_execution_total_nanoseconds
                .load(std::memory_order_relaxed)) +
        " artifact-compaction-worker-execution-max-ns=" +
        std::to_string(
            artifact_compaction_telemetry.worker_execution_max_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-lifecycle-count=" +
        std::to_string(artifact_compaction_telemetry.lifecycle_count.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-lifecycle-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.lifecycle_total_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-lifecycle-max-ns=" +
        std::to_string(
            artifact_compaction_telemetry.lifecycle_max_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-lifecycle-p95-ns=" +
        std::to_string(
            timing_p95(&ArtifactCompactionTelemetry::lifecycle_samples)) +
        " artifact-compaction-cancel-observed-count=" +
        std::to_string(
            artifact_compaction_telemetry.cancellation_observed_count.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-cancel-request-to-observed-ns=" +
        std::to_string(artifact_compaction_telemetry
                .cancellation_request_to_observed_nanoseconds.load(
                    std::memory_order_relaxed)) +
        " artifact-compaction-cancel-request-to-observed-max-ns=" +
        std::to_string(artifact_compaction_telemetry
                .cancellation_request_to_observed_max_nanoseconds.load(
                    std::memory_order_relaxed)) +
        " artifact-compaction-cancel-request-to-observed-p95-ns=" +
        std::to_string(timing_p95(&ArtifactCompactionTelemetry::
                cancellation_request_to_observed_samples)) +
        " artifact-compaction-bytes-before-cancel=" +
        std::to_string(artifact_compaction_telemetry.bytes_before_cancel.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-records-before-cancel=" +
        std::to_string(artifact_compaction_telemetry.records_before_cancel.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-temporary-cleanup-attempted=" +
        std::to_string(
            artifact_compaction_telemetry.temporary_cleanup_attempted.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-temporary-cleanup-succeeded=" +
        std::to_string(
            artifact_compaction_telemetry.temporary_cleanup_succeeded.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-temporary-cleanup-failed=" +
        std::to_string(
            artifact_compaction_telemetry.temporary_cleanup_failed.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-temporary-residue-found=" +
        std::to_string(
            artifact_compaction_telemetry.temporary_residue_found.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-lock-wait-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.lock_wait_total_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-lock-wait-max-ns=" +
        std::to_string(
            artifact_compaction_telemetry.lock_wait_max_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-lock-wait-p95-ns=" +
        std::to_string(
            timing_p95(&ArtifactCompactionTelemetry::lock_wait_samples)) +
        " artifact-compaction-snapshot-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.snapshot_total_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-snapshot-max-ns=" +
        std::to_string(
            artifact_compaction_telemetry.snapshot_max_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-snapshot-p95-ns=" +
        std::to_string(
            timing_p95(&ArtifactCompactionTelemetry::snapshot_samples)) +
        " artifact-compaction-save-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.save_total_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-save-max-ns=" +
        std::to_string(artifact_compaction_telemetry.save_max_nanoseconds.load(
            std::memory_order_relaxed)) +
        " artifact-compaction-save-p95-ns=" +
        std::to_string(timing_p95(&ArtifactCompactionTelemetry::save_samples)) +
        " artifact-compaction-cleanup-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.cleanup_total_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-cleanup-max-ns=" +
        std::to_string(
            artifact_compaction_telemetry.cleanup_max_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-cleanup-p95-ns=" +
        std::to_string(
            timing_p95(&ArtifactCompactionTelemetry::cleanup_samples)) +
        " artifact-compaction-rename-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.rename_total_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-rename-max-ns=" +
        std::to_string(
            artifact_compaction_telemetry.rename_max_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-rename-p95-ns=" +
        std::to_string(
            timing_p95(&ArtifactCompactionTelemetry::rename_samples)) +
        " artifact-compaction-return-total-ns=" +
        std::to_string(
            artifact_compaction_telemetry.return_total_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-return-max-ns=" +
        std::to_string(
            artifact_compaction_telemetry.return_max_nanoseconds.load(
                std::memory_order_relaxed)) +
        " artifact-compaction-return-p95-ns=" +
        std::to_string(
            timing_p95(&ArtifactCompactionTelemetry::return_samples)) +
        " controller-rejected=" + std::to_string(host_resources.rejected()) +
        " controller-completed=" + std::to_string(host_resources.completed()));
    output.line("[host-timing] guest-timer-overshoot-samples=" +
                std::to_string(guest_timer_overshoot_samples) +
                " guest-timer-overshoot-total-ns=" +
                std::to_string(guest_timer_overshoot_total_nanoseconds) +
                " guest-timer-overshoot-max-ns=" +
                std::to_string(guest_timer_overshoot_max_nanoseconds));
    output.line(
        "[precompile] loader=" + std::to_string(precompile_tasks_by_phase[0]) +
        "/" +
        std::to_string(
            precompile_blocks_by_phase[0].load(std::memory_order_relaxed)) +
        " system-ui=" + std::to_string(precompile_tasks_by_phase[1]) + "/" +
        std::to_string(
            precompile_blocks_by_phase[1].load(std::memory_order_relaxed)) +
        " startup-service=" + std::to_string(precompile_tasks_by_phase[2]) +
        "/" +
        std::to_string(
            precompile_blocks_by_phase[2].load(std::memory_order_relaxed)) +
        " foreground-application=" +
        std::to_string(precompile_tasks_by_phase[3]) + "/" +
        std::to_string(
            precompile_blocks_by_phase[3].load(std::memory_order_relaxed)) +
        " remaining=" + std::to_string(precompile_tasks_by_phase[4]) + "/" +
        std::to_string(
            precompile_blocks_by_phase[4].load(std::memory_order_relaxed)) +
        " native=" + std::to_string(precompile_tasks_by_target[0]) + "/" +
        std::to_string(
            precompile_blocks_by_target[0].load(std::memory_order_relaxed)) +
        " portable-ir=" + std::to_string(precompile_tasks_by_target[1]) + "/" +
        std::to_string(
            precompile_blocks_by_target[1].load(std::memory_order_relaxed)));
    output.line(
        "[precompile-outcomes] elapsed-ns=" +
        std::to_string(precompile_outcomes.elapsed_nanoseconds.load(
            std::memory_order_relaxed)) +
        " attempted=" +
        std::to_string(
            precompile_outcomes.attempted.load(std::memory_order_relaxed)) +
        " native-compiled=" +
        std::to_string(precompile_outcomes.native_compiled.load(
            std::memory_order_relaxed)) +
        " portable-generated=" +
        std::to_string(precompile_outcomes.portable_generated.load(
            std::memory_order_relaxed)) +
        " portable-artifact-hits=" +
        std::to_string(precompile_outcomes.portable_artifact_hits.load(
            std::memory_order_relaxed)) +
        " artifact-imported=" +
        std::to_string(precompile_outcomes.artifact_imported.load(
            std::memory_order_relaxed)) +
        " artifact-probe-hits=" +
        std::to_string(precompile_outcomes.artifact_probe_hits.load(
            std::memory_order_relaxed)) +
        " shared-slab-hits=" +
        std::to_string(precompile_outcomes.shared_slab_hits.load(
            std::memory_order_relaxed)) +
        " deferred=" +
        std::to_string(
            precompile_outcomes.deferred.load(std::memory_order_relaxed)) +
        " unstable=" +
        std::to_string(
            precompile_outcomes.unstable.load(std::memory_order_relaxed)) +
        " cache-full=" +
        std::to_string(
            precompile_outcomes.cache_full.load(std::memory_order_relaxed)) +
        " failed=" +
        std::to_string(
            precompile_outcomes.failed.load(std::memory_order_relaxed)) +
        " cancelled=" +
        std::to_string(
            precompile_outcomes.cancelled.load(std::memory_order_relaxed)) +
        " deadline-stops=" +
        std::to_string(precompile_outcomes.deadline_stops.load(
            std::memory_order_relaxed)));
    const auto schedule_skip = [&precompile_schedule_skips](
                                   PrecompileScheduleSkip reason) {
        return std::to_string(
            precompile_schedule_skips[static_cast<std::size_t>(reason)]);
    };
    output.line(
        "[precompile-schedule] no-runtime=" +
        schedule_skip(PrecompileScheduleSkip::NoRuntime) +
        " task-busy=" + schedule_skip(PrecompileScheduleSkip::TaskBusy) +
        " no-phase=" + schedule_skip(PrecompileScheduleSkip::NoPhase) +
        " memory-pressure=" +
        schedule_skip(PrecompileScheduleSkip::MemoryPressure) +
        " display-quiet=" +
        schedule_skip(PrecompileScheduleSkip::DisplayQuiet) +
        " guest-not-idle=" +
        schedule_skip(PrecompileScheduleSkip::GuestNotIdle) +
        " deadline-reserve=" +
        schedule_skip(PrecompileScheduleSkip::DeadlineReserve) +
        " zero-budget=" + schedule_skip(PrecompileScheduleSkip::ZeroBudget) +
        " host-rejected=" +
        schedule_skip(PrecompileScheduleSkip::HostRejected));
    if (catalog_maintenance)
        catalog_maintenance->report_refresh_stats();
    if (session_catalog && session_catalog->available()) {
        output.line("[catalog] mapped-executable-ranges=" +
                    std::to_string(catalog_mapped_executable_ranges) +
                    " mapped-entry-hints=" +
                    std::to_string(catalog_mapped_entry_hints));
        output.line("[catalog] mapped-entry-phases=loader:" +
                    std::to_string(catalog_mapped_entry_hints_by_phase[0]) +
                    ",system-ui:" +
                    std::to_string(catalog_mapped_entry_hints_by_phase[1]) +
                    ",startup-service:" +
                    std::to_string(catalog_mapped_entry_hints_by_phase[2]) +
                    ",foreground-application:" +
                    std::to_string(catalog_mapped_entry_hints_by_phase[3]) +
                    ",remaining:" +
                    std::to_string(catalog_mapped_entry_hints_by_phase[4]));
    }
    if (session_catalog)
        session_catalog->save();
    if (runtime_jit_memory) {
        observe_all_runtime_jit_memory();
        concurrent_live_current_at_stop =
            runtime_jit_memory->concurrent_live_current;
    }
    for (auto& runtime : runtimes) {
        account_runtime_jit_memory(*runtime, true);
        runtime_index.erase(*runtime);
    }
    runtime_reaper.finish(std::move(runtimes));
    if (report_performance) {
        const auto& reclamation = runtime_reaper.statistics();
        output.line("[perf-reclamation] runtimes=" +
            std::to_string(reclamation.runtimes) + " mappings=" +
            std::to_string(reclamation.mappings) + " synchronous-clears=" +
            std::to_string(reclamation.synchronous_clears) + " peak-runtimes=" +
            std::to_string(reclamation.peak_runtimes) + " drain-ns=" +
            std::to_string(reclamation.drain_nanoseconds));
    }
    persist_session_device_state(rootfs, configured_device_state, output);
    if (report_performance) {
        // Make the reported disk footprint include artifacts generated during
        // the run. The store still performs the same atomic save again at
        // destruction.
        if (jit_artifacts)
            static_cast<void>(jit_artifacts->save());
        if (profile_saving_enabled && translation_profiles) {
            translation_profiles->save();
        }
        const auto artifact_stats = jit_artifacts
            ? jit_artifacts->stats() : JitArtifactStoreStats { };
        output.line(
            "[perf-artifact] lookup=" + std::to_string(artifact_stats.lookups) +
            " memory-hit=" + std::to_string(artifact_stats.memory_hits) +
            " disk-hit=" + std::to_string(artifact_stats.disk_hits) +
            " disk-hit-fingerprints=" +
            disk_hit_fingerprint_text(artifact_stats) +
            " lookup-memory-published=" +
            std::to_string(artifact_stats.memory_published_lookups) +
            " lookup-native-pack=" +
            std::to_string(artifact_stats.native_pack_lookups) +
            " lookup-disk-demand=" +
            std::to_string(artifact_stats.disk_demand_lookups) +
            " lookup-disk-prefetched=" +
            std::to_string(artifact_stats.disk_prefetched_lookups) +
            " validation-successes=" +
            std::to_string(artifact_stats.validation_successes) + " staged=" +
            std::to_string(artifact_stats.staged) + " native-imported=" +
            std::to_string(artifact_stats.native_imported) +
            " already-present=" +
            std::to_string(artifact_stats.already_present) +
            " demand-native-emitted=" +
            std::to_string(artifact_stats.demand_native_emitted) +
            " demand-emit-failed=" +
            std::to_string(artifact_stats.demand_emit_failed) +
            " demand-consumed=" +
            std::to_string(artifact_stats.demand_consumed) +
            " staged-unused=" + std::to_string(artifact_stats.staged_unused) +
            " duplicate-consumptions=" +
            std::to_string(artifact_stats.duplicate_consumptions) +
            " unique-stage-attempt=" +
            std::to_string(artifact_stats.unique_stage_attempts) +
            " negative-probe-hit=" +
            std::to_string(artifact_stats.negative_probe_hits) +
            " generation-retry=" +
            std::to_string(artifact_stats.generation_retries) +
            " transient-retry=" +
            std::to_string(artifact_stats.transient_retries) +
            " probe-fingerprint-hit=" +
            std::to_string(artifact_stats.probe_fingerprint_hits) +
            " probe-fingerprint-collision=" +
            std::to_string(artifact_stats.probe_fingerprint_collisions) +
            " probe-evictions=" +
            std::to_string(artifact_stats.probe_evictions) + " probe-entries=" +
            std::to_string(artifact_stats.probe_table_entries) +
            " probe-peak-entries=" +
            std::to_string(artifact_stats.probe_table_peak_entries) +
            " disk-retry=" + std::to_string(artifact_stats.disk_read_retries) +
            " disk-wait=" + std::to_string(artifact_stats.disk_read_waits) +
            " miss=" + std::to_string(artifact_stats.misses) +
            " publish=" + std::to_string(artifact_stats.publish_calls) +
            " dedup=" + std::to_string(artifact_stats.deduplicated_publishes) +
            " disk-indexed=" +
            std::to_string(artifact_stats.disk_records_indexed) +
            " index-bytes=" + std::to_string(artifact_stats.index_bytes) +
            " hotset-candidates=" +
            std::to_string(artifact_stats.hotset_candidates) +
            " hotset-selected=" +
            std::to_string(artifact_stats.hotset_selected) +
            " hotset-skipped-byte-limit=" +
            std::to_string(artifact_stats.hotset_skipped_byte_limit) +
            " startup-prefetch=" +
            std::to_string(artifact_stats.startup_payloads_prefetched) +
            " startup-prefetch-bytes=" +
            std::to_string(artifact_stats.startup_prefetch_bytes) +
            " prefetched-useful=" +
            std::to_string(artifact_stats.prefetched_useful) +
            " prefetched-unused=" +
            std::to_string(artifact_stats.prefetched_unused) +
            " saved-translation-ns=" +
            std::to_string(artifact_stats.saved_translation_nanoseconds) +
            " load-cost-ns=" +
            std::to_string(artifact_stats.load_cost_nanoseconds) +
            " net-benefit-ns=" +
            std::to_string(artifact_stats.net_benefit_nanoseconds) +
            " demand-payload-loads=" +
            std::to_string(artifact_stats.demand_payload_disk_loads) +
            " background-prepare-requests=" +
            std::to_string(artifact_stats.background_prepare_requests) +
            " background-prepare-deduplicated=" +
            std::to_string(artifact_stats.background_prepare_deduplicated) +
            " background-prepare-rejected=" +
            std::to_string(artifact_stats.background_prepare_rejected) +
            " background-prepare-completed=" +
            std::to_string(artifact_stats.background_prepare_completed) +
            " background-prepare-failed=" +
            std::to_string(artifact_stats.background_prepare_failed) +
            " background-prepare-unused=" +
            std::to_string(artifact_stats.background_prepare_unused) +
            " background-prepare-queue=" +
            std::to_string(artifact_stats.background_prepare_queue_entries) +
            " background-prepare-queue-peak=" +
            std::to_string(
                artifact_stats.background_prepare_queue_peak_entries) +
            " background-prepared=" +
            std::to_string(artifact_stats.background_prepared_entries) +
            " background-prepared-peak=" +
            std::to_string(artifact_stats.background_prepared_peak_entries) +
            " background-ir-ns=" +
            std::to_string(
                artifact_stats.background_ir_deserialization_nanoseconds) +
            " admission-attempts=" +
            std::to_string(artifact_stats.admission_attempts) +
            " admission-rejected=" +
            std::to_string(artifact_stats.admission_rejected) +
            " admission-positive=" +
            std::to_string(artifact_stats.admission_positive) +
            " admission-low-confidence=" +
            std::to_string(artifact_stats.admission_low_confidence) +
            " admission-estimated-load-ns=" +
            std::to_string(
                artifact_stats.admission_estimated_load_nanoseconds) +
            " admission-estimated-saved-ns=" +
            std::to_string(
                artifact_stats.admission_estimated_saved_nanoseconds) +
            " demand-deserialization-ns=" +
            std::to_string(artifact_stats.demand_deserialization_nanoseconds) +
            " initialization-ns=" +
            std::to_string(artifact_stats.initialization_nanoseconds) +
            " disk-load=" + std::to_string(artifact_stats.disk_loaded_entries) +
            " evict=" + std::to_string(artifact_stats.evictions) +
            " payload-evict=" +
            std::to_string(artifact_stats.payload_evictions) + " compactions=" +
            std::to_string(artifact_stats.compactions) + " quota-evictions=" +
            std::to_string(artifact_stats.quota_evictions) +
            " boot-working-set=" +
            std::to_string(artifact_stats.boot_working_set_artifacts) +
            " writeback-enqueued=" +
            std::to_string(artifact_stats.writeback_enqueued) +
            " writeback-saved=" +
            std::to_string(artifact_stats.writeback_saved) +
            " writeback-dropped=" +
            std::to_string(artifact_stats.writeback_dropped) +
            " writeback-failures=" +
            std::to_string(artifact_stats.writeback_failures) +
            " writeback-cancellations=" +
            std::to_string(artifact_stats.writeback_cancellations) +
            " resident-bytes=" + std::to_string(artifact_stats.resident_bytes) +
            " writeback-pending-bytes=" +
            std::to_string(artifact_stats.writeback_pending_bytes) +
            " disk-bytes=" + std::to_string(artifact_stats.disk_bytes));
        const auto profile_stats = translation_profiles
                                       ? translation_profiles->stats()
                                       : JitTranslationProfileStats { };
        const auto demand_latency =
            stopped_guest.latencies[static_cast<std::size_t>(
                PerfLatencyKind::JitDemandTranslation)];
        const auto saturating_add = [](std::uint64_t left,
                                        std::uint64_t right) noexcept {
            return right > std::numeric_limits<std::uint64_t>::max() - left
                       ? std::numeric_limits<std::uint64_t>::max()
                       : left + right;
        };
        const auto profile_native_used = profile_stats.native_preimport_used;
        const auto profile_portable_used =
            profile_stats.profile_portable_artifact_consumed;
        const auto ordinary_artifact_used =
            profile_stats.ordinary_demand_artifact_consumed;
        const auto profile_avoided_demand_translations =
            saturating_add(profile_native_used, profile_portable_used);
        const auto avoided_demand_translations = saturating_add(
            profile_avoided_demand_translations, ordinary_artifact_used);
        const auto actually_used_total = avoided_demand_translations;
        const auto estimated_avoided_demand_total_ns =
            demand_latency.p50_nanoseconds != 0U &&
                    avoided_demand_translations >
                        std::numeric_limits<std::uint64_t>::max() /
                            demand_latency.p50_nanoseconds
                ? std::numeric_limits<std::uint64_t>::max()
                : avoided_demand_translations * demand_latency.p50_nanoseconds;
        output.line(
            "[perf-jit-profile] newly-recorded-descriptors=" +
            std::to_string(profile_stats.newly_recorded_descriptors) +
            " recorder-deduplicated=" +
            std::to_string(profile_stats.recorder_deduplicated) +
            " recorder-dropped-capacity=" +
            std::to_string(profile_stats.recorder_dropped_capacity) +
            " deduplicated=" + std::to_string(profile_stats.deduplicated) +
            " dropped-capacity=" +
            std::to_string(profile_stats.dropped_capacity) +
            " working-set-evicted=" +
            std::to_string(profile_stats.working_set_evicted) +
            " unstable-dropped=" +
            std::to_string(profile_stats.unstable_dropped) +
            " disk-descriptors-loaded=" +
            std::to_string(profile_stats.disk_descriptors_loaded) +
            " disk-files-loaded=" +
            std::to_string(profile_stats.disk_files_loaded) +
            " native-enqueued=" +
            std::to_string(profile_stats.profile_native_enqueued) +
            " portable-enqueued=" +
            std::to_string(profile_stats.profile_enqueued_portable) +
            " native-attempted=" +
            std::to_string(profile_stats.profile_native_attempted) +
            " native-executed=" +
            std::to_string(profile_stats.profile_native_executed) +
            " portable-attempted=" +
            std::to_string(profile_stats.profile_portable_attempted) +
            " portable-executed=" +
            std::to_string(profile_stats.profile_portable_executed) +
            " portable-generated=" +
            std::to_string(profile_stats.profile_portable_generated) +
            " portable-existence-hit=" +
            std::to_string(profile_stats.portable_existence_hits) +
            " native-preimport-attempted=" +
            std::to_string(profile_stats.native_preimport_attempted) +
            " native-preimport-imported=" +
            std::to_string(profile_stats.native_preimport_imported) +
            " native-preimport-already-present=" +
            std::to_string(profile_stats.native_preimport_already_present) +
            " native-preimport-before-first-demand=" +
            std::to_string(profile_stats.native_preimport_before_first_demand) +
            " native-preimport-used=" +
            std::to_string(profile_stats.native_preimport_used) +
            " actually-used-profile-native-preimport=" +
            std::to_string(profile_native_used) +
            " actually-used-demandprofile-portable-ir=" +
            std::to_string(profile_portable_used) +
            " actually-used-ordinary-demand-artifact=" +
            std::to_string(ordinary_artifact_used) +
            " actually-used-total=" + std::to_string(actually_used_total) +
            " first-use-distance-samples=" +
            std::to_string(
                profile_stats.native_preimport_first_use_distance_samples) +
            " first-use-distance-total=" +
            std::to_string(
                profile_stats.native_preimport_first_use_distance_total) +
            " demand-translation-p50-ns=" +
            std::to_string(demand_latency.p50_nanoseconds) +
            " avoided-demand-translations-profile-native=" +
            std::to_string(profile_native_used) +
            " avoided-demand-translations-demandprofile-portable-ir=" +
            std::to_string(profile_portable_used) +
            " avoided-demand-translations-ordinary-demand-artifact=" +
            std::to_string(ordinary_artifact_used) +
            " profile-avoided-demand-translations=" +
            std::to_string(profile_avoided_demand_translations) +
            " avoided-demand-translations-total=" +
            std::to_string(avoided_demand_translations) +
            " estimated-avoided-demand-total-ns=" +
            std::to_string(estimated_avoided_demand_total_ns) +
            " demand-artifact-staged=" +
            std::to_string(profile_stats.demand_artifact_staged) +
            " demand-artifact-consumed=" +
            std::to_string(profile_stats.demand_artifact_consumed) +
            " profile-portable-artifact-consumed=" +
            std::to_string(profile_stats.profile_portable_artifact_consumed) +
            " ordinary-demand-artifact-consumed=" +
            std::to_string(profile_stats.ordinary_demand_artifact_consumed) +
            " demand-artifact-stage-unused=" +
            std::to_string(profile_stats.demand_artifact_stage_unused) +
            " imported-before-first-run=" +
            std::to_string(profile_stats.profile_imported_before_first_run) +
            " merge-calls=" + std::to_string(profile_stats.merge_calls) +
            " merge-ns=" + std::to_string(profile_stats.merge_nanoseconds) +
            " save-calls=" + std::to_string(profile_stats.save_calls) +
            " save-ns=" + std::to_string(profile_stats.save_nanoseconds) +
            " load-ns=" + std::to_string(profile_stats.load_nanoseconds) +
            " profile-bytes=" + std::to_string(profile_stats.profile_bytes) +
            " resident-bytes-est=" +
            std::to_string(profile_stats.resident_bytes) + " save-failures=" +
            std::to_string(profile_stats.profile_save_failures));
        // Native execution skips JIT observation. Materialize a zeroed
        // summary only after retirement to preserve the common perf format.
        if (!runtime_jit_memory)
            runtime_jit_memory.emplace();
        const auto& runtime_final_memory =
            runtime_jit_memory->final_before_retirement;
        const auto& concurrent_live_current = concurrent_live_current_at_stop;
        const auto& concurrent_live_peak =
            runtime_jit_memory->concurrent_live_peak;
        const auto& per_runtime_peak_sum_upper_bound =
            runtime_jit_memory->per_runtime_peak_sum_upper_bound;
        const auto format_queue_memory =
            [](std::string_view prefix, const JitPrecompileMemoryStats& stats) {
                return std::string { prefix } + "-profile-entries=" +
                       std::to_string(stats.profile_queue_entries) +
                       "-profile-capacity-entries=" +
                       std::to_string(stats.profile_queue_capacity_entries) +
                       "-catalog-entries=" +
                       std::to_string(stats.catalog_queue_entries) +
                       "-generic-entries=" +
                       std::to_string(stats.generic_queue_entries) +
                       "-pending-entries=" +
                       std::to_string(stats.pending_entries) +
                       "-inflight-entries=" +
                       std::to_string(stats.inflight_entries) +
                       "-deferred-entries=" +
                       std::to_string(stats.deferred_entries) +
                       "-completed-entries=" +
                       std::to_string(stats.completed_entries) +
                       "-queue-bytes-est=" +
                       std::to_string(stats.estimated_queue_entry_bytes) +
                       "-queue-bucket-bytes-est=" +
                       std::to_string(stats.queue_bucket_bytes) +
                       "-queue-node-bytes-est=" +
                       std::to_string(stats.queue_node_bytes) +
                       "-queue-block-bytes-est=" +
                       std::to_string(stats.queue_block_bytes) +
                       "-recorder-bytes=" +
                       std::to_string(stats.profile_recorder_bytes) +
                       "-native-prediction-bytes=" +
                       std::to_string(stats.native_profile_prediction_bytes) +
                       "-tracker-bytes=" +
                       std::to_string(stats.native_preimport_tracker_bytes);
            };
        for (std::size_t source_index = 0;
            source_index < jit_precompile_source_count; ++source_index) {
            const auto source = static_cast<JitPrecompileSource>(source_index);
            const auto& final_source =
                runtime_final_memory.by_source[source_index];
            const auto& current_source =
                concurrent_live_current.by_source[source_index];
            const auto& peak_source =
                concurrent_live_peak.by_source[source_index];
            const auto& upper_bound_source =
                per_runtime_peak_sum_upper_bound.by_source[source_index];
            const auto used =
                source == JitPrecompileSource::DemandProfile
                    ? std::to_string(profile_avoided_demand_translations)
                    : std::string { "unavailable" };
            output.line(
                "[perf-jit-queue-source] source=" +
                std::string { jit_precompile_source_name(source) } +
                " final-queued=" + std::to_string(final_source.queued_entries) +
                " final-pending=" +
                std::to_string(final_source.pending_entries) +
                " final-inflight=" +
                std::to_string(final_source.inflight_entries) +
                " final-deferred=" +
                std::to_string(final_source.deferred_entries) +
                " final-completed=" +
                std::to_string(final_source.completed_entries) +
                " final-bytes-est=" +
                std::to_string(final_source.estimated_queue_entry_bytes) +
                " concurrent-live-current-queued=" +
                std::to_string(current_source.queued_entries) +
                " concurrent-live-current-pending=" +
                std::to_string(current_source.pending_entries) +
                " concurrent-live-current-inflight=" +
                std::to_string(current_source.inflight_entries) +
                " concurrent-live-current-deferred=" +
                std::to_string(current_source.deferred_entries) +
                " concurrent-live-current-completed=" +
                std::to_string(current_source.completed_entries) +
                " concurrent-live-current-bytes-est=" +
                std::to_string(current_source.estimated_queue_entry_bytes) +
                " concurrent-live-peak-queued=" +
                std::to_string(peak_source.queued_entries) +
                " concurrent-live-peak-bytes-est=" +
                std::to_string(peak_source.estimated_queue_entry_bytes) +
                " per-runtime-peak-sum-upper-bound-queued=" +
                std::to_string(upper_bound_source.queued_entries) +
                " per-runtime-peak-sum-upper-bound-bytes-est=" +
                std::to_string(upper_bound_source.estimated_queue_entry_bytes) +
                " attempted=" +
                std::to_string(
                    precompile_source_outcomes[source_index].attempted.load(
                        std::memory_order_relaxed)) +
                " executed=" +
                std::to_string(saturating_add(
                    saturating_add(
                        saturating_add(precompile_source_outcomes[source_index]
                                           .native_compiled.load(
                                               std::memory_order_relaxed),
                            precompile_source_outcomes[source_index]
                                .portable_generated.load(
                                    std::memory_order_relaxed)),
                        precompile_source_outcomes[source_index]
                            .portable_artifact_hits.load(
                                std::memory_order_relaxed)),
                    saturating_add(
                        saturating_add(precompile_source_outcomes[source_index]
                                           .artifact_imported.load(
                                               std::memory_order_relaxed),
                            precompile_source_outcomes[source_index]
                                .artifact_probe_hits.load(
                                    std::memory_order_relaxed)),
                        precompile_source_outcomes[source_index]
                            .shared_slab_hits.load(
                                std::memory_order_relaxed)))) +
                " used=" + used + " cancelled=" +
                std::to_string(
                    precompile_source_outcomes[source_index].cancelled.load(
                        std::memory_order_relaxed)) +
                " deferred=" +
                std::to_string(
                    precompile_source_outcomes[source_index].deferred.load(
                        std::memory_order_relaxed)) +
                " failed=" +
                std::to_string(
                    precompile_source_outcomes[source_index].failed.load(
                        std::memory_order_relaxed)));
        }
        output.line(
            "[perf-jit-observer] mode=full-summary runtime-scan-iterations=" +
            std::to_string(runtime_jit_memory->runtime_scan_iterations) +
            " stats-samples=" +
            std::to_string(runtime_jit_memory->stats_samples) +
            " queue-lock-acquisitions-invariant=" +
            std::to_string(runtime_jit_memory->queue_lock_acquisitions) +
            " queue-container-scans-invariant=0 "
            "queue-entry-visits-invariant=0");
        output.line(
            "[perf-jit-memory] profile-object-bytes=" +
            std::to_string(profile_stats.profile_object_bytes) +
            " profile-vector-bytes=" +
            std::to_string(profile_stats.location_vector_bytes) +
            " profile-known-buckets-bytes=" +
            std::to_string(profile_stats.known_set_bucket_bytes) +
            " profile-known-nodes-est-bytes=" +
            std::to_string(profile_stats.known_set_node_bytes) +
            " profile-discarded-buckets-bytes=" +
            std::to_string(profile_stats.discarded_set_bucket_bytes) +
            " profile-discarded-nodes-est-bytes=" +
            std::to_string(profile_stats.discarded_set_node_bytes) +
            " profile-portable-ready-buckets-bytes=" +
            std::to_string(profile_stats.portable_ready_set_bucket_bytes) +
            " profile-portable-ready-nodes-est-bytes=" +
            std::to_string(profile_stats.portable_ready_set_node_bytes) +
            " catalog-bytes-est=" +
            std::to_string(session_catalog ? session_catalog->resident_bytes_estimate() : 0) +
            " runtime-count=" +
            std::to_string(runtime_jit_memory->runtime_count) + " " +
            format_queue_memory(
                "final-before-retirement", runtime_final_memory) +
            " " +
            format_queue_memory(
                "concurrent-live-current", concurrent_live_current) +
            " " +
            format_queue_memory("concurrent-live-peak", concurrent_live_peak) +
            " " +
            format_queue_memory("per-runtime-peak-sum-upper-bound",
                per_runtime_peak_sum_upper_bound) +
            " native-slab-used-bytes=" +
            std::to_string(stopped_guest.jit_shared_used_bytes));
        const auto& validation = artifact_stats.validation_rejections;
        output.line("[perf-artifact-validation] unavailable=" +
                    std::to_string(validation[static_cast<std::size_t>(
                        JitArtifactValidationRejection::Unavailable)]) +
                    " no-exact-artifact=" +
                    std::to_string(validation[static_cast<std::size_t>(
                        JitArtifactValidationRejection::NoExactArtifact)]) +
                    " empty-ir=" +
                    std::to_string(validation[static_cast<std::size_t>(
                        JitArtifactValidationRejection::EmptyIr)]) +
                    " dependency-mismatch=" +
                    std::to_string(validation[static_cast<std::size_t>(
                        JitArtifactValidationRejection::DependencyMismatch)]) +
                    " deserialize-failed=" +
                    std::to_string(validation[static_cast<std::size_t>(
                        JitArtifactValidationRejection::DeserializeFailed)]) +
                    " descriptor-mismatch=" +
                    std::to_string(validation[static_cast<std::size_t>(
                        JitArtifactValidationRejection::DescriptorMismatch)]) +
                    " exception=" +
                    std::to_string(validation[static_cast<std::size_t>(
                        JitArtifactValidationRejection::Exception)]));
        const auto graphics_resource_bytes =
            gles_renderer ? gles_renderer->resource_bytes() : 0U;
        std::uint64_t host_resource_total = stopped_guest.jit_code_cache_bytes;
        const auto add_host_resource = [&host_resource_total](
                                           std::uint64_t bytes) {
            host_resource_total =
                bytes > std::numeric_limits<std::uint64_t>::max() -
                            host_resource_total
                    ? std::numeric_limits<std::uint64_t>::max()
                    : host_resource_total + bytes;
        };
        const auto shared_cache = options.executor_factory.shared_cache();
        const auto shared_compilation_bytes =
            shared_cache ? shared_cache->retained_bytes() : 0U;
        add_host_resource(shared_compilation_bytes);
        add_host_resource(artifact_stats.resident_bytes);
        add_host_resource(artifact_stats.writeback_pending_bytes);
        add_host_resource(file_page_cache_bytes);
        add_host_resource(graphics_resource_bytes);
        output.line(
            "[perf-host-resources] jit-native-bytes=" +
            std::to_string(stopped_guest.jit_code_cache_bytes) +
            " shared-compilation-bytes=" + std::to_string(shared_compilation_bytes) +
            " artifact-resident-bytes=" +
            std::to_string(artifact_stats.resident_bytes) +
            " artifact-writeback-bytes=" +
            std::to_string(artifact_stats.writeback_pending_bytes) +
            " file-page-cache-bytes=" + std::to_string(file_page_cache_bytes) +
            " graphics-bytes=" + std::to_string(graphics_resource_bytes) +
            " total-bytes=" + std::to_string(host_resource_total));
        const auto host_memory = host.memory_snapshot();
        output.line(
            "[perf-host-memory] rss-bytes=" +
            std::to_string(host_memory.rss_bytes) +
            " rss-peak-bytes=" + std::to_string(host_memory.peak_rss_bytes) +
            " virtual-bytes=" + std::to_string(host_memory.virtual_bytes) +
            " mmap-file-bytes=" +
            std::to_string(host_memory.file_mapped_bytes));
        output.line(
            "[perf-file-cache] identity-queries=" +
            std::to_string(file_cache_stats.identity_queries) +
            " sha-computations=" +
            std::to_string(file_cache_stats.sha_computations) +
            " sha-bytes=" + std::to_string(file_cache_stats.sha_bytes) +
            " identity-hits=" + std::to_string(file_cache_stats.identity_hits) +
            " generation-invalidations=" +
            std::to_string(file_cache_stats.generation_invalidations));
        const auto snapshot_stats = immutable_snapshot_stats();
        output.line(
            "[perf-snapshots] entries=" +
            std::to_string(snapshot_stats.entries) + " bytes=" +
            std::to_string(snapshot_stats.bytes) + " runtime-hot-entries=" +
            std::to_string(snapshot_stats.runtime_hot_entries) +
            " runtime-hot-bytes=" +
            std::to_string(snapshot_stats.runtime_hot_bytes) +
            " catalog-scan-entries=" +
            std::to_string(snapshot_stats.catalog_scan_entries) +
            " catalog-scan-bytes=" +
            std::to_string(snapshot_stats.catalog_scan_bytes) +
            " budget-bytes=" + std::to_string(snapshot_stats.budget_bytes) +
            " catalog-scan-budget-bytes=" +
            std::to_string(snapshot_stats.catalog_scan_budget_bytes) +
            " hits=" + std::to_string(snapshot_stats.hits) +
            " evictions=" + std::to_string(snapshot_stats.evictions));
        const auto dyld_stats = DyldSharedCache::parse_stats();
        output.line(
            "[perf-dyld] generation-builds=" +
            std::to_string(dyld_stats.generation_builds) +
            " generation-hits=" + std::to_string(dyld_stats.generation_hits) +
            " generation-artifact-builds=" +
            std::to_string(dyld_stats.generation_artifact_builds) +
            " generation-artifact-hits=" +
            std::to_string(dyld_stats.generation_artifact_hits) +
            " file-view-builds=" + std::to_string(dyld_stats.file_view_builds) +
            " file-view-hits=" + std::to_string(dyld_stats.file_view_hits) +
            " image-builds=" + std::to_string(dyld_stats.image_builds) +
            " image-hits=" + std::to_string(dyld_stats.image_hits));
        const auto hle_stats = userland_hle_stats();
        output.line(
            "[perf-hle] generation-plan-builds=" +
            std::to_string(hle_stats.generation_plan_builds) +
            " generation-plan-hits=" +
            std::to_string(hle_stats.generation_plan_hits) +
            " generation-plan-artifact-builds=" +
            std::to_string(hle_stats.generation_plan_artifact_builds) +
            " generation-plan-artifact-hits=" +
            std::to_string(hle_stats.generation_plan_artifact_hits) +
            " image-plan-builds=" +
            std::to_string(hle_stats.image_plan_builds) +
            " image-plan-hits=" + std::to_string(hle_stats.image_plan_hits) +
            " relevant-images=" + std::to_string(hle_stats.relevant_images) +
            " expected-patches=" + std::to_string(hle_stats.expected_patches) +
            " installed-patches=" +
            std::to_string(hle_stats.installed_patches) + " batch-applies=" +
            std::to_string(hle_stats.batch_applies) + " invalidation-ranges=" +
            std::to_string(hle_stats.invalidation_ranges) +
            " batch-failures=" + std::to_string(hle_stats.batch_failures));
        const auto write_stats = address_space_write_stats();
        output.line(
            "[perf-memory-writes] batch-calls=" +
            std::to_string(write_stats.batch_calls) + " batch-operations=" +
            std::to_string(write_stats.batch_operations) +
            " batch-failures=" + std::to_string(write_stats.batch_failures) +
            " touched-pages=" + std::to_string(write_stats.touched_pages) +
            " copy-on-write-detaches=" +
            std::to_string(write_stats.copy_on_write_detaches));
        // Preserve stopped-guest live/current values, then include Runtime
        // destructor latency measured by the reaper in the final snapshot.
        auto final_snapshot = performance_counters().snapshot();
        final_snapshot.jit_live_instances = stopped_guest.jit_live_instances;
        final_snapshot.jit_code_cache_bytes =
            stopped_guest.jit_code_cache_bytes;
        final_snapshot.jit_shared_reserved_bytes =
            stopped_guest.jit_shared_reserved_bytes;
        final_snapshot.jit_shared_committed_bytes =
            stopped_guest.jit_shared_committed_bytes;
        final_snapshot.jit_shared_used_bytes =
            stopped_guest.jit_shared_used_bytes;
        final_snapshot.jit_executor_local_bytes =
            stopped_guest.jit_executor_local_bytes;
        final_snapshot.jit_executor_local_peak_bytes =
            stopped_guest.jit_executor_local_peak_bytes;
        final_snapshot.jit_cache_slots = stopped_guest.jit_cache_slots;
        const auto& polls = poll_index.selections;
        const auto& rearms = poll_index.rearms;
        output.line(format_performance_summary(final_snapshot) +
            " poll-select=" + std::to_string(polls.full) + "/" + std::to_string(polls.dirty) +
            "/" + std::to_string(polls.epoch) + "/" + std::to_string(polls.deadline) +
            "/" + std::to_string(polls.self_rearm) +
            " poll-rearm-reason=repark:" + std::to_string(rearms.repark) +
            "/negative:" + std::to_string(rearms.negative) +
            "/topology:" + std::to_string(rearms.topology) +
            "/race:" + std::to_string(rearms.race) +
            "/other:" + std::to_string(rearms.other) +
            " interactive-pairs=" + std::to_string(lane_policy.pairs) + "/" +
            std::to_string(lane_policy.late_pairs) + "/" + std::to_string(lane_policy.backoffs));
    }
    if (jit_observer_only && runtime_jit_memory) {
        const auto& queue = concurrent_live_current_at_stop;
        output.line(
            "[perf-jit-observer] mode=observer-only sampling=lifecycle-final "
            "runtime-count=" +
            std::to_string(runtime_jit_memory->runtime_count) +
            " runtime-scan-iterations=" +
            std::to_string(runtime_jit_memory->runtime_scan_iterations) +
            " stats-samples=" +
            std::to_string(runtime_jit_memory->stats_samples) +
            " queue-lock-acquisitions-invariant=0 "
            "queue-container-scans-invariant=0 queue-entry-visits-invariant=0 "
            "atomic-queue-snapshot-profile-entries=" +
            std::to_string(queue.profile_queue_entries) +
            " atomic-queue-snapshot-catalog-entries=" +
            std::to_string(queue.catalog_queue_entries) +
            " atomic-queue-snapshot-generic-entries=" +
            std::to_string(queue.generic_queue_entries) +
            " atomic-queue-snapshot-pending-entries=" +
            std::to_string(queue.pending_entries) +
            " atomic-queue-snapshot-inflight-entries=" +
            std::to_string(queue.inflight_entries) +
            " atomic-queue-snapshot-deferred-entries=" +
            std::to_string(queue.deferred_entries) +
            " atomic-queue-snapshot-completed-entries=" +
            std::to_string(queue.completed_entries) +
            " atomic-queue-snapshot-bytes=" +
            std::to_string(queue.estimated_queue_entry_bytes) +
            " atomic-queue-snapshot-recorder-bytes=" +
            std::to_string(queue.profile_recorder_bytes) +
            " atomic-queue-snapshot-native-prediction-bytes=" +
            std::to_string(queue.native_profile_prediction_bytes) +
            " atomic-queue-snapshot-tracker-bytes=" +
            std::to_string(queue.native_preimport_tracker_bytes));
    }
}

} // namespace ilemu
