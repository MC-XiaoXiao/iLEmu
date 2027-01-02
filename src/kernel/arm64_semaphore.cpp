// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"

#include "arm64_wait_compaction.hpp"
#include "bsd/named_semaphore.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/output.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "kernel/mach_clock_abi.hpp"
#include "mach/support.hpp"
#include "mach/xnu_scheduler.hpp"

#include <algorithm>
#include <bit>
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

std::uint64_t Arm64DarwinKernel::relative_deadline(const Cpu64& cpu,
    std::uint64_t seconds, std::uint32_t nanoseconds)
{
    const auto now = cpu.counter_ticks();
    const auto frequency = cpu.counter_frequency();
    constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
    const auto fraction = time_to_ticks(nanoseconds, frequency);
    if (fraction > maximum - now || seconds > (maximum - now - fraction) / frequency)
        return maximum;
    return now + seconds * frequency + fraction;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::bsd_named_semaphore(
    std::uint32_t number, const Arguments& args)
{
    using namespace darwin::syscall;
    namespace named = bsd::named_semaphore;
    if (number == posix_semaphore_get_value)
        return ReturnValue::failure(error::no_syscall);

    if (number == posix_semaphore_open || number == posix_semaphore_unlink) {
        const auto name = memory_.read_c_string(args[0], 256);
        if (!name)
            return ReturnValue::failure(error::bad_address);
        if (number == posix_semaphore_unlink) {
            const std::lock_guard lock { shared_state_->mach_mutex };
            return ReturnValue::failure(
                named::unlink_locked(*shared_state_, *process_, *name));
        }
        const auto fd = available_descriptor();
        if (fd < 0)
            return ReturnValue::failure(error::too_many_open_files);
        const auto flags = static_cast<std::uint32_t>(args[1]);
        auto description = shared_state_->advisory_file_locks->open(0, -1);
        {
            const std::lock_guard lock { shared_state_->mach_mutex };
            const auto opened = named::open_locked(*shared_state_, *process_,
                *name, flags, static_cast<std::uint32_t>(args[2]),
                static_cast<std::uint32_t>(args[3]));
            if (opened.error)
                return ReturnValue::failure(opened.error);
            description->posix_semaphore = opened.semaphore;
        }
        files_.emplace(fd, OpenFile { std::move(description), {}, *name,
            OpenFileStatusFlags { flags & darwin::open_flag::access_mode }, false });
        if (output_.verbose())
            output_.write("[posix-semaphore] arm64 open pid=" +
                std::to_string(process_->pid) + " fd=" + std::to_string(fd) +
                " name=" + *name + "\n");
        return { .first = static_cast<std::uint64_t>(fd) };
    }

    const auto fd = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(args[0]));
    const auto file = files_.find(fd);
    if (file == files_.end() || !file->second.description->posix_semaphore)
        return ReturnValue::failure(error::bad_file_descriptor);
    if (number == posix_semaphore_close) {
        if (reject_guarded_descriptor(fd, DarwinFileGuard::close))
            return ReturnValue::failure(error::operation_not_permitted);
        return close(fd);
    }

    const auto& semaphore = file->second.description->posix_semaphore;
    const std::lock_guard lock { shared_state_->mach_mutex };
    if (const auto denied = named::authorize_locked(*shared_state_, process_->pid))
        return ReturnValue::failure(denied);
    if (number == posix_semaphore_post) {
        static_cast<void>(mach_support::signal_one_semaphore_locked(
            *shared_state_, *semaphore, true));
        shared_state_->note_io_event_transition();
        return { };
    }
    if (semaphore->count > 0) {
        --semaphore->count;
        return { };
    }
    if (number == posix_semaphore_try_wait)
        return ReturnValue::failure(error::would_block);

    invalidate_wait_deadline();
    const auto [wait, inserted] = semaphore_waits_.emplace(current_thread_slot_,
        SemaphoreWait { 0, std::nullopt, true, false, semaphore });
    if (!inserted)
        return ReturnValue::failure(error::invalid_argument);
    try {
        semaphore->waiters.emplace_back(process_->pid, current_thread_slot_);
    } catch (const std::bad_alloc&) {
        invalidate_wait_deadline();
        semaphore_waits_.erase(wait);
        return ReturnValue::failure(error::no_memory);
    }
    thread_blocked_ = true;
    return { };
}

