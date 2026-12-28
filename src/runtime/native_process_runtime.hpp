/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "process.hpp"
#include "execution/native_a32_error.hpp"
#include "execution/native_dispatch.hpp"
#include "foundation/guest_execution_coordinator.hpp"
#include "foundation/execution_memory.hpp"
#include "foundation/output.hpp"
#include "mach/guest_dispatch_policy.hpp"

#include <boost/container/small_vector.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace ilemu::runtime_detail {

class NativeProcessRuntime {
    static_assert(maximum_guest_threads <= execution::NativeDispatch::capacity);

public:
    static constexpr auto checkpoint_interval = std::chrono::milliseconds { 4 };
    static constexpr std::size_t max_host_lanes = 16;
    static constexpr auto compute_checkpoint_interval = execution::NativeDispatch::max_watchdog;
    static constexpr auto headless_stop_poll = std::chrono::milliseconds { 20 };

    NativeProcessRuntime(Output& output, std::size_t processor_count, bool time_turns = false,
        std::size_t host_concurrency = std::thread::hardware_concurrency())
        : output_ { output }, processor_threads_(processor_count),
          timings_(time_turns ? execution::NativeDispatch::capacity : 0),
          host_concurrency_ { std::max<std::size_t>(1, host_concurrency) } { }

    // Return only an unactivated UP reservation. The next admit rebuilds
    // dispatch_ and the ordinary commit path never sees this token.
    [[nodiscard]] bool defer_for_panel(XnuScheduler& scheduler,
        const XnuScheduledSlice& slice, bool overdue)
    {
        if (!overdue || processor_threads_.size() != 1 || panel_retries_ >= 2) {
            panel_retries_ = 0;
            return false;
        }
        if (!scheduler.native_slice_pending(slice) ||
            !scheduler.complete_slice(slice.thread, 0, XnuSliceCompletion::HostCooperate,
                XnuTimeAccounting::Deferred))
            throw std::logic_error { "lost native panel reservation" };
        ++panel_retries_;
        return true;
    }

    // Local sequence numbers are unrelated across connections. Match the
    // physical edge, even after either notification leaves its Mach queue.
    template<class Snapshot>
    static auto shared_pulse_deadline(const Snapshot& panel,
        const typename Snapshot::Pulse& client, std::chrono::steady_clock::time_point now)
        -> std::optional<std::chrono::steady_clock::time_point>
    {
        using namespace std::chrono;
        const auto match = [&](const auto& pulse) -> std::optional<steady_clock::time_point> {
            if (!client.edge || pulse.edge != client.edge)
                return {};
            const auto end = std::min(client.queued, pulse.queued) + milliseconds { 6 };
            return now < end ? std::optional { end } : std::nullopt;
        };
        if (auto end = match(panel.pending_pulse))
            return end;
        for (const auto& frame : panel.inflight)
            if (auto end = match(frame.pulse))
                return end;
        return {};
    }

    // The caller retains the first runnable preference, including any client
    // selected on the same edge before considering the panel.
    template<class Snapshot, class Prefer>
    static void prefer_panel(const Snapshot& panel, std::uint32_t scanout,
        std::chrono::steady_clock::time_point frame_now, Prefer&& prefer)
    {
        prefer(scanout, panel.preceding_receiver);
        if (panel.callback_pending)
            prefer(scanout, panel.callback);
        if (panel.queued_at && frame_now - *panel.queued_at < std::chrono::milliseconds { 12 })
            prefer(scanout, panel.dependency);
        for (const auto& frame : panel.inflight)
            if (frame_now - frame.started < std::chrono::milliseconds { 12 })
                prefer(scanout, frame.processor);
    }

