// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "guest_host_continuation.hpp"
#include "native_process_runtime.hpp"
#include "kernel/event_poll_gate.hpp"
#include "mach/guest_execution_policy.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ilemu::runtime_detail {

using PollDirtySet = EventPollGate::DirtySet;

struct PreparedGuestSlice {
    XnuScheduledSlice scheduled;
    Runtime* runtime { };
    std::size_t thread_index { };
    GuestExecutionRequest execution;
    bool deferred_svc { };
    bool host_tick_budget_limited { };
    GuestExecutionPolicy::Budget budget;
    std::optional<GuestHostContinuation> host_continuation;
    std::chrono::steady_clock::time_point admitted_at {};
};

// Only the control owner changes lane membership. A completed lane keeps
// its dispatch storage until the entire pending commit suffix is consumed.
class AsyncExecutionLanes {
    using Clock = std::chrono::steady_clock;
    struct ParallelSvcContext {
        CompatibilityKernel* kernel {};
        XnuThreadQosPolicy qos {};
        std::atomic_bool policy_changed {};

        std::optional<XnuThreadQosPolicy> cached_qos() const
        {
            return policy_changed.load(std::memory_order_acquire) ? std::nullopt : std::optional { qos };
        }

        static bool invoke(void* context, Cpu& cpu, std::uint32_t svc)
        {
            const auto& self = *static_cast<ParallelSvcContext*>(context);
            return self.kernel->try_parallel_jit_svc(cpu, svc, self.cached_qos());
        }
    };

    struct Lane {
        Runtime* owner {};
        ParallelSvcContext parallel_svc;
        std::optional<PreparedGuestSlice> slice;
        execution::NativeDispatch dispatch;
        std::shared_ptr<execution::NativeInterrupt> idle_interrupt;
        execution::NativeTurnTiming timing;
        Clock::time_point completed_at {};
    };
    GuestExecutionCoordinator& coordinator_;
    NativeProcessRuntime& native_;
    XnuScheduler& scheduler_;
    PollDirtySet* poll_dirty_;
    const bool native_mode_;
    const std::size_t fast_workers_;
    std::vector<std::uint32_t> pending_suspend_quiesces_;
    std::vector<Lane> lanes_;
    std::array<std::size_t, NativeProcessRuntime::max_host_lanes> staged_;
    std::size_t staged_count_ {};
    std::vector<std::size_t> completed_;
    std::span<PreparedGuestSlice>& pending_;
    std::size_t outstanding_ {};
    Runtime* direct_owner_ {};
    Clock::time_point refill_deadline_ {};
    std::uint64_t direct_reads_ {}, direct_writes_ {};
    std::array<std::uint64_t, 64> processor_owners_ {};

    void append_ready(Lane& lane)
    {
        const auto cursor = ready.size() - pending_.size();
        ready.push_back(std::move(*lane.slice));
        lane.slice.reset();
        lane.parallel_svc.kernel = nullptr;
        pending_ = std::span(ready).subspan(cursor);
    }

    void collect(std::size_t index, Clock::time_point now)
    {
        auto& lane = lanes_[index];
        auto& vm = *std::exchange(lane.owner, nullptr);
        auto& slice = *lane.slice;
        auto& request = slice.execution;
        vm.worker_processors &= ~(std::uint64_t { 1 } << slice.scheduled.processor);
        if (!vm.worker_processors && vm.event_delivery_pending && poll_dirty_) {
            const auto slot = vm.kernel->event_poll_slot();
            if (slot < PollDirtySet::capacity)
                poll_dirty_->words[slot / 64].fetch_or(
                    std::uint64_t { 1 } << (slot % 64), std::memory_order_release);
        }
        --outstanding_;
        if (native_mode_) {
            lane.completed_at = request.completed_at;
            if (!request.skipped_before_entry)
                vm.last_native_run = now;
            native_.completed(lane.dispatch);
            native_.account_calls(*vm.kernel, request);
            if (lane.dispatch.timing)
                native_.report_turn(slice.scheduled.thread.process, request);
            // The coordinator has retired the turn. An interrupter that
            // already took a reference must never see the next turn's hook.
            auto& hook = lane.dispatch.interrupt_callback;
            if (hook && hook.use_count() == 1)
                lane.idle_interrupt = std::move(hook);
        } else {
            if (!vm.worker_processors)
                vm.shared_jit_lanes = false;
            request.cpu->set_parallel_svc_handler({});
            if (!request.skipped_before_entry)
                vm.jit_cache_activity.note_execution(now);
        }
        append_ready(lane);
    }

    void join(const Runtime& vm)
    {
        for (std::size_t i = 0; i < lanes_.size(); ++i) {
            if (lanes_[i].owner != &vm)
                continue;
            if (native_mode_)
                native_.quiesced();
            coordinator_.wait_channel(i);
            collect(i, Clock::now());
        }
    }

    void collect_completed()
    {
        if (completed_.empty())
            return;
        const auto now = Clock::now();
        for (auto index : completed_)
            collect(index, now);
    }

public:
    std::vector<PreparedGuestSlice> ready;

