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
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace ilemu::runtime_detail {

class NativeProcessRuntime {
public:
    // A coordinator channel owns an address-space lease. Inside it the
    // helper can run several Linux threads on the very same page mappings.
    static std::size_t host_channels(unsigned concurrency)
    {
        return std::clamp(concurrency, 1U, 2U);
    }

    static constexpr auto checkpoint_interval = std::chrono::milliseconds { 4 };
    static constexpr auto headless_stop_poll = std::chrono::milliseconds { 20 };

    NativeProcessRuntime(Output& output, std::size_t processor_count, unsigned concurrency)
        : output_ { output }, processor_threads_(processor_count),
          thread_limit_(std::clamp(concurrency, 1U, execution::NativeDispatch::capacity)) { }

    // A local exclusive reservation belongs to the virtual processor.
    // Returning to an older processor after migration is also a switch.
    bool switch_thread(XnuThreadId thread, std::size_t processor, bool parallel) noexcept
    {
        auto& previous = processor_threads_[processor];
        // A batch may resume on a different helper thread even when the
        // virtual processor number stays the same.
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

    // The compatibility scheduler owns guest thread state and affinity.
    void admit(XnuScheduler& scheduler, std::optional<XnuThreadId>& handoff,
        GuestDispatchPolicy& dispatch_policy, const GuestDispatchObservation& observation,
        const RuntimeIndex& runtimes_by_pid,
        std::span<const std::unique_ptr<Runtime>> runtimes,
        std::vector<XnuScheduledSlice>& batch)
    {
        auto thread = std::exchange(handoff, std::nullopt);
        const auto handoff_info = thread ? scheduler.info(*thread) : std::nullopt;
        if (!handoff_info || handoff_info->state != XnuThreadState::Runnable)
            thread = dispatch_policy.choose_native_thread(scheduler, observation);
        if (!thread)
            return;
        if (!admit_one(scheduler, *thread, batch) || observation.debugger_thread ||
            scheduler.runnable_count() == 0)
            return;

        const auto* first = runtimes_by_pid.find(thread->process);
        if (!first || first->pending_exec)
            return;

        // A Mach processor number identifies the guest context for traps.
        // It does not limit how many user threads Linux may run. Reserve
        // siblings in FIFO order so a busy main thread cannot starve them.
        const auto count = std::min(thread_limit_,
            scheduler.process_runnable_count(thread->process));
        while (batch.size() < count) {
            const auto peer = scheduler.oldest_runnable_thread(thread->process);
            if (!peer || !admit_one(scheduler, *peer, batch))
                break;
        }
        // Cold page repair and short RPC bursts are faster with direct
        // dispatch. Overlap independent VMs only after both have actually
        // consumed a watchdog interval in native code.
        if (batch.size() > 1 || thread_limit_ == 1 ||
            first->native_compute_thread != thread->thread ||
            first->memory->native_has_writable_aliases())
            return;

        // Separate helpers own separate snapshots. Only overlap address
        // spaces that cannot race each other's writable aliases.
        compute_threads_.clear();
        for (const auto& runtime : runtimes) {
            const auto& process = runtime->kernel->process();
            if (runtime->native_compute_thread && process.pid != thread->process &&
                !process.exited && !runtime->pending_exec && runtime->memory.get() != first->memory.get() &&
                !runtime->memory->native_has_writable_aliases())
                compute_threads_.push_back({ process.pid, *runtime->native_compute_thread });
        }
        if (const auto ready = scheduler.oldest_runnable_thread(
                std::span<const XnuThreadId> { compute_threads_ }))
            admit_one(scheduler, *ready, batch);
    }

    void run(GuestExecutionCoordinator& coordinator,
        std::span<GuestExecutionRequest*> requests, bool same_address_space,
        const std::function<void()>& service_host)
    {
        for (std::size_t i = 0; i < requests.size(); ++i)
            requests[i]->native_dispatch = &dispatch_[i];
        if (!same_address_space) {
            ++parallel_host_batches_;
            coordinator.run(requests, service_host);
            return;
        }

        // All threads in this VM borrow the leader's lease for one RUN.
        // Unmapped entries, legacy helpers and unretired fault instructions
        // resume on their own Cpu, with the ordinary per-thread pager scope.
        auto& leader = *requests.front();
        auto& dispatch = dispatch_.front();
        dispatch.peers = std::span(peers_).first(requests.size() - 1);
        for (std::size_t i = 1; i < requests.size(); ++i)
            peers_[i - 1] = { requests[i]->cpu->capture_thread_state(), dispatch_[i].background };
        coordinator.run_on_control_owner(leader, service_host);
        if (leader.error)
            return;
        if (dispatch.peers_run) {
            ++parallel_host_batches_;
            ++shared_vm_batches_;
            peak_threads_ = std::max(peak_threads_, dispatch.peers_run + 1);
        }
        for (std::size_t i = 1; i < requests.size(); ++i) {
            auto& request = *requests[i];
            auto& peer = peers_[i - 1];
            using Stop = execution::NativePeer::Stop;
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
            // A spinning leader may already have reached the common event
            // deadline. Give cold peers a bounded opportunity to fault in
            // their first instruction even if their guest priority is lower.
            request.host_channel = 0;
            request.host_deadline = std::max(request.host_deadline,
                std::chrono::steady_clock::now() + std::chrono::microseconds { 250 });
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

    void report() const
    {
        output_.marker("[native-a32] parallel-host-batches=" +
            std::to_string(parallel_host_batches_));
        output_.marker("[native-a32] shared-vm-batches=" + std::to_string(shared_vm_batches_) +
            " peak-threads=" + std::to_string(peak_threads_));
        output_.marker("[native-a32] low-address-assisted-instructions=" +
            std::to_string(low_address_assisted_instructions_));
    }

private:
    bool admit_one(XnuScheduler& scheduler, XnuThreadId thread,
        std::vector<XnuScheduledSlice>& batch)
    {
        const auto info = scheduler.info(thread);
        if (!info)
            return false;
        const auto processor = info->bound_processor.value_or(next_processor_);
        const auto scheduled = scheduler.reserve_native_slice(processor, thread);
        if (!scheduled)
            return false;
        dispatch_[batch.size()] = {
            .background = info->scheduled_priority < xnu::scheduler::default_base_priority,
        };
        next_processor_ = (processor + 1U) % processor_threads_.size();
        batch.push_back(*scheduled);
        return true;
    }

    Output& output_;
    std::vector<std::optional<XnuThreadId>> processor_threads_;
    std::vector<XnuThreadId> compute_threads_;
    const std::size_t thread_limit_;
    std::array<execution::NativeDispatch, execution::NativeDispatch::capacity> dispatch_;
    std::array<execution::NativePeer, execution::NativeDispatch::capacity - 1> peers_;
    unsigned peak_threads_ { 1 };
    std::uint64_t shared_vm_batches_ { };
    std::size_t next_processor_ { };
    std::uint64_t parallel_host_batches_ { };
    std::uint64_t low_address_assisted_instructions_ { };
};

} // namespace ilemu::runtime_detail
