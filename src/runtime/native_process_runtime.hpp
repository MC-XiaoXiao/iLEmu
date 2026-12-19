/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "process.hpp"
#include "execution/native_a32_error.hpp"
#include "execution/native_dispatch.hpp"
#include "foundation/guest_execution_coordinator.hpp"
#include "foundation/execution_memory.hpp"
#include "foundation/output.hpp"
#include "mach/guest_dispatch_policy.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace ilemu::runtime_detail {

class NativeProcessRuntime {
    static_assert(maximum_guest_threads <= execution::NativeDispatch::capacity);

public:
    static constexpr auto checkpoint_interval = std::chrono::milliseconds { 4 };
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

    // Recheck the same dependencies on a continuation and on fresh admission.
    static bool has_runnable_peer(const XnuScheduler& scheduler,
        const GuestDispatchObservation& hint)
    {
        return ready_dependency(scheduler, hint).has_value();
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

    XnuScheduler::NativeThreads threads;

    // A slow turn can be a pager or transport stall. Use it only to ask
    // for a sample on the next entry. A measured carrier interval, a real
    // watchdog expiry or a local burst can grant parallel admission.
    static void observe(Runtime& runtime, const execution::NativeDispatch& lane,
        const CpuRunResult& result, XnuSliceCompletion completion)
    {
        using Work = Runtime::NativeWork;
        auto& work = runtime.native_work[lane.slot];
        if (!lane.runs)
            return;
        if (lane.interrupted) {
            if (work == Work::Unknown)
                work = Work::Short;
            return;
        }
        if (lane.watchdog_expired) {
            work = Work::Compute;
            return;
        }
        // The usual synchronous reply offer lasts 140 us. A shorter
        // interval rarely pays for a second wake, join and publication.
        constexpr unsigned useful_us = 140;
        const bool waiting = completion == XnuSliceCompletion::Block ||
            completion == XnuSliceCompletion::HostAwait || completion == XnuSliceCompletion::Yield;
        if (lane.entry.longest_run >= 4 || (!waiting &&
                (lane.window_ns >= useful_us * 1000U || lane.longest_us >= useful_us)))
            work = Work::Burst;
        else if (!waiting && !lane.measure_run && lane.runs == 1 && !lane.window_ns &&
                 result.host_execution_ns >= useful_us * 1000U)
            work = Work::Sample;
        else
            work = Work::Short;
    }

    // The owner serializes lifetime changes and VM publication. Linux
    // runs the unblocked contexts inside each safe execution window.
    void admit(XnuScheduler& scheduler, GuestExecutionCoordinator& coordinator,
        std::optional<XnuThreadId>& handoff, const GuestDispatchObservation& observation,
        const RuntimeIndex& runtimes_by_pid, std::vector<XnuScheduledSlice>& batch)
    {
        dispatch_.clear();
        const auto thread = next_owner(scheduler, std::exchange(handoff, std::nullopt), observation);
        if (!thread || !admit_one(scheduler, *thread, batch) || processor_threads_.size() == 1 ||
            observation.debugger_thread || !scheduler.runnable_count())
            return;

        const auto* first = runtimes_by_pid.find(thread->process);
        if (!first || first->pending_exec || first->kernel->process().exited)
            return;

        using Work = Runtime::NativeWork;
        const auto work = first->native_work[thread->thread];
        dispatch_.front().measure_run = work == Work::Sample;
        if (work < Work::Burst)
            return;

        // Siblings share a single mirror and dirty journal. Independent
        // processes use separate channels only when no writable alias can
        // be observed across two simultaneous publication windows.
        const bool siblings = scheduler.process_runnable_count(thread->process) > 1;
        if (!siblings && first->memory->native_has_writable_aliases())
            return;
        const auto limit = std::min(host_concurrency_, processor_threads_.size());
        // A proven compute owner can discover one new sibling. Prefer
        // known bursts and do not turn short IPC partners into probes.
        const bool explore = siblings && work == Work::Compute &&
            !observation.realtime_work_pending && !observation.input_target_thread;
        while (batch.size() < limit && scheduler.runnable_count()) {
            std::optional<XnuThreadId> probe;
            // Speculation must not turn a busy ready list into a global
            // search. Older entries still get the ordinary owner turn.
            auto peer = threads.first([&](XnuThreadId candidate, auto bound) {
                if (bound && std::ranges::any_of(batch,
                        [&](const auto& slice) { return slice.processor == *bound; }))
                    return false;
                if (siblings) {
                    if (candidate.process != thread->process)
                        return false;
                    const auto kind = first->native_work[candidate.thread];
                    if (kind == Work::Unknown && explore && !probe && batch.size() == 1)
                        probe = candidate;
                    return kind >= Work::Burst;
                }
                const auto* other = runtimes_by_pid.find(candidate.process);
                return other && !other->pending_exec && !other->kernel->process().exited &&
                    other->native_work[candidate.thread] >= Work::Burst &&
                    scheduler.process_runnable_count(candidate.process) == 1 &&
                    !other->memory->native_has_writable_aliases() &&
                    std::ranges::none_of(batch, [&](const auto& slice) {
                        return runtimes_by_pid.find(slice.thread.process)->memory == other->memory;
                    });
            }, 2 * limit);
            if (!peer)
                peer = probe;
            if (!peer || (!siblings && coordinator.ensure_channels(batch.size() + 1) <= batch.size()) ||
                !admit_one(scheduler, *peer, batch))
                break;
        }
    }

    void run(GuestExecutionCoordinator& coordinator,
        std::span<GuestExecutionRequest*> requests, Runtime* shared_vm,
        const std::function<void()>& service_host)
    {
        for (std::size_t i = 0; i < requests.size(); ++i) {
            requests[i]->host_channel = shared_vm ? 0 : i;
            requests[i]->native_dispatch = &dispatch_[i];
        }
        if (!shared_vm) {
            ++parallel_host_batches_;
            peak_vms_ = std::max(peak_vms_, requests.size());
            coordinator.run_with_control_lane(requests, service_host);
            return;
        }

        // All threads in this VM borrow the leader's lease for one RUN.
        // Unmapped entries, legacy helpers and unretired fault instructions
        // resume on their own Cpu, with the ordinary per-thread pager scope.
        auto& leader = *requests.front();
        if (requests.size() == 1) {
            // Keep the Mach slot even when this is the only runnable
            // context. The runner hands command ownership to its pthread.
            coordinator.run_on_control_owner(leader, service_host);
            return;
        }
        auto& dispatch = dispatch_.front();
        peers_.clear();
        for (std::size_t i = 1; i < requests.size(); ++i)
            peers_.push_back({ requests[i]->cpu->capture_thread_state(),
                &dispatch_[i] });
        // A group shares one immutable task view. Any peer requiring
        // signal delivery or observation disables it for the whole RUN.
        if (std::ranges::any_of(dispatch_, [](const auto& lane) { return !lane.entry.view; }))
            dispatch.entry.view.reset();
        dispatch.peers = peers_;
        using Clock = std::chrono::steady_clock;
        const auto deadline = std::min(leader.host_deadline,
            Clock::now() + leader.host_slice_budget);
        coordinator.run_on_control_owner(leader, service_host);
        if (dispatch.peers_run) {
            ++parallel_host_batches_;
            ++shared_vm_batches_;
            overlapping_batches_ += dispatch.concurrent_slots > 1;
            overlap_ns_ += dispatch.overlap_ns;
            parked_ += dispatch.parked;
            fault_barriers_ += dispatch.fault_barrier;
            svc_barriers_ += dispatch.svc_barrier && !dispatch.fault_barrier;
            for (const auto& lane : dispatch_) {
                slot_ns_ += lane.window_ns;
                interrupted_ += lane.interrupted;
            }
            peak_overlap_ = std::max(peak_overlap_, dispatch.concurrent_slots);
            peak_threads_ = std::max(peak_threads_, dispatch.peers_run + 1);
        }
        // Restore the entire group before retrying anything. A slow pager,
        // stop request or error cannot discard another thread's retired SVC.
        using Stop = execution::NativePeer::Stop;
        std::size_t first_retry = 0;
        std::size_t nearest = maximum_guest_threads;
        for (std::size_t i = 1; i < requests.size(); ++i) {
            auto& request = *requests[i];
            auto& peer = peers_[i - 1];
            if (peer.stop != Stop::NotEntered)
                request.cpu->restore_thread_state(std::move(peer.state));
            switch (peer.stop) {
            case Stop::Svc:
                request.result.svc = peer.svc;
                request.result.svc_calls = 1;
                request.result.reason = Dynarmic::HaltReason::UserDefined2;
                performance_counters().record_svc();
                continue;
            case Stop::Timeout:
                request.result.host_yielded = true;
                continue;
            case Stop::Breakpoint:
            case Stop::Undefined:
                request.result.architectural_exception = CpuException {
                    peer.stop == Stop::Breakpoint ? CpuException::Kind::Breakpoint
                                                  : CpuException::Kind::UndefinedInstruction,
                    peer.exception_pc };
                request.result.reason = Dynarmic::HaltReason::UserDefined3;
                continue;
            case Stop::NotEntered:
            case Stop::RetryInstruction:
                break;
            }
            request.result.host_yielded = true;
            const auto distance = (peer.lane->slot + maximum_guest_threads -
                shared_vm->native_retry_slot) % maximum_guest_threads;
            if (distance < nearest) {
                nearest = distance;
                first_retry = i - 1;
            }
        }
        if (leader.error || nearest == maximum_guest_threads)
            return;

        // The leader may have consumed the deadline. Guarantee one bounded
        // retry per round and rotate that opportunity by Mach slot even when
        // the leader changes. All additional retries share the original limit.
        shared_vm->native_retry_slot =
            (peers_[first_retry].lane->slot + 1U) % maximum_guest_threads;
        for (std::size_t turn = 0; turn < peers_.size(); ++turn) {
            const auto index = (first_retry + turn) % peers_.size();
            const auto stop = peers_[index].stop;
            if (stop != Stop::NotEntered && stop != Stop::RetryInstruction)
                continue;
            const auto now = Clock::now();
            if (turn && now >= deadline)
                break;
            auto& request = *requests[index + 1];
            request.host_deadline = turn ? deadline :
                std::max(deadline, now + std::chrono::microseconds { 250 });
            request.cpu->clear_exclusive_state(request.execution_slot);
            coordinator.run_on_control_owner(request, service_host);
            if (request.error)
                return;
        }
    }

    execution::KernelEntry& entry(std::size_t index) { return dispatch_[index].entry; }

    void account_calls(CompatibilityKernel& kernel, GuestExecutionRequest& request, bool deferred)
    {
        auto& entry = request.native_dispatch->entry;
        const auto count = entry.unix_calls + entry.fast_traps + entry.port_calls;
        if (count) {
            kernel.charge_thread_entry(entry);
            request.result.svc_calls += count;
            performance_counters().record_svc(count);
            unix_calls_ += entry.unix_calls;
            fast_traps_ += entry.fast_traps;
            port_calls_ += entry.port_calls;
        }
        // A RUN reply can carry several traps. Count each one separately
        // from handing an unretired call back to the control thread.
        runner_exits_ += request.native_dispatch->svc_exits;
        runner_runs_ += request.native_dispatch->runs;
        service_calls_ += entry.serviced + entry.port_calls;
        empty_polls_ += entry.empty_polls;
        if (request.host_channel.value_or(0)) {
            worker_calls_ += entry.serviced + entry.port_calls;
            worker_handoffs_ += deferred && request.result.svc.has_value();
        }
        deferred_calls_ += deferred && request.result.svc.has_value();
    }

    // All worker requests have finished before the kernel commits this exit.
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
            if (const auto pid = ExecutionMemory::native_runner_pid(*runtime.memory)) {
                runtime.reported_native_runner = true;
                const std::string event = runtime.last_native_runner_pid == *pid
                    ? "[native-a32] runner-exec pid=" : "[native-a32] runner-started pid=";
                runtime.last_native_runner_pid = *pid;
                output_.marker(event +
                    std::to_string(runtime.kernel->process().pid) +
                    " host-pid=" + std::to_string(*pid));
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

    void report_turn(std::uint32_t pid, const GuestExecutionRequest& request)
    {
        const auto& t = *request.native_dispatch->timing;
        totals_.wall += t.wall;
        totals_.startup += t.startup;
        totals_.refresh += t.refresh;
        totals_.run_ipc += t.run_ipc;
        totals_.publish += t.publish;
        totals_.guest_ns += t.guest_ns;
        totals_.inline_pages += t.inline_pages;
        totals_.promoted_pages += t.promoted_pages;
        totals_.push_bytes += t.push_bytes;
        totals_.pull_bytes += t.pull_bytes;
        totals_.repair_bytes += t.repair_bytes;
        totals_.call_batches += t.call_batches;
        totals_.inline_call_batches += t.inline_call_batches;
        if (t.runnable_ns && t.entered_ns >= t.runnable_ns)
            performance_counters().record_latency(PerfLatencyKind::SchedulerRunnableToNativeEntry,
                t.entered_ns - t.runnable_ns);
        totals_.commands += t.commands;
        totals_.timeouts += t.timeouts;
        totals_.read_faults += t.read_faults;
        totals_.write_faults += t.write_faults;
        totals_.fetch_faults += t.fetch_faults;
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

    void report() const
    {
        output_.marker("[native-a32] thread-unix=" + std::to_string(unix_calls_) +
            " thread-fast-traps=" + std::to_string(fast_traps_) +
            " runner-svc-exits=" + std::to_string(runner_exits_) +
            " runner-entries=" + std::to_string(runner_runs_) +
            " service-svc=" + std::to_string(service_calls_) +
            " inline-port-svc=" + std::to_string(port_calls_) +
            " empty-poll-svc=" + std::to_string(empty_polls_) +
            " worker-service-svc=" + std::to_string(worker_calls_) +
            " worker-handoff-svc=" + std::to_string(worker_handoffs_) +
            " deferred-svc=" + std::to_string(deferred_calls_));
        output_.marker("[native-a32] parallel-host-batches=" +
            std::to_string(parallel_host_batches_) + " peak-vms=" + std::to_string(peak_vms_));
        output_.marker("[native-a32] shared-vm-batches=" + std::to_string(shared_vm_batches_) +
            " peak-threads=" + std::to_string(peak_threads_) +
            " overlapping-runs=" + std::to_string(overlapping_batches_) +
            " peak-overlap=" + std::to_string(peak_overlap_));
        output_.marker("[native-a32] parked-ipc=" + std::to_string(parked_) +
            " fault-barriers=" + std::to_string(fault_barriers_) +
            " svc-barriers=" + std::to_string(svc_barriers_) +
            " interrupted-slots=" + std::to_string(interrupted_) +
            " slot-us=" + std::to_string(slot_ns_ / 1000) +
            " overlap-us=" + std::to_string(overlap_ns_ / 1000));
        if (!timings_.empty()) {
            std::ostringstream profile;
            profile << "[native-a32] profile-wall-us=" << totals_.wall.count() / 1000
                    << " startup-us=" << totals_.startup.count() / 1000
                    << " refresh-us=" << totals_.refresh.count() / 1000
                    << " run-ipc-us=" << totals_.run_ipc.count() / 1000
                    << " publish-us=" << totals_.publish.count() / 1000
                    << " guest-window-us=" << totals_.guest_ns / 1000
                    << " run-requests=" << totals_.commands << " timeouts=" << totals_.timeouts
                    << " read-faults=" << totals_.read_faults << " write-faults=" << totals_.write_faults
                    << " fetch-faults=" << totals_.fetch_faults
                    << " inline-bytes=" << totals_.inline_pages * execution::native_page_size
                    << " push-bytes=" << totals_.push_bytes << " pull-bytes=" << totals_.pull_bytes
                    << " repair-bytes=" << totals_.repair_bytes
                    << " call-batches=" << totals_.call_batches
                    << " inline-call-batches=" << totals_.inline_call_batches
                    << " promoted-pages=" << totals_.promoted_pages;
            output_.marker(profile.str());
        }
        output_.marker("[native-a32] low-address-assisted-instructions=" +
            std::to_string(low_address_assisted_instructions_));
    }

private:
    static bool ready(const XnuScheduler& scheduler, std::optional<XnuThreadId> thread)
    {
        if (!thread)
            return false;
        const auto info = scheduler.info(*thread);
        return info && info->state == XnuThreadState::Runnable;
    }

    static std::optional<XnuThreadId> ready_dependency(const XnuScheduler& scheduler,
        const GuestDispatchObservation& hint)
    {
        // Prefer the work that can publish a frame over a queued report
        // that has yet to enter its callback. Respect explicit Guest yields.
        for (auto target : { hint.input_target_thread, hint.frame_dependency_thread,
                 hint.queued_input_thread, hint.ipc_dependency_thread, hint.frame_continuation_thread,
                 hint.realtime_notification_pending ? hint.realtime_receiver_thread : std::nullopt,
                 hint.realtime_notification_pending ? hint.realtime_callback_thread : std::nullopt,
                 hint.realtime_inflight ? hint.realtime_inflight_thread : std::nullopt }) {
            if (target != hint.realtime_yielded_thread && ready(scheduler, target))
                return target;
        }
        return std::nullopt;
    }

    std::optional<XnuThreadId> next_owner(const XnuScheduler& scheduler,
        std::optional<XnuThreadId> handoff, const GuestDispatchObservation& hint)
    {
        if (ready(scheduler, hint.debugger_thread))
            return hint.debugger_thread;
        if (ready(scheduler, handoff))
            return handoff;

        // Bound consecutive control handoffs, including app activation.
        // The oldest ready context then gets the next VM lease.
        constexpr unsigned max_handoffs = 3;
        const auto oldest = threads.first([&](XnuThreadId id, auto) {
            return id != hint.realtime_yielded_thread || scheduler.runnable_count() == 1;
        });
        if (scheduler.runnable_count() > 1 && handoffs_ < max_handoffs) {
            auto target = ready_dependency(scheduler, hint);
            // The launch role may change before the first frame. Keep the
            // active client eligible within the same bounded handoff burst.
            const auto client = hint.foreground_transition_process
                ? hint.foreground_transition_process : hint.active_process;
            if (!target && client && !hint.realtime_work_pending)
                target = threads.first([&](XnuThreadId id, auto) {
                    return id.process == client && id != hint.realtime_yielded_thread;
                });
            if (target && target != oldest) {
                ++handoffs_;
                return target;
            }
        }
        handoffs_ = 0;
        return oldest;
    }

    bool admit_one(XnuScheduler& scheduler, XnuThreadId thread,
        std::vector<XnuScheduledSlice>& batch)
    {
        const auto info = scheduler.info(thread);
        if (!info)
            return false;
        auto processor = info->bound_processor.value_or(next_processor_);
        while (std::ranges::any_of(batch, [&](const auto& prior) {
            return prior.processor == processor;
        })) {
            if (info->bound_processor)
                return false;
            processor = (processor + 1U) % processor_threads_.size();
        }
        const auto scheduled = scheduler.reserve_native_slice(processor, thread);
        if (!scheduled)
            return false;
        auto& dispatch = dispatch_.emplace_back();
        if (!timings_.empty()) {
            timings_[batch.size()] = {};
            dispatch.timing = &timings_[batch.size()];
            if (scheduled->runnable_since != std::chrono::steady_clock::time_point {}) {
                const DiagnosticSchedulerDispatchContext context {
                    .dispatched_at = std::chrono::steady_clock::now(),
                    .selected_priority = info->scheduled_priority,
                    .processor = static_cast<std::uint32_t>(processor),
                };
                dispatch.timing->runnable_ns = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        scheduled->runnable_since.time_since_epoch()).count());
                const auto wait = context.dispatched_at - scheduled->runnable_since;
                performance_counters().record_diagnostic_scheduler_dispatch(
                    thread.process, thread.thread, scheduled->runnable_generation, false,
                    static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(wait).count()), &context);
            }
        }
        // Slot identity is local to the runner and independent of its CPU lane.
        dispatch.slot = thread.thread;
        dispatch.background = info->scheduled_priority < xnu::scheduler::default_base_priority;
        next_processor_ = (processor + 1U) % processor_threads_.size();
        batch.push_back(*scheduled);
        return true;
    }