    // Revalidate exact dispatch hints at each ticket, including same-VM peers.
    static bool has_runnable_peer(const XnuScheduler& scheduler,
        const GuestDispatchObservation& hint)
    {
        const auto ready = [&](const std::optional<XnuThreadId>& thread) {
            if (!thread)
                return false;
            const auto info = scheduler.info(*thread);
            return info && info->state == XnuThreadState::Runnable;
        };
        return (hint.realtime_notification_pending &&
                   (ready(hint.realtime_receiver_thread) || ready(hint.realtime_callback_thread))) ||
            (hint.realtime_inflight && ready(hint.realtime_inflight_thread)) ||
            ready(hint.frame_preference_thread) || ready(hint.frame_dependency_thread) ||
            ready(hint.input_target_thread) ||
            ready(hint.queued_input_thread) || ready(hint.ipc_dependency_thread);
    }

    // A local exclusive reservation belongs to the virtual processor.
    // Returning to an older processor after migration is also a switch.
    bool switch_thread(XnuThreadId thread, std::size_t processor, bool parallel) noexcept
    {
        auto& previous = processor_threads_[processor];
        // Software assists still share the virtual processor's exclusive
        // state, even when each Mach slot has its own Linux thread.
        if (parallel) {
            previous.reset();
            forget_thread(thread);
            return true;
        }
        if (previous == thread)
            return false;
        forget_thread(thread);
        previous = thread;
        return true;
    }

    void forget_thread(XnuThreadId thread) noexcept
    {
        const auto previous = std::find(
            processor_threads_.begin(), processor_threads_.end(), thread);
        if (previous != processor_threads_.end())
            previous->reset();
    }

