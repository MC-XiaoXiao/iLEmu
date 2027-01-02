// SPDX-License-Identifier: GPL-3.0-or-later
//
// Maintain pthread synchronization queues and sequence-number
// ordering.
// Private mutex QoS ownership follows libpthread-218.1.3/kern/kern_synch.c:
// https://github.com/apple-oss-distributions/libpthread/blob/libpthread-218.1.3/kern/kern_synch.c
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-1699.22.73/bsd/kern/pthread_support.c

#include "kernel/darwin_psynch_runtime.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

namespace ilemu {
namespace {

    constexpr std::uint32_t kernel_bit = 0x01U;
    constexpr std::uint32_t exclusive_bit = 0x02U;
    constexpr std::uint32_t write_waiter_bit = 0x04U;
    constexpr std::uint32_t sequence_save_mask = 0x1cU;
    constexpr std::uint32_t overlap_bit = 0x40U;
    constexpr std::uint32_t condition_prepost_bit = 0x02U;
    constexpr std::uint32_t mutex_prepost_bit = 0x04U;
    constexpr std::uint32_t first_fit_policy = 0x80U;

    void append_wakeups(std::vector<DarwinPsynchThread>& destination,
        std::vector<DarwinPsynchThread> source)
    {
        destination.insert(destination.end(), source.begin(), source.end());
    }

} // namespace

DarwinPsynchRuntime::QueueKey DarwinPsynchRuntime::queue_key(
    std::uint32_t process_id, DarwinPsynchObject object, std::uint32_t flags,
    QueueFamily family)
{
    static_cast<void>(flags);
    const auto shared = object.shared.has_value();
    // Shared calls are rare relative to private fast paths. Amortize removal
    // of dead preposts/RW state without pinning bytes or sweeping on stores.
    if (shared && ++shared_operations_ % 64U == 0U)
        prune_expired_shared_queues_locked();
    return { shared, shared ? 0U : process_id,
        shared ? 0U : object.address, family,
        object.shared.value_or(SharedMemoryIdentity { }) };
}

void DarwinPsynchRuntime::prune_expired_shared_queues_locked()
{
    // An unmapped waiter still belongs to the original object until it is
    // signalled through another alias, times out, or is cancelled. Never
    // transfer it to a replacement mapping at its former virtual address.
    std::erase_if(queues_, [](const auto& entry) {
        return entry.first.process_shared &&
               entry.first.shared_identity.backing.expired() &&
               entry.second.waiters.empty();
    });
}

bool DarwinPsynchRuntime::sequence_not_after(
    std::uint32_t sequence, std::uint32_t upper_bound)
{
    constexpr std::uint32_t half_generation_space = 1U << 23U;
    const auto distance =
        ((upper_bound - sequence) & generation_mask) >> 8U;
    return distance < half_generation_space;
}

void DarwinPsynchRuntime::complete_wait_locked(const Waiter& waiter,
    std::uint32_t result,
    std::vector<DarwinPsynchThread>& woken_threads)
{
    completed_results_.insert_or_assign(waiter.thread, result);
    woken_threads.push_back(waiter.thread);
}

void DarwinPsynchRuntime::prune_queue_locked(const QueueKey& key)
{
    const auto found = queues_.find(key);
    if (found != queues_.end() && found->second.waiters.empty() &&
        found->second.preposts.empty() && !found->second.rw) {
        queues_.erase(found);
    }
    if (key.family == QueueFamily::Mutex && !key.process_shared && !queues_.contains(key)) {
        const auto owner = mutex_owners_.find(key);
        if (owner != mutex_owners_.end() && owner->second.pending_grants == 0U)
            mutex_owners_.erase(owner);
    }
}

void DarwinPsynchRuntime::release_mutex_grant_locked(DarwinPsynchThread thread)
{
    const auto grant = completed_mutex_grants_.find(thread);
    if (grant == completed_mutex_grants_.end())
        return;
    const auto key = grant->second;
    --mutex_owners_.at(key).pending_grants;
    completed_mutex_grants_.erase(grant);
    prune_queue_locked(key);
}

bool DarwinPsynchRuntime::consume_mutex_prepost(QueueState& queue,
    std::uint32_t sequence, std::uint32_t flags)
{
    const auto first_fit = (flags & first_fit_policy) != 0U;
    const auto prepost = std::find_if(queue.preposts.begin(),
        queue.preposts.end(), [&](const auto& candidate) {
            return candidate.kind == DarwinPsynchWaitKind::Mutex &&
                   (first_fit || candidate.sequence == sequence);
        });
    if (prepost == queue.preposts.end())
        return false;
    if (--prepost->count == 0U)
        queue.preposts.erase(prepost);
    return true;
}

DarwinPsynchRuntime::WaitOutcome DarwinPsynchRuntime::wait_mutex(
    DarwinPsynchThread thread, DarwinPsynchObject object,
    std::uint32_t lock_generation, std::uint32_t unlock_generation,
    std::uint32_t flags, MutexWaitContext context)
{
    std::lock_guard lock { mutex_ };
    const auto key = queue_key(
        thread.process_id, object, flags, QueueFamily::Mutex);
    auto& queue = queues_[key];
    const auto sequence = lock_generation & generation_mask;
    MutexQosUpdates updates;
    auto* owner = key.process_shared ? nullptr : &mutex_owners_[key];
    if (owner)
        owner->peak_qos = std::max(owner->peak_qos, context.requested_qos);
    if (consume_mutex_prepost(queue, sequence, flags)) {
        const auto newest = std::max_element(queue.waiters.begin(),
            queue.waiters.end(), [](const auto& left, const auto& right) {
                return left.sequence != right.sequence &&
                    sequence_not_after(left.sequence, right.sequence);
            });
        const auto result =
            (newest == queue.waiters.end() ? sequence : newest->sequence) |
            kernel_bit | exclusive_bit;
        if (owner)
            update_mutex_owner(key, *owner, thread, context.thread_id,
                !queue.waiters.empty(), updates);
        prune_queue_locked(key);
        return { false, result, { }, std::move(updates) };
    }

    if (owner) {
        const auto ugen = unlock_generation & generation_mask;
        const auto stale = owner->last_unlock_sequence &&
            ugen != *owner->last_unlock_sequence &&
            sequence_not_after(ugen, *owner->last_unlock_sequence);
        if (context.owner_hint != 0U &&
            (context.owner_hint == std::numeric_limits<std::uint64_t>::max() || stale)) {
            context.owner = owner->thread;
            context.owner_hint = owner->thread_id;
        }
        update_mutex_owner(key, *owner, context.owner,
            context.owner_hint, true, updates);
    }

    queue.waiters.push_back(
        Waiter { thread, sequence, DarwinPsynchWaitKind::Mutex, context.thread_id });
    return { true, 0, { }, std::move(updates) };
}

void DarwinPsynchRuntime::update_mutex_owner(const QueueKey& key,
    MutexOwner& state, std::optional<DarwinPsynchThread> owner,
    std::uint64_t thread_id, bool contended, MutexQosUpdates& updates)
{
    const auto boost = contended && owner && state.peak_qos != XnuQosTier::Unspecified;
    if (state.boosted && (!boost || state.thread != owner))
        updates.push_back({ *state.thread, key.address, std::nullopt });
    if (boost)
        updates.push_back({ *owner, key.address,
            XnuThreadQosPolicy { state.peak_qos }.priority() });
    else
        state.peak_qos = XnuQosTier::Unspecified;
    state.thread = owner;
    state.thread_id = thread_id;
    state.boosted = boost;
}

DarwinPsynchRuntime::WakeOutcome DarwinPsynchRuntime::drop_mutex_locked(
    std::uint32_t process_id, DarwinPsynchObject object,
    std::uint32_t lock_generation, std::uint32_t unlock_generation,
    std::uint32_t flags)
{
    const auto key =
        queue_key(process_id, object, flags, QueueFamily::Mutex);
    auto& queue = queues_[key];
    WakeOutcome outcome;
    auto* owner = key.process_shared ? nullptr : &mutex_owners_[key];
    if (owner)
        owner->last_unlock_sequence = unlock_generation & generation_mask;
    const auto next_sequence =
        (unlock_generation + generation_increment) & generation_mask;
    const auto first_fit = (flags & first_fit_policy) != 0U;
    auto waiter = first_fit
                      ? queue.waiters.begin()
                      : std::find_if(queue.waiters.begin(),
                            queue.waiters.end(), [&](const auto& candidate) {
                                return candidate.kind ==
                                           DarwinPsynchWaitKind::Mutex &&
                                       candidate.sequence == next_sequence;
                            });
    if (waiter != queue.waiters.end()) {
        if (owner) {
            update_mutex_owner(key, *owner, waiter->thread, waiter->thread_id,
                queue.waiters.size() > 1U, outcome.mutex_qos_updates);
            ++owner->pending_grants;
            completed_mutex_grants_.insert_or_assign(waiter->thread, key);
        }
        const auto highest_sequence = std::max_element(queue.waiters.begin(),
            queue.waiters.end(), [](const auto& left, const auto& right) {
                return left.sequence != right.sequence &&
                    sequence_not_after(left.sequence, right.sequence);
            })->sequence;
        complete_wait_locked(*waiter,
            highest_sequence | kernel_bit | exclusive_bit,
            outcome.woken_threads);
        queue.waiters.erase(waiter);
    } else {
        if (owner)
            update_mutex_owner(key, *owner, std::nullopt, 0U, false,
                outcome.mutex_qos_updates);
        queue.preposts.push_back(Prepost { next_sequence, 1,
            DarwinPsynchWaitKind::Mutex });
        if (first_fit) {
            outcome.result =
                (lock_generation & generation_mask) | mutex_prepost_bit;
        }
    }
    prune_queue_locked(key);
    return outcome;
}

std::optional<std::uint32_t> DarwinPsynchRuntime::try_immediate_wait(
    DarwinPsynchThread thread, std::uint64_t thread_id, DarwinPsynchWaitKind kind,
    std::uint32_t address, std::uint32_t lock_generation,
    std::uint32_t sequence_word, std::uint32_t flags)
{
    if (flags & process_shared_flag)
        return std::nullopt;
    std::lock_guard lock { mutex_ };
    const auto family = kind == DarwinPsynchWaitKind::Mutex ? QueueFamily::Mutex :
        kind == DarwinPsynchWaitKind::Condition ? QueueFamily::Condition : QueueFamily::RwLock;
    const auto key = queue_key(thread.process_id, { address, std::nullopt }, flags, family);
    const auto it = queues_.find(key);
    if (it == queues_.end() || !it->second.waiters.empty())
        return std::nullopt;
    auto& queue = it->second;
    const auto sequence = lock_generation & generation_mask;
    if (family == QueueFamily::Condition) {
        if (!consume_condition_prepost(queue, sequence))
            return std::nullopt;
        prune_queue_locked(key);
        return generation_increment;
    }
    if (family == QueueFamily::Mutex) {
        const auto owner = mutex_owners_.find(key);
        if (owner == mutex_owners_.end() || owner->second.boosted ||
            !consume_mutex_prepost(queue, sequence, flags))
            return std::nullopt;
        // No contenders and no prior boost: the ordinary ownership update
        // clears peak QoS without publishing a scheduler donation.
        MutexQosUpdates updates;
        update_mutex_owner(key, owner->second, thread, thread_id, false, updates);
        prune_queue_locked(key);
        return sequence | kernel_bit | exclusive_bit;
    }
    if (!queue.rw)
        return std::nullopt;
    auto& rw = *queue.rw;
    if (kind == DarwinPsynchWaitKind::ReadLock) {
        if (const auto result = try_rw_overlap(rw, lock_generation, sequence_word))
            return result;
    }
    return try_rw_prepost(rw, sequence, kind);
}

std::optional<std::uint32_t> DarwinPsynchRuntime::try_uncontended_wake(
    std::uint32_t process_id, std::uint32_t number, std::uint32_t address,
    std::uint32_t low, std::uint32_t high, std::uint32_t sequence, std::uint32_t flags)
{
    if (flags & process_shared_flag)
        return std::nullopt;
    const DarwinPsynchObject object { address, std::nullopt };
    const auto family = number == 302 ? QueueFamily::Mutex :
        (number == 303 || number == 304) ? QueueFamily::Condition : QueueFamily::RwLock;
    std::lock_guard lock { mutex_ };
    const auto key = queue_key(process_id, object, flags, family);
    if (const auto it = queues_.find(key); it != queues_.end() && !it->second.waiters.empty())
        return std::nullopt;
    if (family == QueueFamily::Mutex) {
        if (const auto it = mutex_owners_.find(key); it != mutex_owners_.end() && it->second.boosted)
            return std::nullopt;
        return drop_mutex_locked(process_id, object, low, high, flags).result;
    }
    if (number == 303)
        return broadcast_condition_locked(process_id, object, low | (std::uint64_t { high } << 32),
            flags).result;
    if (family == QueueFamily::Condition)
        return signal_condition_locked(process_id, object, low | (std::uint64_t { high } << 32),
            sequence, flags, std::nullopt).result;
    return unlock_rwlock_locked(process_id, object, low, high, sequence, flags).result;
}

DarwinPsynchRuntime::WakeOutcome DarwinPsynchRuntime::drop_mutex(
    std::uint32_t process_id, DarwinPsynchObject object,
    std::uint32_t lock_generation, std::uint32_t unlock_generation,
    std::uint32_t flags)
{
    std::lock_guard lock { mutex_ };
    return drop_mutex_locked(process_id, object, lock_generation,
        unlock_generation, flags);
}

bool DarwinPsynchRuntime::consume_condition_prepost(QueueState& queue, std::uint32_t sequence)
{
    const auto prepost = std::find_if(queue.preposts.begin(), queue.preposts.end(),
        [&](const auto& candidate) {
            return candidate.kind == DarwinPsynchWaitKind::Condition &&
                sequence_not_after(sequence, candidate.sequence);
        });
    if (prepost == queue.preposts.end())
        return false;
    if (--prepost->count == 0U)
        queue.preposts.erase(prepost);
    return true;
}

DarwinPsynchRuntime::WaitOutcome DarwinPsynchRuntime::wait_condition(
    DarwinPsynchThread thread, DarwinPsynchObject object,
    std::uint64_t lock_and_signal_generation,
    std::uint32_t unlock_generation, std::optional<MutexDrop> mutex_drop,
    std::uint32_t flags)
{
    std::lock_guard lock { mutex_ };
    WaitOutcome outcome;
    if (mutex_drop) {
        auto dropped = drop_mutex_locked(thread.process_id,
            mutex_drop->object, mutex_drop->lock_generation,
            mutex_drop->unlock_generation, flags);
        append_wakeups(outcome.woken_threads,
            std::move(dropped.woken_threads));
        outcome.mutex_qos_updates = std::move(dropped.mutex_qos_updates);
    }

    const auto key = queue_key(
        thread.process_id, object, flags, QueueFamily::Condition);
    auto& queue = queues_[key];
    const auto lock_sequence =
        static_cast<std::uint32_t>(lock_and_signal_generation) &
        generation_mask;
    if (consume_condition_prepost(queue, lock_sequence)) {
        outcome.result = generation_increment;
        prune_queue_locked(key);
        return outcome;
    }

    static_cast<void>(unlock_generation);
    queue.waiters.push_back(Waiter { thread, lock_sequence,
        DarwinPsynchWaitKind::Condition });
    outcome.blocked = true;
    return outcome;
}

DarwinPsynchRuntime::WakeOutcome DarwinPsynchRuntime::signal_condition(
    std::uint32_t process_id, DarwinPsynchObject object,
    std::uint64_t lock_and_signal_generation,
    std::uint32_t unlock_generation, std::uint32_t flags,
    std::optional<DarwinPsynchThread> target)
{
    std::lock_guard lock { mutex_ };
    return signal_condition_locked(process_id, object, lock_and_signal_generation, unlock_generation, flags, target);
}

DarwinPsynchRuntime::WakeOutcome DarwinPsynchRuntime::signal_condition_locked(
    std::uint32_t process_id, DarwinPsynchObject object,
    std::uint64_t lock_and_signal_generation,
    std::uint32_t unlock_generation, std::uint32_t flags,
    std::optional<DarwinPsynchThread> target)
{
    const auto key =
        queue_key(process_id, object, flags, QueueFamily::Condition);
    auto& queue = queues_[key];
    WakeOutcome outcome;
    const auto upper_sequence =
        static_cast<std::uint32_t>(lock_and_signal_generation) &
        generation_mask;
    const auto signal_sequence =
        (unlock_generation + generation_increment) & generation_mask;
    // L tickets are reserved in user space. Kernel arrival order can differ
    // from ticket order, so prefer the earliest match starting at U + INC.
    auto waiter = queue.waiters.end();
    bool older_waiter = false;
    bool any_eligible = false;
    for (auto it = queue.waiters.begin(); it != queue.waiters.end(); ++it) {
        if (it->kind != DarwinPsynchWaitKind::Condition ||
            !sequence_not_after(it->sequence, upper_sequence))
            continue;
        any_eligible = true;
        if (target && it->thread != *target)
            continue;
        if (!sequence_not_after(signal_sequence, it->sequence)) {
            older_waiter = true;
            continue;
        }
        if (waiter == queue.waiters.end() ||
            sequence_not_after(it->sequence, waiter->sequence))
            waiter = it;
        if (it->sequence == signal_sequence || target)
            break;
    }
    // XNU psynch_cvsignal converts an older match or a missed directed
    // signal with eligible waiters to a broadcast through L.
    if (waiter == queue.waiters.end() && (older_waiter || (target && any_eligible)))
        return broadcast_condition_locked(process_id, object, lock_and_signal_generation, flags);
    if (waiter != queue.waiters.end()) {
        complete_wait_locked(*waiter, 0, outcome.woken_threads);
        queue.waiters.erase(waiter);
        outcome.result = generation_increment;
    } else {
        auto prepost = std::find_if(queue.preposts.begin(),
            queue.preposts.end(), [&](const auto& candidate) {
                return candidate.kind == DarwinPsynchWaitKind::Condition &&
                       candidate.sequence == upper_sequence;
            });
        if (prepost == queue.preposts.end()) {
            queue.preposts.push_back(Prepost { upper_sequence, 1,
                DarwinPsynchWaitKind::Condition });
        } else if (prepost->count < std::numeric_limits<std::uint32_t>::max()) {
            ++prepost->count;
        }
        outcome.result = condition_prepost_bit;
    }
    prune_queue_locked(key);
    return outcome;
}

DarwinPsynchRuntime::WakeOutcome DarwinPsynchRuntime::broadcast_condition(
    std::uint32_t process_id, DarwinPsynchObject object,
    std::uint64_t lock_and_signal_generation,
    std::uint64_t unlock_and_count_generation, std::uint32_t flags)
{
    static_cast<void>(unlock_and_count_generation);
    std::lock_guard lock { mutex_ };
    return broadcast_condition_locked(process_id, object, lock_and_signal_generation, flags);
}

DarwinPsynchRuntime::WakeOutcome DarwinPsynchRuntime::broadcast_condition_locked(
    std::uint32_t process_id, DarwinPsynchObject object,
    std::uint64_t lock_and_signal_generation, std::uint32_t flags)
{
    const auto key =
        queue_key(process_id, object, flags, QueueFamily::Condition);
    auto& queue = queues_[key];
    WakeOutcome outcome;
    const auto upper_sequence =
        static_cast<std::uint32_t>(lock_and_signal_generation) &
        generation_mask;
    for (auto waiter = queue.waiters.begin(); waiter != queue.waiters.end();) {
        if (waiter->kind != DarwinPsynchWaitKind::Condition ||
            !sequence_not_after(waiter->sequence, upper_sequence)) {
            ++waiter;
            continue;
        }
        complete_wait_locked(*waiter, 0, outcome.woken_threads);
        waiter = queue.waiters.erase(waiter);
        outcome.result += generation_increment;
    }
    // A broadcast can race waiters entering the kernel. XNU retains a
    // broadcast entry while its L/S generations are unbalanced, even when
    // some threads have already been woken. The low half of cvudgen is a
    // separate difference field, not the number of outstanding waiters.
    const auto signaled_sequence =
        static_cast<std::uint32_t>(lock_and_signal_generation >> 32U) &
        generation_mask;
    const auto outstanding =
        ((upper_sequence - signaled_sequence) & generation_mask) >> 8U;
    // The broadcast covers earlier preposts in this range as well.
    std::erase_if(queue.preposts, [&](const auto& prepost) {
        return prepost.kind == DarwinPsynchWaitKind::Condition &&
               sequence_not_after(prepost.sequence, upper_sequence);
    });
    if (outstanding > outcome.woken_threads.size()) {
        queue.preposts.push_back(Prepost { upper_sequence,
            outstanding -
                static_cast<std::uint32_t>(outcome.woken_threads.size()),
            DarwinPsynchWaitKind::Condition });
        outcome.result |= condition_prepost_bit;
    }
    prune_queue_locked(key);
    return outcome;
}

void DarwinPsynchRuntime::clear_preposts(std::uint32_t process_id,
    DarwinPsynchObject object, std::uint32_t flags, bool mutex_object)
{
    std::lock_guard lock { mutex_ };
    const auto key = queue_key(process_id, object, flags,
        mutex_object ? QueueFamily::Mutex : QueueFamily::Condition);
    if (auto queue = queues_.find(key); queue != queues_.end()) {
        queue->second.preposts.clear();
    }
    prune_queue_locked(key);
}

DarwinPsynchRuntime::WaitOutcome DarwinPsynchRuntime::wait_rwlock(
    DarwinPsynchThread thread, DarwinPsynchObject object,
    std::uint32_t lock_generation, std::uint32_t unlock_generation,
    std::uint32_t sequence_word, std::uint32_t flags,
    DarwinPsynchWaitKind kind)
{
    static_cast<void>(unlock_generation);
    std::lock_guard lock { mutex_ };
    const auto key =
        queue_key(thread.process_id, object, flags, QueueFamily::RwLock);
    auto& queue = queues_[key];
    // The initial bit remains set across several waiters until the first
    // successful unlock. Keep their queue bookkeeping and any unlock prepost.
    if (!queue.rw)
        queue.rw = RwState { };
    auto& rw = *queue.rw;
    if (kind == DarwinPsynchWaitKind::ReadLock) {
        if (const auto result = try_rw_overlap(rw, lock_generation, sequence_word))
            return { false, *result, { }, { } };
    }
    const auto lock_sequence = lock_generation & generation_mask;
    if (queue.waiters.empty()) {
        if (const auto result = try_rw_prepost(rw, lock_sequence, kind))
            return { false, *result, { }, { } };
    }
    insert_rw_waiter_locked(
        queue, Waiter { thread, lock_sequence, kind });
    if (rw.prepost_count == 0U ||
        !sequence_not_after(lock_sequence, rw.prepost_lock_sequence)) {
        return { true, 0, { }, { } };
    }

    --rw.prepost_count;
    if (rw.prepost_count != 0U)
        return { true, 0, { }, { } };

    const auto prepost_sequence_word = rw.prepost_sequence_word;
    rw.prepost_lock_sequence = 0U;
    rw.prepost_sequence_word = 0x01U;
    auto granted = grant_rwlock_locked(queue, prepost_sequence_word);
    if (const auto result = completed_results_.find(thread);
        result != completed_results_.end()) {
        const auto value = result->second;
        completed_results_.erase(result);
        std::erase(granted.woken_threads, thread);
        return { false, value, std::move(granted.woken_threads), { } };
    }
    return { true, 0, std::move(granted.woken_threads), { } };
}

std::optional<std::uint32_t> DarwinPsynchRuntime::try_rw_overlap(RwState& rw,
    std::uint32_t lock_generation, std::uint32_t sequence_word)
{
    if (rw.overlap_watch &&
        (sequence_word & sequence_save_mask) == 0U &&
        (lock_generation & write_waiter_bit) == 0U) {
        const auto current_sequence = sequence_word & generation_mask;
        const auto high_sequence =
            rw.next_sequence_word & generation_mask;
        const auto low_sequence = rw.last_sequence_word & generation_mask;
        const auto within_grant =
            sequence_not_after(current_sequence, high_sequence) ||
            sequence_not_after(current_sequence, low_sequence);
        if (within_grant) {
            rw.next_sequence_word += generation_increment;
            const auto result = generation_increment |
                                (rw.next_sequence_word & ~generation_mask) |
                                overlap_bit;
            return result;
        }
    }
    return std::nullopt;
}

std::optional<std::uint32_t> DarwinPsynchRuntime::try_rw_prepost(
    RwState& rw, std::uint32_t lock_sequence, DarwinPsynchWaitKind kind)
{
    // The sole arriving waiter consumes the final prepost. Apply the same
    // grant as grant_rwlock_locked without ever queueing or waking a thread.
    if (rw.prepost_count != 1U || !sequence_not_after(lock_sequence, rw.prepost_lock_sequence))
        return std::nullopt;
    const auto sequence_word = rw.prepost_sequence_word;
    rw.prepost_count = 0;
    rw.prepost_lock_sequence = 0;
    rw.prepost_sequence_word = 0x01U;
    begin_rw_grant(rw, sequence_word);
    rw.overlap_watch = kind == DarwinPsynchWaitKind::ReadLock;
    const auto result = generation_increment | (rw.overlap_watch ? 0U : kernel_bit | exclusive_bit);
    rw.next_sequence_word = (sequence_word & generation_mask) + result;
    return result;
}

DarwinPsynchRuntime::WakeOutcome DarwinPsynchRuntime::unlock_rwlock(
    std::uint32_t process_id, DarwinPsynchObject object,
    std::uint32_t lock_generation, std::uint32_t unlock_generation,
    std::uint32_t sequence_word, std::uint32_t flags)
{
    std::lock_guard lock { mutex_ };
    return unlock_rwlock_locked(process_id, object, lock_generation, unlock_generation, sequence_word, flags);
}

DarwinPsynchRuntime::WakeOutcome DarwinPsynchRuntime::unlock_rwlock_locked(
    std::uint32_t process_id, DarwinPsynchObject object,
    std::uint32_t lock_generation, std::uint32_t unlock_generation,
    std::uint32_t sequence_word, std::uint32_t flags)
{
    const auto key =
        queue_key(process_id, object, flags, QueueFamily::RwLock);
    auto& queue = queues_[key];
    if (!queue.rw)
        queue.rw = RwState { };
    auto& rw = *queue.rw;
    const auto lock_sequence = lock_generation & generation_mask;
    const auto unlock_sequence = unlock_generation & generation_mask;

    if (rw.has_last_unlock &&
        !sequence_not_after(rw.last_unlock_sequence, unlock_sequence)) {
        return { };
    }

    const auto generation_count = [](std::uint32_t upper,
                                      std::uint32_t lower) {
        return ((upper - lower) & generation_mask) >> 8U;
    };
    const auto expected_waiters =
        generation_count(lock_sequence, unlock_sequence);
    const auto queued_waiters = static_cast<std::uint32_t>(std::ranges::count_if(
        queue.waiters, [&](const auto& waiter) {
            return sequence_not_after(waiter.sequence, lock_sequence);
        }));
    if (queued_waiters < expected_waiters) {
        // Unlock syscalls can arrive out of order. Keep a prepost made for
        // a later handoff so its pending tickets can still trigger the grant.
        if (rw.prepost_count != 0U &&
            !sequence_not_after(rw.prepost_sequence_word & generation_mask,
                sequence_word & generation_mask)) {
            return { };
        }
        rw.prepost_count = expected_waiters - queued_waiters;
        rw.prepost_lock_sequence = lock_sequence;
        rw.prepost_sequence_word = sequence_word;
        return { lock_generation, { }, { } };
    }

    rw.prepost_count = 0U;
    rw.prepost_lock_sequence = 0U;
    rw.prepost_sequence_word = 0x01U;
    return grant_rwlock_locked(queue, sequence_word);
}

void DarwinPsynchRuntime::insert_rw_waiter_locked(
    QueueState& queue, Waiter waiter)
{
    const auto position = std::find_if(queue.waiters.begin(),
        queue.waiters.end(), [&](const auto& candidate) {
            return waiter.sequence != candidate.sequence &&
                   sequence_not_after(waiter.sequence, candidate.sequence);
        });
    queue.waiters.insert(position, std::move(waiter));
}

void DarwinPsynchRuntime::begin_rw_grant(RwState& rw, std::uint32_t sequence_word)
{
    rw.last_sequence_word = sequence_word;
    rw.last_unlock_sequence = sequence_word & generation_mask;
    rw.has_last_unlock = true;
    rw.overlap_watch = false;
}

DarwinPsynchRuntime::WakeOutcome DarwinPsynchRuntime::grant_rwlock_locked(
    QueueState& queue, std::uint32_t sequence_word)
{
    WakeOutcome outcome;
    auto& rw = *queue.rw;
    begin_rw_grant(rw, sequence_word);
    if (queue.waiters.empty()) {
        rw.next_sequence_word = sequence_word;
        return outcome;
    }

    if (queue.waiters.front().kind == DarwinPsynchWaitKind::WriteLock) {
        const auto waiter = queue.waiters.front();
        queue.waiters.pop_front();
        const auto another_writer = std::ranges::any_of(queue.waiters,
            [](const auto& candidate) {
                return candidate.kind == DarwinPsynchWaitKind::WriteLock;
            });
        const auto result = generation_increment | kernel_bit | exclusive_bit |
                            (another_writer ? write_waiter_bit : 0U);
        rw.next_sequence_word =
            (sequence_word & generation_mask) + result;
        complete_wait_locked(waiter, result, outcome.woken_threads);
        return outcome;
    }

    std::vector<Waiter> granted;
    std::uint32_t generation_delta = 0U;
    while (!queue.waiters.empty() &&
           queue.waiters.front().kind == DarwinPsynchWaitKind::ReadLock) {
        granted.push_back(queue.waiters.front());
        queue.waiters.pop_front();
        generation_delta += generation_increment;
    }
    const auto writer_pending = std::ranges::any_of(queue.waiters,
        [](const auto& candidate) {
            return candidate.kind == DarwinPsynchWaitKind::WriteLock;
        });
    const auto result = generation_delta |
                        (writer_pending ? kernel_bit | write_waiter_bit : 0U);
    rw.next_sequence_word = (sequence_word & generation_mask) + result;
    rw.overlap_watch = !writer_pending;
    for (const auto& waiter : granted)
        complete_wait_locked(waiter, result, outcome.woken_threads);
    return outcome;
}

std::optional<std::uint32_t> DarwinPsynchRuntime::take_result(
    DarwinPsynchThread thread)
{
    std::lock_guard lock { mutex_ };
    const auto found = completed_results_.find(thread);
    if (found == completed_results_.end())
        return std::nullopt;
    const auto result = found->second;
    completed_results_.erase(found);
    release_mutex_grant_locked(thread);
    return result;
}

DarwinPsynchRuntime::MutexQosUpdates DarwinPsynchRuntime::cancel_wait(
    DarwinPsynchThread thread, bool retiring)
{
    std::lock_guard lock { mutex_ };
    MutexQosUpdates updates;
    completed_results_.erase(thread);
    release_mutex_grant_locked(thread);
    // An empty RW wait list can still carry an unlock prepost or an overlap
    // grant for a thread that has not entered the kernel yet. Cancellation
    // must preserve that state even for private locks in other processes.
    for (auto queue = queues_.begin(); queue != queues_.end();) {
        std::erase_if(queue->second.waiters,
            [&](const auto& waiter) { return waiter.thread == thread; });
        if (queue->second.waiters.empty()) {
            if (auto owner = mutex_owners_.find(queue->first); owner != mutex_owners_.end())
                update_mutex_owner(owner->first, owner->second,
                    owner->second.thread, owner->second.thread_id, false, updates);
        }
        if (queue->second.waiters.empty() &&
            ((queue->second.preposts.empty() &&
                 !queue->second.rw) ||
                (queue->first.process_shared &&
                    queue->first.shared_identity.backing.expired())))
            queue = queues_.erase(queue);
        else
            ++queue;
    }
    if (retiring) {
        for (auto owner = mutex_owners_.begin(); owner != mutex_owners_.end();) {
            if (owner->second.thread == thread) {
                update_mutex_owner(owner->first, owner->second,
                    std::nullopt, 0U, false, updates);
                ++owner;
            } else {
                ++owner;
            }
        }
    }
    std::erase_if(mutex_owners_, [&](const auto& owner) {
        return owner.second.pending_grants == 0U && !queues_.contains(owner.first);
    });
    return updates;
}

DarwinPsynchRuntime::MutexQosUpdates DarwinPsynchRuntime::clear_process(
    std::uint32_t process_id)
{
    std::lock_guard lock { mutex_ };
    MutexQosUpdates updates;
    for (auto owner = mutex_owners_.begin(); owner != mutex_owners_.end();) {
        if (owner->first.process_id == process_id) {
            update_mutex_owner(owner->first, owner->second,
                std::nullopt, 0U, false, updates);
            owner = mutex_owners_.erase(owner);
        } else {
            ++owner;
        }
    }
    std::erase_if(completed_results_, [&](const auto& entry) {
        return entry.first.process_id == process_id;
    });
    std::erase_if(completed_mutex_grants_, [&](const auto& entry) {
        return entry.first.process_id == process_id;
    });
    for (auto queue = queues_.begin(); queue != queues_.end();) {
        std::erase_if(queue->second.waiters, [&](const auto& waiter) {
            return waiter.thread.process_id == process_id;
        });
        // Private RW state belongs to its process, not to whichever thread
        // or unrelated process happens to exit while its wait list is empty.
        const auto private_process_queue = !queue->first.process_shared &&
                                           queue->first.process_id == process_id;
        if (private_process_queue ||
            (queue->second.waiters.empty() &&
            ((queue->second.preposts.empty() &&
                 !queue->second.rw) ||
                (queue->first.process_shared &&
                    queue->first.shared_identity.backing.expired())))) {
            queue = queues_.erase(queue);
        } else {
            ++queue;
        }
    }
    return updates;
}

} // namespace ilemu
