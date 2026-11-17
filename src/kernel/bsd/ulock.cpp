// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Darwin process-private user-lock wait and wake operations.
// Apple reference: xnu-3789.1.32/bsd/kern/sys_ulock.c.

#include "kernel/kernel.hpp"

#include "kernel/darwin_abi.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include "../mach/support.hpp"
#include "support.hpp"

namespace ilemu {
namespace {

constexpr std::uint32_t compare_and_wait = 1U;
constexpr std::uint32_t unfair_lock = 2U;
constexpr std::uint32_t opcode_mask = 0xffU;
constexpr std::uint32_t wake_all = 0x100U;
constexpr std::uint32_t wake_thread = 0x200U;
constexpr std::uint32_t workqueue_contention = 0x10000U;
constexpr std::uint32_t no_errno = 0x1000000U;

} // namespace

void CompatibilityKernel::promote_ulock_owner(UlockState& lock,
    std::optional<std::size_t> owner, std::size_t donor)
{
    const auto old_owner = lock.owner;
    if (owner && thread_user_promotion_handler_) {
        thread_user_promotion_handler_(*owner, donor, lock.promotion,
            old_owner == owner ? XnuUserPromotionAction::Update
                               : XnuUserPromotionAction::Add);
    }
    lock.owner = owner;
    if (!owner)
        lock.promotion = {};
    if (old_owner && old_owner != owner && thread_user_promotion_handler_)
        thread_user_promotion_handler_(*old_owner, donor, lock.promotion,
            XnuUserPromotionAction::Drop);
}

void CompatibilityKernel::notify_thread_priority(std::size_t processor,
    std::int32_t base, std::int32_t scheduled)
{
    if (thread_wait_kind(processor) != WaitKind::Ulock)
        return;
    auto& record = *thread_waits_[processor];
    if (record.result != WaitResult::Waiting)
        return;
    auto& pending = std::get<PendingUlockWait>(record.continuation);
    auto& priority = ulocks_.at(pending.address).priority;
    auto key = *pending.priority_position;
    priority.erase(pending.priority_position);
    key.base = base;
    key.scheduled = scheduled;
    pending.priority_position = priority.insert(key).first;
}

void CompatibilityKernel::detach_ulock_wait(WaitRecord& record)
{
    const auto& pending = std::get<PendingUlockWait>(record.continuation);
    auto& priority = ulocks_.at(pending.address).priority;
    priority.erase(pending.priority_position);
}

std::size_t CompatibilityKernel::finish_ulock_wait(std::size_t processor)
{
    auto& record = *thread_waits_[processor];
    const auto& pending = std::get<PendingUlockWait>(record.continuation);
    auto lock = ulocks_.find(pending.address);
    if (record.result == WaitResult::Waiting)
        detach_ulock_wait(record);
    const auto remaining = --lock->second.waiters;
    if (remaining == 0) {
        promote_ulock_owner(lock->second, std::nullopt, processor);
        ulocks_.erase(lock);
    }
    return remaining;
}

void CompatibilityKernel::retire_ulock_thread(std::size_t processor)
{
    for (auto& [address, lock] : ulocks_) {
        if (lock.owner == processor)
            promote_ulock_owner(lock, std::nullopt, processor);
    }
}

void CompatibilityKernel::clear_ulock_waits()
{
    for (std::size_t processor = 0; processor < thread_waits_.size(); ++processor) {
        if (thread_wait_kind(processor) == WaitKind::Ulock)
            cancel_thread_wait(processor);
    }
    assert(ulocks_.empty());
}

void CompatibilityKernel::dispatch_bsd_ulock(Cpu& cpu, std::uint32_t number)
{
    const auto& registers = cpu.registers();
    const auto operation = registers[0];
    const auto opcode = operation & opcode_mask;
    const auto flags = operation & ~opcode_mask;
    const auto address = registers[1];
    const bool waiting = number == 515U;
    const auto permitted_flags = waiting
        ? no_errno | workqueue_contention
        : no_errno | wake_all | wake_thread;
    const auto fail = [&](std::uint32_t error) {
        if ((flags & no_errno) != 0U)
            bsd_success(cpu, 0U - error);
        else
            bsd_error(cpu, error);
    };

    if ((flags & ~permitted_flags) != 0U ||
        (opcode != compare_and_wait && opcode != unfair_lock) ||
        address == 0U || (address & 3U) != 0U ||
        (!waiting && (flags & (wake_all | wake_thread)) ==
                         (wake_all | wake_thread))) {
        fail(bsd_support::invalid_argument);
        return;
    }

    if (waiting) {
        if (const auto lock = ulocks_.find(address);
            lock != ulocks_.end() && lock->second.opcode != opcode) {
            fail(33U); // EDOM.
            return;
        }
        const auto value = memory_.read32(address);
        if (!value) {
            fail(bsd_support::bad_address);
            return;
        }
        if (*value != registers[2]) {
            bsd_success(cpu, 0);
            return;
        }
        std::optional<std::size_t> owner;
        if (opcode == unfair_lock) {
            // os_unfair_lock stores the owning thread's Mach port name with
            // its low state bits cleared. XNU restores IPC's name mask.
            const auto name = registers[2] | 3U;
            {
                std::lock_guard mach_lock { shared_state_->mach_mutex };
                const auto object = mach_support::resolve_name_with_right(
                    *shared_state_, process_.pid, name, xnu::ipc::Right::Send);
                if (object) {
                    const auto thread = mach_support::find_thread_owner(
                        *shared_state_, *object);
                    if (thread && thread->first == process_.pid &&
                        thread->second != cpu.processor_id())
                        owner = thread->second;
                }
            }
            // XNU permits MACH_PORT_DEAD for the pthread no-TSD lock.
            if (!owner && name != std::numeric_limits<std::uint32_t>::max()) {
                fail(105U); // EOWNERDEAD.
                return;
            }
        }
        std::optional<std::uint64_t> deadline;
        const auto timeout = registers[4]; // ARM32's aligned uint64 value occupies r2:r3.
        if (timeout != 0U) {
            constexpr std::uint64_t nanoseconds_per_microsecond = 1000U;
            const auto now = shared_state_->clock.now();
            const auto interval = static_cast<std::uint64_t>(timeout) *
                nanoseconds_per_microsecond;
            deadline = interval > std::numeric_limits<std::uint64_t>::max() - now
                ? std::numeric_limits<std::uint64_t>::max()
                : now + interval;
        }
        auto& lock = ulocks_.try_emplace(address, UlockState { opcode, 0, std::nullopt, {}, {} }).first->second;
        ++lock.waiters;
        if (opcode == unfair_lock)
            promote_ulock_owner(lock, owner, cpu.processor_id());
        const auto statistics = thread_statistics_query_
            ? thread_statistics_query_(process_.pid,
                  static_cast<std::uint32_t>(cpu.processor_id())) : std::nullopt;
        const auto base = statistics ? statistics->scheduling.effective_base_priority
                                    : xnu::scheduler::default_base_priority;
        const auto scheduled = statistics ? statistics->scheduling.scheduled_priority : base;
        const auto sequence = next_ulock_wait_sequence_++;
        auto& record = thread_wait_record(cpu.processor_id());
        const auto position = lock.priority.insert(
            { base, scheduled, sequence, cpu.processor_id() }).first;
        record.continuation = PendingUlockWait { address, opcode, flags, position };
        shared_state_->waitq.assert_wait(record, wait_completions_,
            WaitKind::Ulock, lock.event(), deadline);
        if (owner)
            scheduler_handoffs_.insert_or_assign(cpu.processor_id(),
                XnuThreadId { process_.pid, static_cast<std::uint32_t>(*owner) });
        cpu.halt(Dynarmic::HaltReason::UserDefined5);
        return;
    }

    std::optional<std::size_t> target;
    if ((flags & wake_thread) != 0U) {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        const auto object = mach_support::resolve_name_with_right(
            *shared_state_, process_.pid, registers[2], xnu::ipc::Right::Send);
        if (object) {
            const auto owner = mach_support::find_thread_owner(
                *shared_state_, *object);
            if (owner && owner->first == process_.pid)
                target = owner->second;
        }
        if (!target) {
            fail(darwin::error::no_such_process);
            return;
        }
    }

    const auto lock = ulocks_.find(address);
    if (lock == ulocks_.end()) {
        fail(2U); // ENOENT.
        return;
    }
    if (lock->second.opcode != opcode) {
        fail(33U); // EDOM.
        return;
    }

    std::vector<WokenThread> woken;
    const auto wake = [&](std::size_t processor) {
        auto& record = *thread_waits_[processor];
        detach_ulock_wait(record);
        shared_state_->waitq.clear_wait(record, WaitResult::Awakened);
        woken.emplace_back(process_.pid, static_cast<std::uint32_t>(processor));
    };
    if (target) {
        if (thread_wait_kind(*target) == WaitKind::Ulock) {
            const auto& record = *thread_waits_[*target];
            const auto& pending = std::get<PendingUlockWait>(record.continuation);
            if (record.result == WaitResult::Waiting && pending.address == address)
                wake(*target);
        }
    } else if ((flags & wake_all) != 0U) {
        while (!lock->second.priority.empty())
            wake(lock->second.priority.begin()->processor);
    } else if (!lock->second.priority.empty()) {
        wake(lock->second.priority.begin()->processor);
    }
    // A different thread may already have acquired and been promoted for
    // this lock. An earlier owner's wake must preserve that newer donation.
    if (lock->second.owner == cpu.processor_id())
        promote_ulock_owner(lock->second, std::nullopt, cpu.processor_id());
    if (target && woken.empty()) {
        fail(37U); // EALREADY.
        return;
    }
    wake_threads_and_maybe_preempt(cpu, woken);
    bsd_success(cpu, 0);
}

} // namespace ilemu
