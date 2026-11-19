// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "kernel/mach_clock_abi.hpp"
#include "mach/support.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace ilemu {

namespace {
    namespace mach = darwin::mach;
    namespace error = darwin::error;
    namespace ipc = xnu::ipc;

    using mach::clock::nanoseconds_per_second;
    constexpr std::uint32_t kern_not_waiting = 48;

    // Split the conversion to avoid overflowing when the guest asks for the
    // longest timeout representable in mach_timespec_t.
    std::uint64_t time_to_ticks(
        std::uint64_t nanoseconds, std::uint64_t frequency)
    {
        return (nanoseconds / nanoseconds_per_second) * frequency +
               ((nanoseconds % nanoseconds_per_second) * frequency +
                   nanoseconds_per_second - 1U) /
                   nanoseconds_per_second;
    }

    std::uint32_t bsd_wait_error(std::uint32_t result, bool truncated)
    {
        switch (result) {
        case mach::success:
            return truncated ? error::interrupted : 0;
        case mach::aborted:
            return error::interrupted;
        case mach::operation_timed_out:
            return error::timed_out;
        default:
            return error::invalid_argument;
        }
    }

    std::optional<std::uint32_t> semaphore_object_locked(
        KernelSharedState& state, std::uint32_t pid, std::uint32_t name)
    {
        const auto object = mach_support::resolve_name_with_right(
            state, pid, name, ipc::Right::Send);
        return object && state.mach_semaphores.contains(*object) ? object
                                                                 : std::nullopt;
    }
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::bsd_semwait_signal(
    Cpu64& cpu, const Arguments& args)
{
    std::optional<std::uint64_t> timeout;
    bool truncated = false;
    if (static_cast<std::uint32_t>(args[2]) != 0U) {
        auto seconds = args[4];
        auto nanoseconds = static_cast<std::uint32_t>(args[5]);
        if (seconds > std::numeric_limits<std::uint32_t>::max()) {
            seconds = std::numeric_limits<std::uint32_t>::max();
            nanoseconds = 0;
            truncated = true;
        }
        if (nanoseconds >= nanoseconds_per_second)
            return ReturnValue::failure(error::invalid_argument);
        auto duration = seconds * nanoseconds_per_second + nanoseconds;
        if (static_cast<std::uint32_t>(args[3]) == 0U) {
            const auto wall_time = shared_state_->clock.wall_time();
            duration = duration > wall_time ? duration - wall_time : 0U;
        }
        timeout = time_to_ticks(duration, cpu.counter_frequency());
    }
    std::lock_guard lock { shared_state_->mach_mutex };
    const auto result =
        wait_semaphore_locked(static_cast<std::uint32_t>(args[0]),
            static_cast<std::uint32_t>(args[1]), timeout, cpu.counter_ticks(),
            true, truncated);
    return ReturnValue::failure(
        thread_blocked_ ? 0U : bsd_wait_error(result, truncated));
}

std::uint32_t Arm64DarwinKernel::mach_semaphore_trap(
    Cpu64& cpu, std::uint32_t trap, const Arguments& args)
{
    const auto name = static_cast<std::uint32_t>(args[0]);
    if (trap >= 36U) {
        const auto signal = trap == 37U || trap == 39U;
        std::optional<std::uint64_t> timeout;
        if (trap >= 38U) {
            const auto seconds =
                static_cast<std::uint32_t>(args[signal ? 2U : 1U]);
            const auto nanoseconds =
                static_cast<std::uint32_t>(args[signal ? 3U : 2U]);
            if (nanoseconds >= nanoseconds_per_second)
                return mach::invalid_value;
            timeout =
                time_to_ticks(seconds * nanoseconds_per_second + nanoseconds,
                    cpu.counter_frequency());
        }
        return wait_semaphore_locked(name,
            signal ? static_cast<std::uint32_t>(args[1]) : ipc::null_name,
            timeout, cpu.counter_ticks(), false);
    }

    const auto object =
        semaphore_object_locked(*shared_state_, process_->pid, name);
    if (!object)
        return mach::invalid_argument;
    auto& semaphore = shared_state_->mach_semaphores.at(*object);
    if (trap == 33U) {
        static_cast<void>(mach_support::signal_one_semaphore_locked(
            *shared_state_, semaphore, true));
    } else if (trap == 34U) {
        shared_state_->semaphore_wakeups.insert(
            semaphore.waiters.begin(), semaphore.waiters.end());
        semaphore.waiters.clear();
        semaphore.count = 0;
    } else {
        auto waiter = semaphore.waiters.begin();
        const auto thread_name = static_cast<std::uint32_t>(args[1]);
        if (thread_name != ipc::null_name) {
            const auto thread_object = mach_support::resolve_name_with_right(
                *shared_state_, process_->pid, thread_name, ipc::Right::Send);
            const auto owner = thread_object
                                   ? mach_support::find_thread_owner(
                                         *shared_state_, *thread_object)
                                   : std::nullopt;
            if (!owner)
                return mach::invalid_argument;
            waiter = std::find(
                semaphore.waiters.begin(), semaphore.waiters.end(), *owner);
        }
        if (waiter == semaphore.waiters.end())
            return kern_not_waiting;
        shared_state_->semaphore_wakeups.insert(*waiter);
        semaphore.waiters.erase(waiter);
    }
    shared_state_->note_io_event_transition();
    return mach::success;
}

std::uint32_t Arm64DarwinKernel::wait_semaphore_locked(std::uint32_t wait_name,
    std::uint32_t signal_name, std::optional<std::uint64_t> timeout,
    std::uint64_t now, bool bsd_result, bool truncated)
{
    const auto wait =
        semaphore_object_locked(*shared_state_, process_->pid, wait_name);
    const auto signal = signal_name == ipc::null_name
                            ? std::nullopt
                            : semaphore_object_locked(
                                  *shared_state_, process_->pid, signal_name);
    if (!wait || (signal_name != ipc::null_name && !signal))
        return mach::invalid_argument;

    auto& semaphore = shared_state_->mach_semaphores.at(*wait);
    auto result = mach::success;
    if (semaphore.count > 0) {
        --semaphore.count;
    } else if (timeout == 0U) {
        result = mach::operation_timed_out;
    } else {
        const auto deadline =
            timeout ? std::optional { now + std::min(*timeout,
                                                std::numeric_limits<
                                                    std::uint64_t>::max() -
                                                    now) }
                    : std::nullopt;
        const auto inserted = semaphore_waits_.emplace(current_thread_slot_,
            SemaphoreWait { *wait, deadline, bsd_result, truncated });
        if (!inserted.second)
            return mach::invalid_argument;
        semaphore.waiters.emplace_back(process_->pid, current_thread_slot_);
        thread_blocked_ = true;
    }
    // The paired signal releases the caller's mutex even when its wait
    // times out, and can itself wake a pending wait on the same semaphore.
    if (signal) {
        static_cast<void>(mach_support::signal_one_semaphore_locked(
            *shared_state_, shared_state_->mach_semaphores.at(*signal), true));
        shared_state_->note_io_event_transition();
    }
    return result;
}

bool Arm64DarwinKernel::take_thread_block() noexcept
{
    return std::exchange(thread_blocked_, false);
}

std::uint32_t Arm64DarwinKernel::mach_clock_wait(
    Cpu64& cpu, std::uint32_t trap, const Arguments& args)
{
    const auto now = cpu.counter_ticks();
    const auto frequency = cpu.counter_frequency();
    auto deadline = args[0];
    std::uint64_t wakeup_address = 0;
    if (trap == 62U) {
        const auto clock = static_cast<std::uint32_t>(args[0]);
        if (clock != ipc::null_name) {
            const auto object = mach_support::resolve_name_with_right(
                *shared_state_, process_->pid, clock, ipc::Right::Send);
            if (!object)
                return mach::invalid_argument;
            if (*object == mach_task_identity::initial_calendar_clock_name)
                return mach::failure;
            if (*object != mach_task_identity::initial_clock_name)
                return mach::invalid_argument;
        }
        const auto type = static_cast<std::uint32_t>(args[1]);
        const auto seconds = static_cast<std::uint32_t>(args[2]);
        const auto nanoseconds = static_cast<std::uint32_t>(args[3]);
        if (type > mach::clock::maximum_sleep_type ||
            nanoseconds >= nanoseconds_per_second)
            return mach::invalid_value;
        deadline = time_to_ticks(
            seconds * nanoseconds_per_second + nanoseconds, frequency);
        if (type == mach::clock::time_relative)
            deadline =
                now + std::min(deadline,
                          std::numeric_limits<std::uint64_t>::max() - now);
        wakeup_address = args[4];
    }
    if (deadline <= now) {
        if (wakeup_address != 0U)
            copyout_clock_wakeup(wakeup_address, now, frequency);
        return mach::success;
    }

    const auto [unused, inserted] = clock_waits_.emplace(current_thread_slot_,
        ClockWait { deadline, wakeup_address, frequency });
    if (!inserted)
        return mach::invalid_argument;
    thread_blocked_ = true;
    return mach::success;
}

void Arm64DarwinKernel::copyout_clock_wakeup(
    std::uint64_t address, std::uint64_t now, std::uint32_t frequency)
{
    // clock_sleep_trap returns the current time and ignores a failing copyout.
    const auto seconds = static_cast<std::uint32_t>(now / frequency);
    const auto nanoseconds =
        (now % frequency) * nanoseconds_per_second / frequency;
    static_cast<void>(memory_.write64(address, seconds | (nanoseconds << 32U)));
}

std::optional<std::uint64_t> Arm64DarwinKernel::next_thread_deadline() const
{
    auto deadline = next_mach_deadline();
    for (const auto& [slot, wait] : semaphore_waits_) {
        if (wait.deadline && (!deadline || *wait.deadline < *deadline))
            deadline = wait.deadline;
    }
    for (const auto& [slot, wait] : clock_waits_) {
        if (!deadline || wait.deadline < *deadline)
            deadline = wait.deadline;
    }
    if (const auto event = next_kevent_deadline();
        event && (!deadline || *event < *deadline))
        deadline = event;
    if (const auto wait = next_psynch_deadline();
        wait && (!deadline || *wait < *deadline))
        deadline = wait;
    return deadline;
}

std::vector<Arm64ThreadWake> Arm64DarwinKernel::collect_ready_threads(
    std::uint64_t now)
{
    std::vector<Arm64ThreadWake> ready;
    std::lock_guard lock { shared_state_->mach_mutex };
    for (auto entry = clock_waits_.begin(); entry != clock_waits_.end();) {
        const auto& [slot, wait] = *entry;
        if (wait.deadline > now) {
            ++entry;
            continue;
        }
        if (wait.wakeup_address != 0U)
            copyout_clock_wakeup(wait.wakeup_address, now, wait.frequency);
        ready.push_back({ slot, mach::success, std::nullopt });
        entry = clock_waits_.erase(entry);
    }
    for (auto entry = semaphore_waits_.begin();
        entry != semaphore_waits_.end();) {
        const auto& [slot, wait] = *entry;
        const std::pair key { process_->pid, slot };
        const auto signaled = shared_state_->semaphore_wakeups.erase(key) != 0U;
        const auto destroyed =
            shared_state_->semaphore_terminations.erase(key) != 0U;
        const auto semaphore = shared_state_->mach_semaphores.find(wait.object);
        const auto terminated =
            destroyed || semaphore == shared_state_->mach_semaphores.end();
        if (!signaled && !terminated &&
            (!wait.deadline || *wait.deadline > now)) {
            ++entry;
            continue;
        }

        const auto result = signaled     ? mach::success
                            : terminated ? mach::terminated
                                         : mach::operation_timed_out;
        if (semaphore != shared_state_->mach_semaphores.end())
            std::erase(semaphore->second.waiters, key);
        if (wait.bsd_result) {
            const auto error = bsd_wait_error(result, wait.truncated);
            ready.push_back({ slot, error, error != 0U });
        } else {
            ready.push_back({ slot, result, std::nullopt });
        }
        entry = semaphore_waits_.erase(entry);
    }
    collect_ready_mach_messages_locked(now, ready);
    collect_ready_kevents_locked(now, ready);
    collect_ready_socket_reads(ready);
    collect_ready_socket_messages(ready);
    collect_ready_socket_accepts(ready);
    collect_ready_file_locks(ready);
    collect_ready_child_waits_locked(ready);
    collect_ready_psynch_waits(now, ready);
    return ready;
}

void Arm64DarwinKernel::clear_semaphore_waits()
{
    std::lock_guard lock { shared_state_->mach_mutex };
    for (const auto& [slot, wait] : semaphore_waits_) {
        const std::pair key { process_->pid, slot };
        const auto semaphore = shared_state_->mach_semaphores.find(wait.object);
        if (semaphore != shared_state_->mach_semaphores.end())
            std::erase(semaphore->second.waiters, key);
        shared_state_->semaphore_wakeups.erase(key);
        shared_state_->semaphore_terminations.erase(key);
    }
    semaphore_waits_.clear();
    clock_waits_.clear();
    kevent_waits_.clear();
    select_waits_.clear();
    socket_read_waits_.clear();
    socket_message_waits_.clear();
    socket_accept_waits_.clear();
    file_lock_waits_.clear();
    record_lock_waits_.clear();
    thread_blocked_ = false;
}

} // namespace ilemu
