// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Implement Mach semaphore waits, signals and scheduler handoffs.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/kern/sync_sema.c

#include "transport/message_trace.hpp"
#include "mach/bootstrap_mig_ids.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "network/darwin_network_abi.hpp"
#include "kernel/darwin_resource_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "kernel/kernel.hpp"
#include "kernel/kernel_clock.hpp"
#include "kernel/kernel_iokit.hpp"
#include "kernel/kernel_mach_ipc.hpp"
#include "kernel/kernel_network.hpp"
#include "kernel/mach_clock_abi.hpp"
#include "mach/mach_host_mig_ids.hpp"
#include "mach/mach_port_mig_ids.hpp"
#include "kernel/mach_scheduler_abi.hpp"
#include "kernel/mach_thread_policy_abi.hpp"
#include "mach/mig_wire_abi.hpp"
#include "mach/task_mig_ids.hpp"
#include "mach/thread_act_mig_ids.hpp"
#include "mach/vm_map_mig_ids.hpp"
#include "mach/xnu_mig_adapter.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <limits>
#include <span>
#include <sstream>
#include <string_view>
#include <utility>
#include <vector>

#include "support.hpp"

namespace ilemu {
namespace {

    constexpr std::uint32_t maximum_semaphore_wait_traces = 128;

} // namespace

using namespace mach_support;

std::optional<std::pair<std::uint32_t, std::uint32_t>>
mach_support::signal_one_semaphore_locked(KernelSharedState& state,
    SemaphoreState& semaphore, bool prepost)
{
    if (!semaphore.waiters.empty()) {
        const auto waiter = semaphore.waiters.front();
        state.semaphore_wakeups.insert(waiter);
        state.note_task_wait_locked(waiter.first);
        semaphore.waiters.pop_front();
        return waiter;
    }
    if (prepost)
        ++semaphore.count;
    return std::nullopt;
}

std::optional<CompatibilityKernel::SchedulerYieldRequest>
CompatibilityKernel::consume_scheduler_yield(std::size_t processor_id)
{
    const auto request = scheduler_yields_.find(processor_id);
    if (request == scheduler_yields_.end())
        return std::nullopt;
    auto result = request->second;
    scheduler_yields_.erase(request);
    return result;
}

std::optional<XnuThreadId> CompatibilityKernel::consume_scheduler_handoff(
    std::size_t processor_id)
{
    const auto handoff = scheduler_handoffs_.find(processor_id);
    if (handoff == scheduler_handoffs_.end())
        return std::nullopt;
    const auto result = handoff->second;
    scheduler_handoffs_.erase(handoff);
    return result;
}

std::uint32_t CompatibilityKernel::signal_semaphore_object_locked(
    std::uint32_t object, bool all, bool prepost,
    std::optional<WokenThread>* woken_thread,
    std::vector<WokenThread>* woken_threads)
{
    const auto semaphore = shared_state_->mach_semaphores.find(object);
    if (semaphore == shared_state_->mach_semaphores.end()) {
        return 4; // KERN_INVALID_ARGUMENT
    }
    const bool waking = !semaphore->second.waiters.empty();
    const auto result = signal_semaphore_state_locked(
        semaphore->second, all, prepost, woken_thread, woken_threads);
    // Publish under mach_mutex, before the scheduler handoff. A JIT waiter
    // either observes the new object generation or receives a dirty bit.
    if (waking && shared_state_->io_object_generation)
        shared_state_->mach_queue_generation.note_enqueue(object);
    return result;
}

SemaphoreState* CompatibilityKernel::pending_semaphore_state_locked(
    const PendingSemaphoreWait& pending)
{
    if (pending.posix_semaphore)
        return pending.posix_semaphore.get();
    const auto semaphore = shared_state_->mach_semaphores.find(pending.semaphore);
    return semaphore == shared_state_->mach_semaphores.end()
        ? nullptr : &semaphore->second;
}

std::uint32_t CompatibilityKernel::signal_semaphore_state_locked(
    SemaphoreState& semaphore, bool all, bool prepost,
    std::optional<WokenThread>* woken_thread,
    std::vector<WokenThread>* woken_threads)
{
    auto& waiters = semaphore.waiters;
    const bool wake_posix = !waiters.empty() && semaphore.io_object_id;
    if (all) {
        if (woken_threads)
            woken_threads->reserve(waiters.size());
        for (const auto& waiter : waiters) {
            shared_state_->semaphore_wakeups.insert(waiter);
            if (woken_threads)
                woken_threads->push_back(waiter);
        }
        waiters.clear();
        // semaphore_signal_all never leaves a prepost behind.
        semaphore.count = 0;
    } else {
        const auto waiter =
            signal_one_semaphore_locked(*shared_state_, semaphore, prepost);
        if (waiter && woken_thread)
            *woken_thread = waiter;
    }
    if (wake_posix)
        shared_state_->note_io_object_transition(semaphore.io_object_id);
    return 0;
}

std::uint32_t CompatibilityKernel::signal_semaphore_locked(std::uint32_t name,
    bool all, bool prepost, std::optional<WokenThread>* woken_thread,
    std::vector<WokenThread>* woken_threads)
{
    const auto object = resolve_name_with_right(
        *shared_state_, process_.pid, name, xnu::ipc::Right::Send);
    return object ? signal_semaphore_object_locked(
                        *object, all, prepost, woken_thread, woken_threads)
                  : 4U; // KERN_INVALID_ARGUMENT
}

std::uint32_t CompatibilityKernel::signal_semaphore_thread_locked(
    std::uint32_t semaphore_name, std::uint32_t thread_name,
    std::optional<WokenThread>* woken_thread)
{
    constexpr std::uint32_t kern_invalid_argument = 4;
    constexpr std::uint32_t kern_not_waiting = 48;
    const auto semaphore_object = resolve_name_with_right(
        *shared_state_, process_.pid, semaphore_name, xnu::ipc::Right::Send);
    if (!semaphore_object)
        return kern_invalid_argument;
    const auto semaphore =
        shared_state_->mach_semaphores.find(*semaphore_object);
    if (semaphore == shared_state_->mach_semaphores.end())
        return kern_invalid_argument;

    std::optional<std::pair<std::uint32_t, std::uint32_t>> target;
    if (thread_name != xnu::ipc::null_name) {
        const auto thread_object = resolve_name_with_right(*shared_state_,
            process_.pid, thread_name, xnu::ipc::Right::Send);
        if (!thread_object)
            return kern_invalid_argument;
        target = find_thread_owner(*shared_state_, *thread_object);
        if (!target)
            return kern_invalid_argument;
    }

    auto& waiters = semaphore->second.waiters;
    const auto waiter = target
                            ? std::find(waiters.begin(), waiters.end(), *target)
                            : waiters.begin();
    if (waiter == waiters.end())
        return kern_not_waiting;
    shared_state_->semaphore_wakeups.insert(*waiter);
    if (woken_thread)
        *woken_thread = *waiter;
    waiters.erase(waiter);
    if (shared_state_->io_object_generation)
        shared_state_->mach_queue_generation.note_enqueue(*semaphore_object);
    return 0;
}

void CompatibilityKernel::wake_thread_and_maybe_preempt(
    Cpu& cpu, const std::optional<WokenThread>& thread)
{
    if (!thread)
        return;
    if (thread->first == process_.pid)
        note_local_io_event_transition_locked();
    else
        shared_state_->note_io_event_transition();
    if (!thread_wake_handler_)
        return;
    const auto wake_result =
        thread_wake_handler_(thread->first, thread->second);
    if (wake_result.preemption_needed && scheduler_preemption_query_ &&
        scheduler_preemption_query_(cpu.processor_id())) {
        // The wake happened in the active CPU's HLE/SVC dispatch. Request the
        // same AST boundary used by thread creation and policy changes; the
        // main loop will complete the target's pending wait before dispatching
        // it.
        cpu.request_guest_preemption();
    }
}

void CompatibilityKernel::wake_threads_and_maybe_preempt(
    Cpu& cpu, std::span<const WokenThread> threads)
{
    // Polling consumers observe readiness even without a scheduler callback.
    if (threads.empty())
        return;
    const bool process_local = std::all_of(threads.begin(), threads.end(),
        [this](const WokenThread& thread) { return thread.first == process_.pid; });
    if (process_local)
        note_local_io_event_transition_locked();
    else
        shared_state_->note_io_event_transition();
    if (!thread_wake_handler_)
        return;
    bool preemption_needed = false;
    for (const auto& [process, processor] : threads) {
        preemption_needed |=
            thread_wake_handler_(process, processor).preemption_needed;
    }
    if (preemption_needed && scheduler_preemption_query_ &&
        scheduler_preemption_query_(cpu.processor_id())) {
        // The wake happened in the active CPU's HLE/SVC dispatch. Request the
        // same AST boundary used by thread creation and policy changes; the
        // main loop will complete the target's pending wait before dispatching
        // it.
        cpu.request_guest_preemption();
    }
}

void CompatibilityKernel::wait_on_semaphore(Cpu& cpu, std::uint32_t wait_name,
    std::uint32_t signal_name, std::optional<std::uint64_t> timeout_interval,
    bool bsd_result)
{
    constexpr std::uint32_t kern_invalid_argument = 4;
    std::optional<std::uint32_t> wait_object;
    std::optional<std::uint32_t> signal_object;
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        wait_object = resolve_name_with_right(
            *shared_state_, process_.pid, wait_name, xnu::ipc::Right::Send);
        signal_object =
            signal_name == 0
                ? std::optional<std::uint32_t> { }
                : resolve_name_with_right(*shared_state_, process_.pid,
                      signal_name, xnu::ipc::Right::Send);
    }
    if (!wait_object || (signal_name != 0 && !signal_object)) {
        if (bsd_result) {
            bsd_error(cpu, darwin::error::invalid_argument);
        } else {
            cpu.registers()[0] = kern_invalid_argument;
        }
        return;
    }
    wait_on_semaphore_object(cpu, *wait_object, signal_object, timeout_interval,
        bsd_result, wait_name,
        signal_name == 0 ? std::nullopt
                         : std::optional<std::uint32_t> { signal_name });
}