    Output& output_;
    std::vector<std::optional<XnuThreadId>> processor_threads_;
    std::vector<execution::NativeTurnTiming> timings_;
    execution::NativeTurnTiming totals_;
    const std::size_t host_concurrency_;
    std::vector<execution::NativeDispatch> dispatch_;
    std::vector<execution::NativePeer> peers_;
    unsigned panel_retries_ { };
    unsigned handoffs_ { };
    unsigned peak_threads_ { 1 };
    unsigned peak_overlap_ { };
    std::uint64_t overlapping_batches_ { };
    std::uint64_t slot_ns_ {}, overlap_ns_ {}, parked_ {}, interrupted_ {};
    std::uint64_t fault_barriers_ {}, svc_barriers_ {};
    std::size_t peak_vms_ { 1 };
    std::uint64_t shared_vm_batches_ { };
    std::uint64_t unix_calls_ {}, fast_traps_ {}, service_calls_ {}, deferred_calls_ {};
    std::uint64_t runner_runs_ {}, runner_exits_ {}, worker_calls_ {}, worker_handoffs_ {}, port_calls_ {};
    std::uint64_t empty_polls_ {};
    std::size_t next_processor_ { };
    std::uint64_t parallel_host_batches_ { };
    std::uint64_t low_address_assisted_instructions_ { };
};

} // namespace ilemu::runtime_detail
