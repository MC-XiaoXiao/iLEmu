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
        std::uint64_t elapsed, std::uint64_t exits, bool parallel_turn = false) noexcept
    {
        if (expired)
            return 2;
        if (!parallel_turn && !exits && elapsed >= 1'500'000)
            return static_cast<std::uint8_t>(std::min(2, credit + 1));
        if (exits)
            return 0;
        return credit ? static_cast<std::uint8_t>(credit - 1) : 0;
    }

    // The compatibility scheduler owns guest thread state and affinity.
    void admit(XnuScheduler& scheduler, GuestExecutionCoordinator& coordinator,
        std::optional<XnuThreadId>& handoff,
        GuestDispatchPolicy& dispatch_policy, const GuestDispatchObservation& observation,
        const RuntimeIndex& runtimes_by_pid,
        std::vector<XnuScheduledSlice>& batch, bool interactive_window = false)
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
        if (!admit_one(scheduler, *thread, batch) || processor_threads_.size() == 1 ||
            observation.debugger_thread ||
            scheduler.runnable_count() == 0)
            return;

        const auto* first = runtimes_by_pid.find(thread->process);
        if (!first || first->pending_exec || first->kernel->process().exited)
            return;

        if (interactive_window)
            return;
        const auto eligible = [&](const Runtime& runtime, std::size_t slot) {
            return runtime.native_compute_credits[slot] != 0 || !runtime.reported_native_runner;
        };
        if (!eligible(*first, thread->thread))
            return;
        const auto leader = batch.front().processor;
        const auto width = processor_threads_.size();
        const auto admit_peers = [&](bool siblings) {
            // Native reservations share virtual processors until serial commit.
            // Cycle over the bound queues until a full pass finds no compute peer.
            // Siblings borrow one lease, independent VMs need one channel each.
            // Cap fan-out to 4 fast lanes so barriers never stall on little cores
            // or exceed the shared-memory RUN_SLOTS reply buffer.
            const auto max_lanes = std::min<std::size_t>(host_concurrency_, 4);
            const auto limit = siblings ? max_lanes :
                std::min(max_lanes, std::size_t { execution::NativeDispatch::capacity });
            auto processor = leader;
            std::size_t missed = 0;
            while (batch.size() < limit && missed < width && scheduler.runnable_count()) {
                processor = (processor + 1) % width;
                ++missed;
                const auto peer = scheduler.peek_matching_for_processor(processor,
                    [&](XnuThreadId candidate) {
                        if (siblings)
                            return candidate.process == thread->process &&
                                first->native_compute_credits[candidate.thread] != 0;
                        const auto* other = runtimes_by_pid.find(candidate.process);
                        return other && other != first && !other->pending_exec &&
                            !other->kernel->process().exited &&
                            eligible(*other, candidate.thread) &&
                            !other->memory->native_has_writable_aliases() &&
                            std::ranges::none_of(batch, [&](const auto& slice) {
                                return runtimes_by_pid.find(slice.thread.process)->memory == other->memory;
                            });
                    });
                if (!peer)
                    continue;
                if (!siblings && coordinator.ensure_channels(batch.size() + 1) <= batch.size())
                    break;
                if (admit_one(scheduler, *peer, batch, processor))
                    missed = 0;
            }
        };
        if (first->native_compute_credits[thread->thread] && scheduler.process_runnable_count(thread->process))
            admit_peers(true);
        if (batch.size() == 1 && !first->memory->native_has_writable_aliases())
            admit_peers(false);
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

    void run(GuestExecutionCoordinator& coordinator,
        std::span<GuestExecutionRequest*> requests, Runtime* shared_vm,
        const std::function<void()>& service_host, bool control_lane = false)
    {
        for (std::size_t i = 0; i < requests.size(); ++i) {
            requests[i]->host_channel = shared_vm ? 0 : i;
            requests[i]->native_dispatch = &dispatch_[i];
        }
        if (!shared_vm) {
            ++parallel_host_batches_;
            peak_vms_ = std::max(peak_vms_, requests.size());
            for (auto* request : requests)
                request->host_slice_budget = std::min(request->host_slice_budget,
                    std::chrono::nanoseconds { 2'000'000 });
            if (control_lane)
                coordinator.run_with_control_lane(requests, service_host);
            else
                coordinator.run(requests, service_host);
            return;
        }

        // All threads in this VM borrow the leader's lease for one RUN.
        // Unmapped entries, legacy helpers and unretired fault instructions
        // resume on their own Cpu, with the ordinary per-thread pager scope.
        auto& leader = *requests.front();
        if (requests.size() == 1) {
            // A singleton owns the whole VM. Keep the command loop on its
            // leader instead of waking another pthread on each Mach switch.
            // Concurrent requests still need distinct carrier slots.
            dispatch_.front().slot = 0;
            coordinator.run_on_control_owner(leader, service_host);
            return;
        }
        auto& dispatch = dispatch_.front();
        peers_.clear();
        for (std::size_t i = 1; i < requests.size(); ++i)
            peers_.push_back({ requests[i]->cpu->capture_thread_state(),
                dispatch_[i].background, dispatch_[i].slot, &dispatch_[i].entry });
        // RUN_SLOTS installs one immutable task view for the whole group.
        if (std::ranges::any_of(peers_, [](const auto& peer) { return !peer.entry->view; }))
            dispatch.entry.view.reset();
        if (dispatch.entry.view) {
            dispatch.entry.view->thread_self_id = 0;
            dispatch.entry.view->has_signal_mask = 0;
        }
        dispatch.peers = peers_;
        using Clock = std::chrono::steady_clock;
        const auto deadline = std::min(leader.host_deadline,
            Clock::now() + leader.host_slice_budget);
        coordinator.run_on_control_owner(leader, service_host);
        if (dispatch.peers_run) {
            ++parallel_host_batches_;
            ++shared_vm_batches_;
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
                dispatch_[i].watchdog_expired = true;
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
            const auto distance = (peer.slot + maximum_guest_threads -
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
            (peers_[first_retry].slot + 1U) % maximum_guest_threads;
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

    // Read after the execution lanes join, at the same control boundaries
    // as the display window. Logical HLE calls need not cause runner exits.
    void begin_display_window()
    {
        window_entries_ = runner_entries_;
        window_exits_ = runner_exits_;
        window_calls_ = register_calls_;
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
            std::to_string(parallel_host_batches_) + " peak-vms=" + std::to_string(peak_vms_));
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

    Output& output_;
    std::vector<std::optional<XnuThreadId>> processor_threads_;
    std::vector<execution::NativeTurnTiming> timings_;
    const std::size_t host_concurrency_;
    std::vector<execution::NativeDispatch> dispatch_;
    std::vector<execution::NativePeer> peers_;
    std::uint64_t unix_calls_ {}, fast_traps_ {}, runner_entries_ {}, runner_exits_ {};
    std::uint64_t register_calls_ {}, window_entries_ {}, window_exits_ {}, window_calls_ {};
    std::uint64_t service_calls_ {}, empty_polls_ {};
    unsigned panel_retries_ { };
    unsigned peak_threads_ { 1 };
    std::size_t peak_vms_ { 1 };
    std::uint64_t shared_vm_batches_ { };
    std::size_t next_processor_ { };
    std::uint64_t parallel_host_batches_ { };
    std::uint64_t low_address_assisted_instructions_ { };
};

} // namespace ilemu::runtime_detail