    AsyncExecutionLanes(GuestExecutionCoordinator& coordinator, NativeProcessRuntime& native,
        XnuScheduler& scheduler, std::size_t count, std::span<PreparedGuestSlice>& pending,
        PollDirtySet* poll_dirty, bool native_mode)
        : coordinator_(coordinator), native_(native), scheduler_(scheduler),
          poll_dirty_(poll_dirty), native_mode_(native_mode),
          fast_workers_(native_mode ? std::min(count, coordinator.fast_worker_count()) : count),
          lanes_(count), pending_(pending)
    {
        // One result per channel plus the direct owner. Targeted joins
        // during dispatch must never move a live request or continuation.
        ready.reserve(count * 8 + 1);
        completed_.reserve(count);
        pending_suspend_quiesces_.reserve(count);
    }

    ~AsyncExecutionLanes()
    {
        // Exception unwinding must join before request or CPU destruction.
        if (outstanding_)
            coordinator_.drain_all(completed_);
    }

    std::size_t outstanding() const { return outstanding_; }
    std::size_t available() const { return lanes_.size() - outstanding_; }

    std::size_t available_fast() const
    {
        std::size_t free = 0;
        for (std::size_t i = 0; i < fast_workers_; ++i)
            free += !lanes_[i].owner;
        return free;
    }

    bool split_clusters() const { return fast_workers_ && fast_workers_ < lanes_.size(); }

    void set_direct_owner(Runtime* vm) { direct_owner_ = vm; }

    void start_direct_turn()
    {
        if (!outstanding_)
            return; // No peers can be admitted during the direct turn.
        if (native_mode_) {
            direct_reads_ = direct_owner_->memory->native_shared_read_mask();
            direct_writes_ = direct_owner_->memory->native_shared_write_mask();
        }
        refill_deadline_ = Clock::now() + std::chrono::microseconds { 50 };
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
        if (!direct_owner_ || !outstanding_ || !coordinator_.has_completed_async())
            return false;
        // A completion may itself make the next peer runnable on commit.
        // Allow up to 150 us in total when the run queue is empty.
        const auto now = Clock::now();
        return now >= refill_deadline_ && (scheduler_.runnable_count() ||
            now >= refill_deadline_ + std::chrono::microseconds { 100 });
    }

    bool eligible(const Runtime& vm) const
    {
        if (direct_owner_ && (direct_owner_->memory == vm.memory ||
                (native_mode_ && vm.memory->native_shared_conflicts_with(*direct_owner_->memory))))
            return false;
        if (!outstanding_)
            return true;
        if (!native_mode_)
            return !vm.worker_processors || (vm.can_share_jit() &&
                std::cmp_less(std::popcount(vm.worker_processors), scheduler_.processor_count()));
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
        return vm.worker_processors != 0;
    }

    void invalidate_policy(const Runtime& vm)
    {
        for (auto& lane : lanes_)
            if (lane.owner == &vm)
                lane.parallel_svc.policy_changed.store(true, std::memory_order_release);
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
        join(vm);
    }

    // A suspended peer may be waiting for the caller's mach_mutex.
    // Interrupt under the lock and join only after kernel dispatch returns.
    void interrupt_for_suspend(std::uint32_t pid)
    {
        if (!outstanding_)
            return;
        bool interrupted = false;
        for (std::size_t i = 0; i < lanes_.size(); ++i) {
            const auto& lane = lanes_[i];
            if (lane.owner && lane.slice->scheduled.thread.process == pid) {
                coordinator_.interrupt_channel(i);
                interrupted = true;
            }
        }
        if (interrupted)
            pending_suspend_quiesces_.push_back(pid);
    }

    void finish_suspend_quiesces(const RuntimeIndex& index)
    {
        for (const auto pid : pending_suspend_quiesces_)
            if (auto* vm = index.find(pid))
                join(*vm);
        pending_suspend_quiesces_.clear();
    }

    // JIT slots are local to the cluster. Keep virtual processor ownership
    // on the control thread across VMs; Dynarmic also clears the local
    // monitor on a slot change, including transitions to/from slot zero.
    void configure_jit(PreparedGuestSlice& slice, Cpu::ParallelSvcCallback svc = {})
    {
        auto& request = slice.execution;
        const auto& vm = *slice.runtime;
        const auto processor = slice.scheduled.processor;
        request.execution_slot = vm.shared_jit_lanes ? processor : 0;
        request.scheduled_processor.reset();
        request.exclusive_memory = !vm.shared_jit_lanes && vm.precompile_tasks.empty()
            ? vm.memory.get() : nullptr;
        auto& cpu = *request.cpu;
        if (!vm.pending_exec) {
            const auto incarnation = cpu.execution_incarnation();
            if (cpu.last_scheduled_processor() != processor ||
                processor_owners_[processor] != incarnation) {
                cpu.invalidate_exclusive_reservation();
                cpu.set_last_scheduled_processor(processor);
            }
            processor_owners_[processor] = incarnation;
        }
        cpu.set_parallel_memory_allowed(vm.shared_jit_lanes);
        cpu.set_svc_dispatch_mode(slice.deferred_svc
            ? SvcDispatchMode::Deferred : SvcDispatchMode::Immediate);
        cpu.set_parallel_svc_handler(svc);
        cpu.clear_halt();
    }