void CompatibilityKernel::wait_on_semaphore_object(Cpu& cpu,
    std::uint32_t wait_object, std::optional<std::uint32_t> signal_object,
    std::optional<std::uint64_t> timeout_interval, bool bsd_result,
    std::uint32_t wait_trace_identifier,
    std::optional<std::uint32_t> signal_trace_identifier,
    std::shared_ptr<SemaphoreState> posix_semaphore)
{
    constexpr std::uint32_t kern_invalid_argument = 4;
    constexpr std::uint32_t kern_operation_timed_out = 49;
    std::uint32_t result = 0;
    bool blocked = false;
    std::optional<WokenThread> woken_thread;
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        auto* wait = posix_semaphore.get();
        if (!wait) {
            const auto entry = shared_state_->mach_semaphores.find(wait_object);
            if (entry != shared_state_->mach_semaphores.end())
                wait = &entry->second;
        }
        if (!wait ||
            (signal_object &&
                !shared_state_->mach_semaphores.contains(*signal_object))) {
            result = kern_invalid_argument;
        } else if (wait->count > 0) {
            --wait->count;
        } else if (timeout_interval && *timeout_interval == 0) {
            result = kern_operation_timed_out;
        } else {
            const auto processor =
                static_cast<std::uint32_t>(cpu.processor_id());
            if (posix_semaphore && shared_state_->io_object_generation && !wait->io_object_id)
                wait->io_object_id = allocate_io_object_id();
            wait->waiters.emplace_back(process_.pid, processor);
            pending_semaphore_waits_[cpu.processor_id()] =
                PendingSemaphoreWait { wait_object, cpu.processor_id(),
                    timeout_interval
                        ? std::optional<std::uint64_t> { shared_state_->clock
                                                             .now() +
                                                         *timeout_interval }
                        : std::nullopt,
                    bsd_result, std::move(posix_semaphore) };
            blocked = true;
        }
        // XNU performs the paired signal even when a nonblocking wait times
        // out. pthread condition waits rely on this signal to release their
        // mutex; suppressing it strands the subsequent mutex reacquisition.
        if ((result == 0 || result == kern_operation_timed_out) && signal_object) {
            const auto signal_result = signal_semaphore_object_locked(
                *signal_object, false, true, &woken_thread);
            if (signal_result != 0)
                result = signal_result;
        }
    }

    wake_thread_and_maybe_preempt(cpu, woken_thread);

    if (result != 0) {
        if (bsd_result) {
            bsd_error(cpu, result == kern_operation_timed_out
                               ? 60U
                               : darwin::error::invalid_argument);
        } else {
            cpu.registers()[0] = result;
        }
        return;
    }
    if (!blocked) {
        if (bsd_result)
            bsd_success(cpu, 0);
        else
            cpu.registers()[0] = 0;
        return;
    }
    process_.waiting_for_events = true;
    if (mach_transport::flow_for_process(*shared_state_, process_.pid)) {
        output_.line("[perf] semaphore-flow phase=wait pid=" + std::to_string(process_.pid) +
            " cpu=" + std::to_string(cpu.processor_id()) + " object=" + std::to_string(wait_object) +
            " time-ns=" + std::to_string(mach_transport::flow_timestamp()) +
            " interval=" + std::to_string(timeout_interval.value_or(0U)));
    }
    if (semaphore_wait_trace_count_ < maximum_semaphore_wait_traces) {
        output_.write(
            "[semaphore] wait pid=" + std::to_string(process_.pid) +
            " cpu=" + std::to_string(cpu.processor_id()) +
            " sem=" + std::to_string(wait_trace_identifier) +
            (signal_trace_identifier
                    ? " signal=" + std::to_string(*signal_trace_identifier)
                    : std::string { }) +
            "\n");
        ++semaphore_wait_trace_count_;
    }
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
}

} // namespace ilemu
