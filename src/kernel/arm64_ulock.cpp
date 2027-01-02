/* SPDX-License-Identifier: MPL-2.0 */
#include "kernel/arm64_darwin_kernel.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/support.hpp"

namespace ilemu {
namespace {
    constexpr std::uint32_t compare_and_wait = 1U;
    constexpr std::uint32_t unfair_lock = 2U;
    constexpr std::uint32_t opcode_mask = 0xffU;
    constexpr std::uint32_t wake_all = 0x100U;
    constexpr std::uint32_t wake_thread = 0x200U;
    constexpr std::uint32_t workqueue_contention = 0x10000U;
    constexpr std::uint32_t no_errno = 0x01000000U;
} // namespace

void Arm64DarwinKernel::drop_ulock_owner(UserLock& lock)
{
    if (lock.owner && scheduler_)
        scheduler_->drop_user_thread_promotion({ pid(), *lock.owner });
    lock.owner.reset();
    lock.promotion = { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::ulock_call(
    const Cpu64& cpu, bool waiting, const Arguments& args)
{
    using namespace darwin::error;
    const auto operation = static_cast<std::uint32_t>(args[0]);
    const auto opcode = operation & opcode_mask;
    const auto flags = operation & ~opcode_mask;
    const auto address = args[1];
    const auto value = static_cast<std::uint32_t>(args[2]);
    const auto fail = [&](std::uint32_t error) {
        return (flags & no_errno) ? ReturnValue { 0U - error }
                                  : ReturnValue::failure(error);
    };
    const auto allowed =
        no_errno | (waiting ? workqueue_contention : wake_all | wake_thread);
    if ((flags & ~allowed) ||
        (opcode != compare_and_wait && opcode != unfair_lock) || !address ||
        (address & 3U) || ((flags & wake_all) && (flags & wake_thread)))
        return fail(invalid_argument);

    const auto thread_for_name =
        [&](std::uint32_t name) -> std::optional<std::uint32_t> {
        const std::lock_guard guard { shared_state_->mach_mutex };
        const auto object = mach_support::resolve_name_with_right(
            *shared_state_, pid(), name, xnu::ipc::Right::Send);
        if (object) {
            const auto owner =
                mach_support::find_thread_owner(*shared_state_, *object);
            if (owner && owner->first == pid())
                return owner->second;
        }
        return std::nullopt;
    };
    const auto found = user_locks_.find(address);
    if (found != user_locks_.end() && found->second.opcode != opcode)
        return fail(33U); // EDOM

    if (waiting) {
        // A task's guest slices and syscall commits are serialized. Enqueue
        // only if the word still matches at this boundary.
        const auto current = memory_.read32(address);
        if (!current)
            return fail(bad_address);
        if (*current != value)
            return { };
        std::optional<std::uint32_t> owner;
        if (opcode == unfair_lock && (value | 3U) != xnu::ipc::dead_name) {
            owner = thread_for_name(value | 3U);
            if (!owner || *owner == current_thread_slot_)
                return fail(105U); // EOWNERDEAD
        }
        std::optional<std::uint64_t> deadline;
        if (const auto us = static_cast<std::uint32_t>(args[3]))
            deadline = relative_deadline(
                cpu, us / 1'000'000U, (us % 1'000'000U) * 1000U);
        auto& lock = user_locks_[address];
        lock.opcode = opcode;
        lock.waiters.push_back(
            { current_thread_slot_, (flags & no_errno) != 0, deadline });
        if (lock.owner != owner)
            drop_ulock_owner(lock);
        if (owner && scheduler_ &&
            scheduler_->promote_user_thread({ pid(), *owner },
                { pid(), current_thread_slot_ }, lock.promotion, !lock.owner))
            lock.owner = owner;
        invalidate_wait_deadline();
        thread_blocked_ = true;
        return { };
    }

    std::optional<std::uint32_t> target;
    if (flags & wake_thread) {
        target = thread_for_name(value);
        if (!target)
            return fail(no_such_process);
    }
    if (found == user_locks_.end())
        return fail(no_entry);
    auto& lock = found->second;
    const auto now = cpu.counter_ticks();
    UserLock::Waiter* selected = nullptr;
    std::pair<std::int32_t, std::int32_t> highest { };
    for (auto& waiter : lock.waiters) {
        if ((target && waiter.slot != *target) || waiter.awakened ||
            (waiter.deadline && now >= *waiter.deadline))
            continue;
        if (flags & wake_all) {
            waiter.awakened = true;
            selected = &waiter;
            continue;
        }
        const auto* info = scheduler_
                               ? scheduler_->find_info({ pid(), waiter.slot })
                               : nullptr;
        const auto priority = info ? std::pair { info->effective_base_priority,
            info->scheduled_priority }
                                   : std::pair { 0, 0 };
        if (!selected || priority > highest) {
            selected = &waiter;
            highest = priority;
        }
    }
    if (lock.owner == current_thread_slot_)
        drop_ulock_owner(lock);
    if (!selected)
        return target ? fail(already_in_progress) : ReturnValue { };
    selected->awakened = true;
    const std::lock_guard guard { shared_state_->mach_mutex };
    shared_state_->note_task_wait_locked(pid());
    return { };
}

void Arm64DarwinKernel::collect_ulock_waits(
    std::uint64_t now, std::vector<Arm64ThreadWake>& ready)
{
    const auto first = ready.size();
    for (auto it = user_locks_.begin(); it != user_locks_.end();) {
        auto& lock = it->second;
        auto remaining = lock.waiters.size();
        std::erase_if(lock.waiters, [&](const UserLock::Waiter& waiter) {
            const bool expired = waiter.deadline && now >= *waiter.deadline;
            const bool interrupted =
                signals_.caught_signal(waiter.slot).has_value();
            if (!waiter.awakened && !expired && !interrupted)
                return false;
            --remaining;
            const auto error =
                expired ? darwin::error::timed_out : darwin::error::interrupted;
            ready.push_back({ waiter.slot,
                waiter.awakened   ? remaining
                : waiter.no_errno ? 0U - error
                                  : error,
                !waiter.awakened && !waiter.no_errno });
            return true;
        });
        if (lock.waiters.empty()) {
            drop_ulock_owner(lock);
            it = user_locks_.erase(it);
        } else {
            ++it;
        }
    }
    if (first != ready.size())
        invalidate_wait_deadline();
}

} // namespace ilemu
