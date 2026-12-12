/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "process.hpp"
#include "execution/native_a32_error.hpp"
#include "foundation/execution_memory.hpp"
#include "foundation/output.hpp"
#include "mach/guest_dispatch_policy.hpp"

#include <algorithm>
#include <bitset>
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
    // A single guest CPU runs on the control owner with immediate SVC
    // dispatch. Independent address spaces can overlap on a second CPU.
    static constexpr std::size_t host_channels(std::size_t processor_count)
    {
        return std::min(processor_count, std::size_t { 2 });
    }

    static constexpr auto checkpoint_interval = std::chrono::milliseconds { 2 };
    static constexpr auto headless_stop_poll = std::chrono::milliseconds { 20 };

    NativeProcessRuntime(Output& output, std::size_t processor_count)
        : output_ { output }, processor_threads_(processor_count) { }

    // A local exclusive reservation belongs to the virtual processor.
    // Returning to an older processor after migration is also a switch.
    bool switch_thread(XnuThreadId thread, std::size_t processor) noexcept
    {
        auto& previous = processor_threads_[processor];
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
        const auto processor_count = processor_threads_.size();
        const auto limit = host_channels(processor_count);
        std::bitset<maximum_virtual_processors> occupied;
        if (!admit_one(scheduler, *thread, processor_count, occupied, batch))
            return;

        if (batch.size() == limit)
            return;

        // A native lease copies its pages to the helper. A live writable
        // alias might otherwise diverge during two concurrent RUNs.
        const auto* first = runtimes_by_pid.find(thread->process);
        if (!first || first->memory->native_has_writable_aliases()) {
            return;
        }
        eligible_processes_.clear();
        for (const auto& runtime : runtimes) {
            const auto& process = runtime->kernel->process();
            if (process.pid != thread->process && !process.exited &&
                runtime->memory.get() != first->memory.get() &&
                !runtime->memory->native_has_writable_aliases()) {
                eligible_processes_.push_back(process.pid);
            }
        }
        while (batch.size() < limit) {
            const auto ready = scheduler.oldest_runnable_thread(
                std::span<const std::uint32_t> { eligible_processes_ });
            if (!ready)
                break;
            std::erase(eligible_processes_, ready->process);
            admit_one(scheduler, *ready, processor_count, occupied, batch);
        }
    }

    void record_host_batch(std::size_t size)
    {
        if (size > 1U)
            ++parallel_host_batches_;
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
        output_.marker("[native-a32] low-address-assisted-instructions=" +
            std::to_string(low_address_assisted_instructions_));
    }

private:
    bool admit_one(XnuScheduler& scheduler, XnuThreadId thread,
        std::size_t processor_count, std::bitset<maximum_virtual_processors>& occupied,
        std::vector<XnuScheduledSlice>& batch)
    {
        const auto info = scheduler.info(thread);
        if (!info)
            return false;
        auto processor = info->bound_processor.value_or(next_processor_);
        if (info->bound_processor && occupied.test(processor))
            return false;
        while (occupied.test(processor))
            processor = (processor + 1U) % processor_count;
        const auto scheduled = scheduler.reserve_native_slice(processor, thread);
        if (!scheduled)
            return false;
        occupied.set(processor);
        next_processor_ = (processor + 1U) % processor_count;
        batch.push_back(*scheduled);
        return true;
    }

    Output& output_;
    std::vector<std::optional<XnuThreadId>> processor_threads_;
    std::vector<std::uint32_t> eligible_processes_;
    std::size_t next_processor_ { };
    std::uint64_t parallel_host_batches_ { };
    std::uint64_t low_address_assisted_instructions_ { };
};

} // namespace ilemu::runtime_detail
