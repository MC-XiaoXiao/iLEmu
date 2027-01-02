/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "kernel/arm64_darwin_kernel.hpp"

#include "arm64_wait_compaction.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/support.hpp"

#include <bit>
#include <limits>

namespace ilemu {
namespace {
    constexpr std::uint32_t mutex_object_flag = 0x2000U;
    constexpr std::uint64_t nanoseconds_per_second = 1'000'000'000U;

    std::uint64_t relative_deadline(const Cpu64& cpu, std::uint64_t seconds,
        std::uint32_t nanoseconds)
    {
        const auto now = cpu.counter_ticks();
        const auto frequency = cpu.counter_frequency();
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        const auto fraction =
            (nanoseconds * std::uint64_t { frequency } +
                nanoseconds_per_second - 1U) /
            nanoseconds_per_second;
        if (fraction > maximum - now ||
            seconds > (maximum - now - fraction) / frequency)
            return maximum;
        return now + seconds * frequency + fraction;
    }
} // namespace

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::psynch_call(
    Cpu64& cpu, std::uint32_t number, const Arguments& args)
{
    using namespace darwin::error;
    auto& psynch = *shared_state_->psynch_runtime;
    const auto pid = process_->pid;
    const auto slot = current_thread_slot_;
    const DarwinPsynchThread current { pid, slot };
    const auto word = [&](std::size_t index) {
        return static_cast<std::uint32_t>(args[index]);
    };
    constexpr std::array<std::size_t, 8> flag_slots { 4, 4, 3, 7, 5, 4, 4, 4 };
    if (number != 312U && (number < 301U || number > 308U))
        return ReturnValue::failure(invalid_argument);
    const auto flags = word(number == 312U ? 6U : flag_slots[number - 301U]);
    const auto resolve = [&](std::uint64_t address)
        -> std::optional<DarwinPsynchObject> {
        if ((flags & DarwinPsynchRuntime::process_shared_flag) == 0)
            return DarwinPsynchObject { address, std::nullopt };
        const auto identity = memory_.shared_memory_identity(address);
        if (!identity)
            return std::nullopt;
        return DarwinPsynchObject { address, identity };
    };
    const auto object = resolve(args[0]);
    if (!object)
        return ReturnValue::failure(bad_address);

    const auto notify = [&](const auto& outcome) {
        if (!outcome.woken_threads.empty()) {
            const std::scoped_lock lock { shared_state_->mach_mutex };
            for (const auto& thread : outcome.woken_threads) {
                if (thread.process_id == pid)
                    psynch_dirty_ = true;
                shared_state_->note_task_wait_locked(thread.process_id);
            }
            shared_state_->note_io_event_transition();
        }
        return ReturnValue { outcome.result };
    };
    const auto wait = [&](const DarwinPsynchRuntime::WaitOutcome& outcome,
                          std::optional<std::uint64_t> deadline = std::nullopt) {
        const auto result = notify(outcome);
        if (outcome.blocked) {
            invalidate_wait_deadline();
            const bool shared = object->shared.has_value();
            psynch_waits_.insert_or_assign(slot, { deadline, shared });
            shared_psynch_waits_ |= shared;
            if (deadline && (!psynch_deadline_ || *deadline < *psynch_deadline_))
                psynch_deadline_ = deadline;
            thread_blocked_ = true;
        }
        return result;
    };

    switch (number) {
    case 301: {
        DarwinPsynchRuntime::MutexWaitContext context;
        context.thread_id = current_thread_id();
        context.owner_hint = args[3];
        constexpr auto stride = KernelSharedState::synthetic_mach_object_stride;
        if (args[3] != 0 && args[3] <= UINT32_MAX / stride) {
            const auto thread_object = static_cast<std::uint32_t>(args[3]) * stride;
            const std::scoped_lock lock { shared_state_->mach_mutex };
            const auto owner =
                mach_support::find_thread_owner(*shared_state_, thread_object);
            if (owner && (owner->first == pid || object->shared))
                context.owner = DarwinPsynchThread { owner->first, owner->second };
        }
        return wait(psynch.wait_mutex(
            current, *object, word(1), word(2), flags, context));
    }
    case 302:
        return notify(psynch.drop_mutex(pid, *object, word(1), word(2), flags));
    case 303:
        return notify(psynch.broadcast_condition(
            pid, *object, args[1], args[2], flags));
    case 304: {
        std::optional<DarwinPsynchThread> target;
        if (word(3) != xnu::ipc::null_name) {
            const std::scoped_lock lock { shared_state_->mach_mutex };
            const auto thread = mach_support::resolve_name_with_right(
                *shared_state_, pid, word(3), xnu::ipc::Right::Send);
            if (thread) {
                const auto owner =
                    mach_support::find_thread_owner(*shared_state_, *thread);
                if (owner)
                    target = DarwinPsynchThread { owner->first, owner->second };
            }
            if (!target)
                return ReturnValue::failure(no_such_process);
        }
        return notify(psynch.signal_condition(
            pid, *object, args[1], word(2), flags, target));
    }
    case 305: {
        const auto seconds = std::bit_cast<std::int64_t>(args[6]);
        const auto nanoseconds = word(7);
        if (seconds < 0 || nanoseconds >= nanoseconds_per_second)
            return ReturnValue::failure(invalid_argument);
        std::optional<std::uint64_t> deadline;
        if (seconds != 0 || nanoseconds != 0) {
            deadline = relative_deadline(
                cpu, static_cast<std::uint64_t>(seconds), nanoseconds);
        }
        std::optional<DarwinPsynchRuntime::MutexDrop> mutex_drop;
        if (args[3] != 0) {
            const auto mutex = resolve(args[3]);
            if (!mutex)
                return ReturnValue::failure(bad_address);
            mutex_drop = DarwinPsynchRuntime::MutexDrop { *mutex,
                word(4), static_cast<std::uint32_t>(args[4] >> 32U) };
        }
        return wait(psynch.wait_condition(current, *object, args[1], word(2),
                        mutex_drop, flags),
            deadline);
    }
    case 306:
    case 307:
        return wait(psynch.wait_rwlock(current, *object, word(1), word(2),
            word(3), flags, number == 306U ? DarwinPsynchWaitKind::ReadLock
                                           : DarwinPsynchWaitKind::WriteLock));
    case 308:
        return notify(psynch.unlock_rwlock(pid, *object, word(1), word(2),
            word(3), flags));
    case 312:
        psynch.clear_preposts(pid, *object, flags, (flags & mutex_object_flag) != 0);
        return { };
    default:
        return ReturnValue::failure(invalid_argument);
    }
}

std::optional<std::uint64_t> Arm64DarwinKernel::next_psynch_deadline() const
{
    return psynch_deadline_;
}

void Arm64DarwinKernel::collect_ready_psynch_waits(
    std::uint64_t now, std::vector<Arm64ThreadWake>& ready)
{
    // Private queues are keyed by PID. Every local grant passes through
    // notify(), whereas a process-shared grant can arrive from another ABI.
    const auto first = ready.size();
    auto& psynch = *shared_state_->psynch_runtime;
    const auto dirty = psynch_dirty_;
    psynch_dirty_ = false;
    shared_psynch_waits_ = false;
    psynch_deadline_.reset();
    for (const auto& [slot, wait] : psynch_waits_) {
        const bool expired = wait.deadline && *wait.deadline <= now;
        if (dirty || wait.shared || expired) {
            const DarwinPsynchThread thread { pid(), slot };
            if (const auto result = psynch.take_result(thread)) {
                ready.push_back({ slot, *result, false });
                continue;
            }
            if (expired) {
                static_cast<void>(psynch.cancel_wait(thread));
                ready.push_back({ slot, darwin::error::timed_out, true });
                continue;
            }
        }
        shared_psynch_waits_ |= wait.shared;
        if (wait.deadline && (!psynch_deadline_ || *wait.deadline < *psynch_deadline_))
            psynch_deadline_ = wait.deadline;
    }
    if (ready.size() != first) {
        invalidate_wait_deadline();
        erase_woken_slots(psynch_waits_, std::span { ready }.subspan(first));
    }
}

void Arm64DarwinKernel::clear_psynch_waits()
{
    static_cast<void>(shared_state_->psynch_runtime->clear_process(pid()));
    psynch_deadline_.reset();
    psynch_dirty_ = shared_psynch_waits_ = false;
    invalidate_wait_deadline();
    psynch_waits_.clear();
}

} // namespace ilemu
