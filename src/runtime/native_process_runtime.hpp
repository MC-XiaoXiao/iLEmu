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
    static constexpr std::size_t max_host_lanes = 6;
    static constexpr auto cross_vm_interval = std::chrono::milliseconds { 2 };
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

    // The compatibility scheduler owns guest thread state and affinity.
    template<class Score = std::nullptr_t>
    void admit(XnuScheduler& scheduler, GuestExecutionCoordinator& coordinator,
        std::optional<XnuThreadId>& handoff,
        GuestDispatchPolicy& dispatch_policy, const GuestDispatchObservation& observation,
        const RuntimeIndex& runtimes_by_pid,
        std::vector<XnuScheduledSlice>& batch, bool interactive_window = false,
        bool interactive_slack = false, bool near_deadline = false, Score score = nullptr)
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
            near_deadline || (interactive_window && !interactive_slack) ||
            processor_threads_.size() == 1 ||
            observation.debugger_thread ||
            scheduler.runnable_count() == 0)
            return;

        const auto* first = runtimes_by_pid.find(thread->process);
        if (!first || first->pending_exec || first->kernel->process().exited)
            return;

        const auto limit = std::min<std::size_t>(host_concurrency_,
            interactive_window ? 2 : max_host_lanes);
        if (batch.size() >= limit)
            return;
        const bool siblings = !interactive_window && first->native_compute_credits[thread->thread];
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
        boost::container::small_vector<Peer, 4> shared;
        scheduler.for_each_runnable_candidate([&](const auto& candidate, auto bound) {
            const auto pid = candidate.thread.process;
            Peer current { candidate, bound };
            if (pid == thread->process) {
                if (siblings && first->native_compute_credits[candidate.thread.thread]) {
                    shared.insert(std::lower_bound(shared.begin(), shared.end(), current, better), current);
                    if (shared.size() > 3)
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
        });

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

    void run(GuestExecutionCoordinator& coordinator,
        std::span<GuestExecutionRequest*> requests, Runtime* shared_vm, std::size_t group_size,
        const std::function<void()>& service_host, bool control_lane = false)
    {
        // Admission keeps siblings contiguous. Publish exactly one request
        // per address space, even when the first RUN has several slots.
        std::array<GuestExecutionRequest*, max_host_lanes> lanes;
        std::size_t count = 0;
        for (std::size_t i = 0; i < requests.size(); ++i) {
            const bool sibling = i && i < group_size;
            requests[i]->host_channel = sibling ? 0 : count;
            requests[i]->native_dispatch = &dispatch_[i];
            if (!sibling)
                lanes[count++] = requests[i];
        }
        const auto execute = [&] {
            if (count == 1) {
                coordinator.run_on_control_owner(*requests.front(), service_host);
                return;
            }
            ++parallel_host_batches_;
            peak_vms_ = std::max(peak_vms_, count);
            window_peak_vms_ = std::max(window_peak_vms_, count);
            auto window = std::span(lanes).first(count);
            if (control_lane)
                coordinator.run_with_control_lane(window, service_host);
            else
                coordinator.run(window, service_host);
        };
        if (count > 1) {
            const auto end = std::chrono::steady_clock::now() + cross_vm_interval;
            for (auto* request : requests) {
                request->host_slice_budget = std::min(request->host_slice_budget,
                    std::chrono::nanoseconds { cross_vm_interval });
                request->host_deadline = std::min(request->host_deadline, end);
            }
        }
        requests = requests.first(group_size);
        // All threads in this VM borrow the leader's lease for one RUN.
        // Unmapped entries, legacy helpers and unretired fault instructions
        // resume on their own Cpu, with the ordinary per-thread pager scope.
        auto& leader = *requests.front();
        if (requests.size() == 1) {
            // A singleton owns the whole VM. Keep the command loop on its
            // leader instead of waking another pthread on each Mach switch.
            // Concurrent requests still need distinct carrier slots.
            if (count == 1)
                dispatch_.front().slot = 0;
            execute();
            return;
        }
        auto& dispatch = dispatch_.front();
        peers_.clear();
        for (std::size_t i = 1; i < requests.size(); ++i)
            peers_.push_back({ requests[i]->cpu->capture_thread_state(),
                dispatch_[i].background, dispatch_[i].slot, &dispatch_[i].entry });
        dispatch.peers = peers_;
        using Clock = std::chrono::steady_clock;
        const auto deadline = std::min(leader.host_deadline,
            Clock::now() + leader.host_slice_budget);
        execute();
        if (dispatch.peers_run) {
            if (count == 1)
                ++parallel_host_batches_;
            ++shared_vm_batches_;
            peak_threads_ = std::max(peak_threads_, dispatch.peers_run + 1);
            window_peak_threads_ = std::max(window_peak_threads_, dispatch.peers_run + 1);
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
                // RUN_SLOTS records all exits on its leader. Attribute each
                // peer stop to its own thread before updating compute credit.
                if (dispatch.svc_exits) {
                    --dispatch.svc_exits;
                    ++dispatch_[i].svc_exits;
                }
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

    // Read after the execution lanes join, at the same control boundaries
    // as the display window. Logical HLE calls need not cause runner exits.
    void begin_display_window()
    {
        window_peak_vms_ = window_peak_threads_ = 1;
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
            " register-calls=" + std::to_string(register_calls_ - window_calls_));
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