    // Build each request in its final channel. Staging is control-only and
    // preserves reservation order until the entire batch is configured.
    PreparedGuestSlice& stage(bool fast_lane_required, bool isolated)
    {
        // Reservations need not be in channel order. A staged slice owns
        // its channel even before submit publishes the runtime pointer.
        const auto free_in = [&](std::size_t first, std::size_t end) {
            while (first < end && (lanes_[first].owner || lanes_[first].slice))
                ++first;
            return first;
        };
        const bool slow_first = isolated && !fast_lane_required;
        auto index = free_in(slow_first ? fast_workers_ : 0,
            fast_lane_required ? fast_workers_ : lanes_.size());
        if (slow_first && index == lanes_.size())
            index = free_in(0, fast_workers_);
        if (index >= lanes_.size() || (fast_lane_required && index >= fast_workers_) ||
            staged_count_ >= staged_.size())
            throw std::logic_error { "no free execution lane to stage" };
        staged_[staged_count_++] = index;
        return lanes_[index].slice.emplace();
    }

    std::size_t staged_count() const { return staged_count_; }
    PreparedGuestSlice& staged(std::size_t i) { return *lanes_[staged_[i]].slice; }

    // Only unpublished reservations belong to this batch. Leave previously
    // submitted peers and their completion records alone.
    void discard_staged()
    {
        while (staged_count_)
            lanes_[staged_[--staged_count_]].slice.reset();
    }

    // A lane left idle after the next admission has no refill sample.
    void end_refill_window()
    {
        for (auto& lane : lanes_)
            lane.completed_at = {};
    }

    void submit(std::size_t offset = 0)
    {
        for (const auto index : std::span(staged_).first(staged_count_)) {
            auto& lane = lanes_[index];
            auto& slice = *lane.slice;
            auto* vm = slice.runtime;
            auto& request = slice.execution;
            slice.deferred_svc = true;
            lane.parallel_svc.kernel = vm->kernel.get();
            lane.parallel_svc.qos = scheduler_.find_info(slice.scheduled.thread)->requested_qos;
            lane.parallel_svc.policy_changed.store(false, std::memory_order_relaxed);
            if (native_mode_) {
                lane.dispatch = native_.take_dispatch(offset++);
                auto& dispatch = lane.dispatch;
                request.native_dispatch = &dispatch;
                if (dispatch.timing) {
                    lane.timing = {};
                    dispatch.timing = &lane.timing;
                }
                vm->kernel->prepare_thread_entry(*request.cpu, dispatch.entry);
                if (!dispatch.same_vm)
                    dispatch.slot = 0;
                // Independent workers need the same turn-scoped cancellation
                // hook as concurrent siblings. VM sharing remains unchanged.
                dispatch.interrupt_callback = lane.idle_interrupt
                    ? std::move(lane.idle_interrupt) : std::make_shared<execution::NativeInterrupt>();
                dispatch.entry.service = [&lane](std::uint32_t svc) {
                    return lane.parallel_svc.kernel->try_thread_dispatch(*lane.slice->execution.cpu,
                        svc, lane.parallel_svc.cached_qos());
                };
            } else {
                configure_jit(slice, { ParallelSvcContext::invoke, &lane.parallel_svc });
                request.absolute_deadline = request.host_deadline;
            }
            if (vm->pending_exec) {
                // The image is already prepared. Commit the synthetic
                // boundary without publishing a request to the coordinator.
                if (!native_mode_) {
                    request.cpu->set_parallel_svc_handler({});
                    request.cpu->halt(Dynarmic::HaltReason::UserDefined6);
                }
                request.result.reason = request.cpu->consume_requested_halt_reason();
                append_ready(lane);
            } else {
                try {
                    coordinator_.submit_async(index, request);
                    if (native_mode_ && lane.completed_at != Clock::time_point {}) {
                        const auto delay = Clock::now() - std::exchange(lane.completed_at, {});
                        performance_counters().record_latency(PerfLatencyKind::WorkerCompletionToRefill,
                            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(delay).count()));
                    }
                } catch (...) {
                    if (!native_mode_)
                        request.cpu->set_parallel_svc_handler({});
                    throw;
                }
                lane.owner = vm;
                vm->worker_processors |= std::uint64_t { 1 } << slice.scheduled.processor;
                ++outstanding_;
                if (native_mode_)
                    native_.submitted(outstanding_ + (direct_owner_ ? 1U : 0U));
                else
                    performance_counters().record_async_dispatch(outstanding_, outstanding_ > 1U);
            }
        }
        staged_count_ = 0;
        if (native_mode_ && available() && performance_counters().enabled())
            end_refill_window();
    }

    void try_collect()
    {
        if (!outstanding_)
            return;
        coordinator_.try_collect_completed(completed_);
        collect_completed();
    }

    void wait(Clock::time_point deadline)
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

} // namespace ilemu::runtime_detail