    static std::uint8_t compute_credit(std::uint8_t credit, bool expired,
        std::uint64_t elapsed, std::uint64_t exits, bool svc = false) noexcept
    {
        // Runner exits already include the final SVC. Software assists
        // and peer stops may only have a result, with no local exit count.
        if (svc && !exits)
            exits = 1;
        if (expired || (!exits && elapsed >= 500'000) || (exits <= 2 && elapsed >= 1'000'000))
            return std::min<std::uint8_t>(2, credit + 1);
        if (exits >= 4)
            return 0;
        return credit ? static_cast<std::uint8_t>(credit - 1) : 0;
    }

    static std::size_t guest_processors(std::size_t profile, std::size_t host,
        std::optional<std::size_t> requested)
    {
        return requested.value_or(profile >= 2 && profile <= 4
            ? std::clamp<std::size_t>(host / 2, profile, 4) : profile);
    }

    // Use the policy's exact pick if available. A busy VM may still have
    // runnable siblings at the head of every virtual processor queue.
    template<class Eligible, class Score>
    void admit_async(XnuScheduler& scheduler, std::optional<XnuThreadId>& handoff,
        GuestDispatchPolicy& policy, const GuestDispatchObservation& observation,
        const RuntimeIndex& index, std::vector<XnuScheduledSlice>& batch,
        std::size_t free_lanes, Eligible eligible, Score score,
        const std::function<bool(const Runtime&, std::size_t)>& busy = {})
    {
        dispatch_.clear();
        if (!scheduler.runnable_count())
            return;
        auto preferred = handoff;
        const auto info = preferred ? scheduler.info(*preferred) : std::nullopt;
        if (!info || info->state != XnuThreadState::Runnable) {
            handoff.reset();
            preferred = policy.choose_native_thread(scheduler, observation);
        }
        struct Candidate {
            XnuScheduler::QueueCandidate queue;
            const Runtime* runtime;
            unsigned rank;
        };
        const auto reserve = [&](std::size_t queue_limit) {
            boost::container::small_vector<Candidate, 32> candidates;
            scheduler.for_each_runnable_candidate([&](const auto& queue, auto) {
                const auto* vm = index.find(queue.thread.process);
                if (!vm || queue.thread.thread >= vm->native_compute_credits.size() ||
                    vm->kernel->process().exited || !eligible(*vm))
                    return;
                // Image preparation can complete while the owner is blocked.
                // Only that thread may consume the synthetic exec boundary.
                if (vm->pending_exec && vm->pending_exec->processor != queue.thread.thread)
                    return;
                candidates.push_back({ queue, vm, score(*vm) });
            }, queue_limit, preferred);
            std::sort(candidates.begin(), candidates.end(), [&](const auto& a, const auto& b) {
                if ((a.queue.thread == preferred) != (b.queue.thread == preferred))
                    return a.queue.thread == preferred;
                if (a.rank != b.rank)
                    return a.rank > b.rank;
                return XnuScheduler::candidate_is_better(a.queue, b.queue);
            });
            std::array<const AddressSpace*, max_host_lanes> selected {};
            std::size_t count = 0;
            // Reserve independent VMs first. Only spend spare lanes on compute siblings.
            for (bool fill_siblings : { false, true }) {
                for (const auto& candidate : candidates) {
                    const auto* vm = candidate.runtime;
                    const auto* memory = vm->memory.get();
                    const auto selected_vms = std::span(selected).first(count);
                    if (std::ranges::any_of(selected_vms, [&](const auto* other) {
                            return memory == other ? !fill_siblings : memory->native_shared_conflicts_with(*other);
                        }))
                        continue;
                    const auto thread = candidate.queue.thread;
                    if (!free_lanes && vm->pending_exec)
                        continue;
                    if (fill_siblings) {
                        if (vm->pending_exec || vm->event_delivery_pending)
                            continue;
                        // A fresh thread's initial credit is not evidence of compute.
                        constexpr unsigned required = 2;
                        if (vm->native_compute_credits[thread.thread] < required ||
                            std::ranges::any_of(batch, [&](const auto& slice) {
                                return slice.thread == thread || (slice.thread.process == thread.process &&
                                    vm->native_compute_credits[slice.thread.thread] < required);
                            }))
                            continue;
                    }
                    // A CpuCluster owns one executor (including interpreter state)
                    // per virtual processor. Never lend a live executor to a sibling.
                    const auto info_for_thread = scheduler.info(thread);
                    if (!info_for_thread)
                        continue;
                    const auto bound = info_for_thread->bound_processor;
                    std::optional<std::size_t> available;
                    std::size_t siblings = 0;
                    for (std::size_t i = 0; i < processor_threads_.size(); ++i) {
                        const auto processor = (next_processor_ + i) % processor_threads_.size();
                        const bool occupied = (busy && busy(*vm, processor)) ||
                            std::ranges::any_of(batch, [&](const auto& slice) {
                                return slice.thread.process == thread.process && slice.processor == processor;
                            });
                        if (occupied)
                            ++siblings;
                        else if (!available && (!bound || *bound == processor))
                            available = processor;
                    }
                    if (!available || siblings >= 8 || ((siblings > 0) != fill_siblings) ||
                        !admit_one(scheduler, thread, batch, available))
                        continue;
                    if (thread == handoff)
                        handoff.reset();
                    selected[count++] = memory;
                    dispatch_.back().background = candidate.rank == 0 && !candidate.queue.realtime;
                    if (siblings) {
                        for (std::size_t i = 0; i < count; ++i)
                            if (selected[i] == memory)
                                dispatch_[i].same_vm = true;
                    }
                    if (count == 1 && batch.size() == 1 && !vm->pending_exec)
                        ++free_lanes; // The control owner carries the first reservation.
                    if (count == free_lanes || count == selected.size() || queue_limit == SIZE_MAX)
                        return;
                }
            }
        };
        // Budget by host lanes, not pseudo-CPUs. If every candidate was
        // busy or conflicted, search without a bound for one runnable owner.
        const auto peer_search_limit = 2 * std::min(host_concurrency_, max_host_lanes);
        reserve(peer_search_limit);
        if (dispatch_.empty() && scheduler.runnable_count() > peer_search_limit)
            reserve(SIZE_MAX);
    }

    execution::NativeDispatch take_dispatch(std::size_t index)
    {
        return std::move(dispatch_[index]);
    }

    void submitted(std::size_t count)
    {
        ++async_.submissions;
        async_.active += count;
        if (count > 1)
            ++parallel_host_batches_;
        peak_vms_ = std::max(peak_vms_, count);
        window_peak_vms_ = std::max(window_peak_vms_, count);
    }

    void quiesced() { ++async_.quiesces; }

    void completed(execution::NativeDispatch& leader)
    {
        ++async_.completions;
        if (leader.same_vm && leader.concurrent_slots > 1)
            ++async_.same_vm;
        if (leader.peers_run) {
            ++shared_vm_batches_;
            peak_threads_ = std::max(peak_threads_, leader.peers_run + 1);
            window_peak_threads_ = std::max(window_peak_threads_, leader.peers_run + 1);
        }
    }

    // The compatibility scheduler owns guest thread state and affinity.
    template<class Score = std::nullptr_t>
    void admit(XnuScheduler& scheduler, GuestExecutionCoordinator& coordinator,
        std::optional<XnuThreadId>& handoff,
        GuestDispatchPolicy& dispatch_policy, const GuestDispatchObservation& observation,
        const RuntimeIndex& runtimes_by_pid,
        std::vector<XnuScheduledSlice>& batch, bool /*interactive_window*/ = false,
        bool /*interactive_slack*/ = false, bool near_deadline = false, Score score = nullptr)
    {
        dispatch_.clear();
        auto thread = std::exchange(handoff, std::nullopt);
        const auto handoff_info = thread ? scheduler.info(*thread) : std::nullopt;
        if (!handoff_info || handoff_info->state != XnuThreadState::Runnable)
            thread = dispatch_policy.choose_native_thread(scheduler, observation);
        if (!thread)
            return;
        // The commpage advertises UP atomics on a single guest processor.
        // Reserve only the selected thread, even across independent VMs, so
        // shared mappings never see two guest instruction streams at once.
        if (!admit_one(scheduler, *thread, batch) ||
            near_deadline ||
            processor_threads_.size() == 1 ||
            observation.debugger_thread ||
            scheduler.runnable_count() == 0)
            return;

        const auto* first = runtimes_by_pid.find(thread->process);
        if (!first || first->pending_exec || first->kernel->process().exited)
            return;

        const auto limit = std::min<std::size_t>(host_concurrency_, max_host_lanes);
        if (batch.size() >= limit)
            return;
        const bool siblings = first->native_compute_credits[thread->thread];
        const bool independent = scheduler.runnable_count() + batch.size() >
            scheduler.process_runnable_count(thread->process);
        if (!siblings && !independent)
            return;

        struct Peer {
            XnuScheduler::QueueCandidate candidate;
            std::optional<std::size_t> bound;
            const AddressSpace* memory {};
            unsigned rank {};
            std::size_t previous {};
        };
        const auto better = [](const Peer& left, const Peer& right) {
            if (left.rank != right.rank)
                return left.rank > right.rank;
            const auto& a = left.candidate;
            const auto& b = right.candidate;
            if (!a.realtime && !b.realtime && a.priority == b.priority && a.local != b.local)
                return a.local;
            return XnuScheduler::candidate_is_better(a, b);
        };
        // One best thread per independent VM. One-based chains retain both
        // positive and negative PID results, including on hash collisions.
        std::array<std::size_t, 64> heads {};
        boost::container::small_vector<Peer, 32> peers;
        boost::container::small_vector<Peer, 7> shared;
        scheduler.for_each_runnable_candidate([&](const auto& candidate, auto bound) {
            const auto pid = candidate.thread.process;
            Peer current { candidate, bound };
            if (pid == thread->process) {
                if (siblings && first->native_compute_credits[candidate.thread.thread]) {
                    shared.insert(std::lower_bound(shared.begin(), shared.end(), current, better), current);
                    if (shared.size() > std::min<std::size_t>(limit - 1, 7U))
                        shared.pop_back();
                }
                return;
            }
            auto& head = heads[pid % heads.size()];
            for (auto index = head; index; index = peers[index - 1].previous) {
                auto& peer = peers[index - 1];
                if (peer.candidate.thread.process != pid)
                    continue;
                current.rank = peer.rank;
                if (peer.memory && better(current, peer)) {
                    peer.candidate = candidate;
                    peer.bound = bound;
                }
                return;
            }
            current.previous = head;
            const auto* other = runtimes_by_pid.find(pid);
            if (other && !other->pending_exec && !other->kernel->process().exited &&
                first->memory != other->memory &&
                !first->memory->native_shared_conflicts_with(*other->memory)) {
                current.memory = other->memory.get();
                if constexpr (!std::is_same_v<Score, std::nullptr_t>)
                    current.rank = score(*other);
            }
            peers.push_back(current);
            head = peers.size();
        }, 2 * std::min(limit, processor_threads_.size()));

        // Native reservations can share virtual processors until serial
        // commit. Siblings borrow the leader's lease and use no extra channel.
        auto processor = batch.front().processor;
        const auto reserve = [&](const Peer& peer) {
            processor = peer.bound.value_or((processor + 1) % processor_threads_.size());
            return admit_one(scheduler, peer.candidate.thread, batch, processor);
        };
        for (const auto& peer : shared) {
            if (batch.size() == limit)
                return;
            reserve(peer);
        }
        // Each winner removes conflicting VMs before selecting the next.
        // Keep alternatives beyond the lane count for conflict fallback.
        std::size_t channels = 1;
        const AddressSpace* last = nullptr;
        while (batch.size() < limit) {
            Peer* best = nullptr;
            for (auto& peer : peers) {
                if (!peer.memory)
                    continue;
                if (last && (last == peer.memory || last->native_shared_conflicts_with(*peer.memory))) {
                    peer.memory = nullptr;
                    continue;
                }
                if (!best || better(peer, *best))
                    best = &peer;
            }
            if (!best || coordinator.ensure_channels(channels + 1) <= channels)
                break;
            last = reserve(*best) ? best->memory : nullptr;
            best->memory = nullptr;
            if (last)
                ++channels;
        }
    }

    execution::KernelEntry& entry(std::size_t index) { return dispatch_[index].entry; }

    void account_calls(CompatibilityKernel& kernel, GuestExecutionRequest& request)
    {
        auto& dispatch = *request.native_dispatch;
        auto& entry = dispatch.entry;
        if (const auto count = entry.unix_calls + entry.fast_traps) {
            kernel.charge_thread_entry(entry);
            request.result.svc_calls += count;
            performance_counters().record_svc(count);
            unix_calls_ += entry.unix_calls;
            fast_traps_ += entry.fast_traps;
        }
        runner_entries_ += dispatch.runs;
        runner_exits_ += dispatch.svc_exits;
        register_calls_ += dispatch.register_calls;
        service_calls_ += entry.serviced;
        empty_polls_ += entry.empty_polls;
    }

    void run_singleton(GuestExecutionCoordinator& coordinator, GuestExecutionRequest& request,
        const std::function<void()>& service_host)
    {
        request.host_channel = 0;
        request.native_dispatch = &dispatch_.front();
        request.native_dispatch->direct_owner = true;
        if (!request.native_dispatch->same_vm)
            request.native_dispatch->slot = 0;
        coordinator.execute_direct_on_control_owner(request, service_host);
    }

    // The caller must arrange a private pager/assist retry for false.
    static bool restore_peer(execution::NativeDispatch& dispatch,
        GuestExecutionRequest& request, execution::NativePeer& peer)
    {
        using Stop = execution::NativePeer::Stop;
        if (peer.stop != Stop::NotEntered)
            request.cpu->restore_thread_state(std::move(peer.state));
        switch (peer.stop) {
        case Stop::Svc:
            // RUN_SLOTS records all exits on its leader. Attribute each
            // peer stop to its own thread before updating compute credit.
            if (dispatch.svc_exits) {
                --dispatch.svc_exits;
                ++request.native_dispatch->svc_exits;
            }
            request.result.svc = peer.svc;
            request.result.svc_calls = 1;
            request.result.reason = Dynarmic::HaltReason::UserDefined2;
            performance_counters().record_svc();
            return true;
        case Stop::Timeout:
            request.native_dispatch->watchdog_expired = true;
            request.result.host_yielded = true;
            return true;
        case Stop::Breakpoint:
        case Stop::Undefined:
            request.result.architectural_exception = CpuException {
                peer.stop == Stop::Breakpoint ? CpuException::Kind::Breakpoint
                                              : CpuException::Kind::UndefinedInstruction,
                peer.exception_pc };
            request.result.reason = Dynarmic::HaltReason::UserDefined3;
            return true;
        case Stop::NotEntered:
        case Stop::RetryInstruction:
            break;
        }
        return false;
    }

    // The exiting VM is quiescent before the kernel commits this exit.
    // The compatibility kernel keeps the child's status available to wait(2).
    bool finish_failed_child(const std::exception_ptr& failure,
        Runtime& runtime, const Runtime& initial_runtime, XnuScheduler& scheduler)
    {
        if (!failure)
            return false;
        try {
            std::rethrow_exception(failure);
        } catch (const execution::NativeA32Error& error) {
            if (&runtime == &initial_runtime)
                throw;
            const auto pid = runtime.kernel->process().pid;
            output_.marker("[native-a32] pid=" + std::to_string(pid) +
                " " + error.what());
            if (!runtime.kernel->process().exited)
                runtime.kernel->exit_process(127);
            scheduler.remove_process(pid);
            return true;
        }
    }

    void record_runner_started(Runtime& runtime)
    {
        if (!runtime.reported_native_runner) {
            bool reused;
            if (const auto pid = ExecutionMemory::native_runner_pid(*runtime.memory, &reused)) {
                runtime.reported_native_runner = true;
                const auto guest = std::to_string(runtime.kernel->process().pid);
                const auto host = std::to_string(*pid);
                if (runtime.last_native_runner_pid == *pid)
                    output_.marker("[native-a32] runner-exec pid=" + guest + " host-pid=" + host);
                else if (reused)
                    output_.marker("[native-a32] runner-reused host-pid=" + host + " pid=" + guest);
                else
                    output_.marker("[native-a32] runner-started pid=" + guest + " host-pid=" + host);
                runtime.last_native_runner_pid = *pid;
            }
        }
    }

    void record_low_address_assist(Runtime& runtime, std::uint64_t instructions)
    {
        if (instructions == 0U)
            return;
        if (!runtime.reported_low_address_assist) {
            runtime.reported_low_address_assist = true;
            output_.marker("[native-a32] low-address-assist-active pid=" +
                std::to_string(runtime.kernel->process().pid));
        }
        low_address_assisted_instructions_ += instructions;
    }

    void report_turn(std::uint32_t pid, const GuestExecutionRequest& request) const
    {
        const auto& t = *request.native_dispatch->timing;
        if (t.wall <= std::chrono::milliseconds { 20 })
            return;
        std::ostringstream message;
        message << "[perf] native-a32-turn pid=" << pid << " pc=0x" << std::hex << t.pc
                << std::dec << " wall_us=" << t.wall.count() / 1000
                << " thread_cpu_us=" << request.cpu_time_ns / 1000
                << " startup_us=" << t.startup.count() / 1000
                << " refresh_us=" << t.refresh.count() / 1000
                << " run_ipc_us=" << t.run_ipc.count() / 1000
                << " publish_us=" << t.publish.count() / 1000
                << " assist_insns=" << t.assist_insns << " mirrors=" << t.mirrors;
        output_.line(message.str());
    }

    // Read committed telemetry on the control owner at the same boundaries
    // as the display window. Logical HLE calls need not cause runner exits.
    void begin_display_window()
    {
        window_peak_vms_ = window_peak_threads_ = 1;
        window_async_ = async_;
        window_parallel_ = parallel_host_batches_;
        window_shared_ = shared_vm_batches_;
        window_entries_ = runner_entries_;
        window_exits_ = runner_exits_;
        window_calls_ = register_calls_;
    }

    void report_window() const
    {
        output_.marker("[perf-native] parallel-host-batches=" +
            std::to_string(parallel_host_batches_ - window_parallel_) +
            " shared-vm-batches=" + std::to_string(shared_vm_batches_ - window_shared_) +
            " peak-vms=" + std::to_string(window_peak_vms_) +
            " peak-threads=" + std::to_string(window_peak_threads_) +
            " runner-entries=" + std::to_string(runner_entries_ - window_entries_) +
            " runner-svc-exits=" + std::to_string(runner_exits_ - window_exits_) +
            " register-calls=" + std::to_string(register_calls_ - window_calls_) + async_summary(window_async_));
    }

    std::string display_window_summary() const
    {
        return " runner-entries=" + std::to_string(runner_entries_ - window_entries_) +
            " runner-svc-exits=" + std::to_string(runner_exits_ - window_exits_) +
            " runner-register-calls=" + std::to_string(register_calls_ - window_calls_);
    }

    void report() const
    {
        output_.marker("[native-a32] thread-unix=" + std::to_string(unix_calls_) +
            " thread-fast-traps=" + std::to_string(fast_traps_) +
            " runner-svc-exits=" + std::to_string(runner_exits_) +
            " runner-entries=" + std::to_string(runner_entries_) +
            " service-svc=" + std::to_string(service_calls_) +
            " empty-poll-svc=" + std::to_string(empty_polls_));
        output_.marker("[native-a32] parallel-host-batches=" +
            std::to_string(parallel_host_batches_) + " peak-vms=" + std::to_string(peak_vms_) + async_summary({}));
        output_.marker("[native-a32] shared-vm-batches=" + std::to_string(shared_vm_batches_) +
            " peak-threads=" + std::to_string(peak_threads_));
        output_.marker("[native-a32] low-address-assisted-instructions=" +
            std::to_string(low_address_assisted_instructions_));
    }

private:
    bool admit_one(XnuScheduler& scheduler, XnuThreadId thread,
        std::vector<XnuScheduledSlice>& batch, std::optional<std::size_t> lane = {})
    {
        const auto info = scheduler.info(thread);
        if (!info)
            return false;
        const auto processor = lane.value_or(info->bound_processor.value_or(next_processor_));
        const auto scheduled = scheduler.reserve_native_slice(processor, thread);
        if (!scheduled)
            return false;
        auto& dispatch = dispatch_.emplace_back();
        if (!timings_.empty()) {
            timings_[batch.size()] = {};
            dispatch.timing = &timings_[batch.size()];
        }
        // Reserve distinct slots until the complete batch is known.
        dispatch.slot = thread.thread;
        dispatch.background = info->scheduled_priority < xnu::scheduler::default_base_priority;
        next_processor_ = (processor + 1U) % processor_threads_.size();
        batch.push_back(*scheduled);
        return true;
    }

    struct AsyncCounts {
        std::uint64_t submissions {}, active {}, completions {}, quiesces {}, same_vm {};
    } async_, window_async_;

    std::string async_summary(AsyncCounts start) const
    {
        const auto count = async_.submissions - start.submissions;
        const auto average = count ? static_cast<double>(async_.active - start.active) / static_cast<double>(count) : 0.;
        return " async-lane-completions=" + std::to_string(async_.completions - start.completions) +
            " same-vm-async-completions=" + std::to_string(async_.same_vm - start.same_vm) +
            " async-single-quiesces=" + std::to_string(async_.quiesces - start.quiesces) +
            " avg-active-lanes=" + std::to_string(average);
    }

    Output& output_;
    std::vector<std::optional<XnuThreadId>> processor_threads_;
    std::vector<execution::NativeTurnTiming> timings_;
    const std::size_t host_concurrency_;
    std::vector<execution::NativeDispatch> dispatch_;
    std::uint64_t unix_calls_ {}, fast_traps_ {}, runner_entries_ {}, runner_exits_ {};
    std::uint64_t register_calls_ {}, window_entries_ {}, window_exits_ {}, window_calls_ {};
    std::uint64_t window_parallel_ {}, window_shared_ {};
    std::uint64_t service_calls_ {}, empty_polls_ {};
    unsigned panel_retries_ { };
    unsigned peak_threads_ { 1 }, window_peak_threads_ { 1 };
    std::size_t peak_vms_ { 1 }, window_peak_vms_ { 1 };
    std::uint64_t shared_vm_batches_ { };
    std::size_t next_processor_ { };
    std::uint64_t parallel_host_batches_ { };
    std::uint64_t low_address_assisted_instructions_ { };
};

} // namespace ilemu::runtime_detail