SemaphoreState* Arm64DarwinKernel::semaphore_for_wait_locked(
    const SemaphoreWait& wait)
{
    if (wait.named)
        return wait.named.get();
    const auto found = shared_state_->mach_semaphores.find(wait.object);
    return found != shared_state_->mach_semaphores.end() ? &found->second : nullptr;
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
        for (const auto& waiter : semaphore.waiters)
            shared_state_->note_task_wait_locked(waiter.first);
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
        shared_state_->note_task_wait_locked(waiter->first);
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
        invalidate_wait_deadline();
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

    invalidate_wait_deadline();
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
    if (deadline_dirty_) {
        cached_deadline_ = compute_wait_deadline();
        deadline_dirty_ = false;
    }
    auto deadline = cached_deadline_;
    // The sorted idle queue and exit state are already constant-time queries.
    if (!exited() && !workqueue_idle_threads_.empty()) {
        const auto idle = workqueue_idle_threads_.front().deadline;
        if (!deadline || idle < *deadline)
            deadline = idle;
    }
    return deadline;
}

std::optional<std::uint64_t> Arm64DarwinKernel::compute_wait_deadline() const
{
    auto deadline = next_mach_deadline();
    for (const auto& [address, lock] : user_locks_) {
        for (const auto& waiter : lock.waiters) {
            if (waiter.deadline && (!deadline || *waiter.deadline < *deadline))
                deadline = waiter.deadline;
        }
    }
    for (const auto& [slot, wait] : semaphore_waits_) {
        if (wait.deadline && (!deadline || *wait.deadline < *deadline))
            deadline = wait.deadline;
    }
    for (const auto& [slot, wait] : record_lock_waits_) {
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
    std::uint64_t now, Arm64WakeMask mask)
{
    std::vector<Arm64ThreadWake> ready;
    collect_ready_threads(now, mask, ready);
    return ready;
}

void Arm64DarwinKernel::collect_ready_threads(
    std::uint64_t now, Arm64WakeMask mask, std::vector<Arm64ThreadWake>& ready)
{
    ready.clear();
    using M = Arm64WakeMask;
    const bool direct = intersects(mask, M::Direct | M::Deadline);
    const bool check_deadlines = deadline_dirty_ || (cached_deadline_ && now >= *cached_deadline_);
    const bool timed = direct &&
        ((check_deadlines && (!clock_waits_.empty() || !record_lock_waits_.empty())) ||
            (!workqueue_idle_threads_.empty() && workqueue_idle_threads_.front().deadline <= now));
    const bool psynch = direct && psynch_poll_required(now);
    const bool user_locks = direct && !user_locks_.empty();
    // Notification generations are protected by mach_mutex. Other negative
    // stamps are atomic and can rule out acquiring the lock altogether.
    const bool events = mask != M::None && (!kevent_waits_.empty() || !select_waits_.empty());
    // The wait containers are task-local. Policy type is atomic, but
    // importance and scheduler updates still require the IPC lock.
    if ((!scheduler_ || process_->execution_policy->type() != DarwinProcessType::AdaptiveDaemon) &&
        !timed && !psynch && !user_locks &&
        (!direct ||
            (semaphore_waits_.empty() && !receive_poll_required(now))) &&
        (!(direct || intersects(mask, M::Mach)) || mach_send_waits_.empty()) &&
        (!events || (empty_kevents_ && !empty_kevents_->notifications && kevents_clean(now))) &&
        (!intersects(mask, M::Io | M::Host) || socket_read_waits_.empty()) &&
        (!intersects(mask, M::Host) || socket_connect_waits_.empty()) &&
        (!intersects(mask, M::Io) || (fsevent_read_waits_.empty() && socket_message_waits_.empty() &&
            socket_accept_waits_.empty() && file_lock_waits_.empty() && record_lock_waits_.empty() &&
            child_waits_.empty() && signal_suspends_.empty())))
        return;
    const TaskVmEvents::Scope user_access { &memory_.task_vm_events() };
    std::lock_guard lock { shared_state_->mach_mutex };
    // A queued message may boost an adaptive daemon before its thread wakes.
    // Apply the current task policy as the scheduler collects that thread.
    if (scheduler_) {
        const auto& policy = *process_->execution_policy;
        if (policy.type() == DarwinProcessType::AdaptiveDaemon) {
            scheduler_->set_task_background(pid(),
                policy.darwin_backgrounded() || !policy.importance()->boosted());
        }
    }
    if (timed || (direct && !semaphore_waits_.empty()))
        collect_direct_waits_locked(now, ready);
    // A granted send may transition straight into receive.
    if ((direct && (!mach_receive_waits_.empty() || !mach_send_waits_.empty())) ||
        (intersects(mask, M::Mach) && !mach_send_waits_.empty()))
        collect_ready_mach_messages_locked(now, ready);
    // Select and nested queues can depend on any indexed source.
    if (events)
        collect_ready_kevents_locked(now, mask, ready);
    if (intersects(mask, M::Io) && !fsevent_read_waits_.empty())
        collect_ready_fsevents(ready);
    if (intersects(mask, M::Io | M::Host) && !socket_read_waits_.empty())
        collect_ready_socket_reads(ready);
    if (intersects(mask, M::Host) && !socket_connect_waits_.empty())
        collect_ready_socket_connects(ready);
    if (intersects(mask, M::Io)) {
        if (!socket_message_waits_.empty())
            collect_ready_socket_messages(ready);
        if (!socket_accept_waits_.empty())
            collect_ready_socket_accepts(ready);
        if (!file_lock_waits_.empty() || !record_lock_waits_.empty())
            collect_ready_file_locks(ready);
        if (!child_waits_.empty())
            collect_ready_child_waits_locked(ready);
    }
    if (psynch)
        collect_ready_psynch_waits(now, ready);
    if (user_locks)
        collect_ulock_waits(now, ready);
    if (intersects(mask, M::Io) && !signal_suspends_.empty())
        collect_ready_signal_suspends(ready);
}

void Arm64DarwinKernel::collect_direct_waits_locked(
    std::uint64_t now, std::vector<Arm64ThreadWake>& ready)
{
    expire_workqueue_idle_locked(now);
    const auto clocks = ready.size();
    if (deadline_dirty_ || (cached_deadline_ && now >= *cached_deadline_)) {
        for (const auto& [slot, wait] : clock_waits_) {
            if (wait.deadline > now)
                continue;
            if (wait.wakeup_address != 0U)
                copyout_clock_wakeup(wait.wakeup_address, now, wait.frequency);
            ready.push_back({ slot, mach::success, std::nullopt });
        }
        erase_woken_slots(clock_waits_, std::span { ready }.subspan(clocks));
        // A conflicting owner may never generate another I/O event.
        for (auto it = record_lock_waits_.begin(); it != record_lock_waits_.end();) {
            const auto deadline = it->second.deadline;
            if (!deadline || now < *deadline) {
                ++it;
                continue;
            }
            ready.push_back({ it->first, error::timed_out, true });
            it = record_lock_waits_.erase(it);
            invalidate_wait_sources();
        }
    }
    const auto semaphores = ready.size();
    for (const auto& [slot, wait] : semaphore_waits_) {
        const std::pair key { process_->pid, slot };
        const auto signaled = shared_state_->semaphore_wakeups.erase(key) != 0U;
        const auto destroyed =
            shared_state_->semaphore_terminations.erase(key) != 0U;
        auto* semaphore = semaphore_for_wait_locked(wait);
        const auto terminated = destroyed || semaphore == nullptr;
        if (!signaled && !terminated &&
            (!wait.deadline || *wait.deadline > now))
            continue;

        const auto result = signaled     ? mach::success
                            : terminated ? mach::terminated
                                         : mach::operation_timed_out;
        if (semaphore)
            std::erase(semaphore->waiters, key);
        if (wait.bsd_result) {
            const auto error = bsd_wait_error(result, wait.truncated);
            ready.push_back({ slot, error, error != 0U });
        } else {
            ready.push_back({ slot, result, std::nullopt });
        }
    }
    erase_woken_slots(semaphore_waits_, std::span { ready }.subspan(semaphores));
    if (ready.size() != clocks)
        invalidate_wait_deadline();
}

void Arm64DarwinKernel::clear_semaphore_waits()
{
    std::lock_guard lock { shared_state_->mach_mutex };
    for (const auto& [slot, wait] : semaphore_waits_) {
        const std::pair key { process_->pid, slot };
        if (auto* semaphore = semaphore_for_wait_locked(wait))
            std::erase(semaphore->waiters, key);
        shared_state_->semaphore_wakeups.erase(key);
        shared_state_->semaphore_terminations.erase(key);
    }
    invalidate_wait_summary();
    semaphore_waits_.clear();
    clock_waits_.clear();
    workqueue_idle_threads_.clear();
    kevent_waits_.clear();
    select_waits_.clear();
    clear_fsevent_waits();
    socket_read_waits_.clear();
    socket_connect_waits_.clear();
    socket_message_waits_.clear();
    socket_accept_waits_.clear();
    file_lock_waits_.clear();
    record_lock_waits_.clear();
    thread_blocked_ = false;
}

} // namespace ilemu
