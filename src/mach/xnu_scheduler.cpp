// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Model guest thread run queues, priorities, time slices, realtime
// policy and preemption.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/kern/sched.h
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/kern/sched_prim.c
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/kern/priority.c

#include "mach/xnu_scheduler.hpp"
#include "foundation/performance.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ilemu {

namespace {

    std::uint64_t saturating_add(std::uint64_t left, std::uint64_t right)
    {
        if (right > std::numeric_limits<std::uint64_t>::max() - left) {
            return std::numeric_limits<std::uint64_t>::max();
        }
        return left + right;
    }

    std::uint64_t decay_usage(std::uint64_t usage, std::uint64_t ticks)
    {
        // XNU priority.c sched_decay_shifts, shared by 792.24.17,
        // 4903.241.1 and 12377.121.6. Catch up a missed interval once using
        // the native fixed-point approximation, rather than repeatedly
        // rounding a single-tick decay. A normal tick remains 5/8.
        struct DecayShift { unsigned first; int second; };
        static constexpr std::array<DecayShift,
            xnu::scheduler::scheduling_usage_decay_ticks> shifts {{
            {1,1}, {1,3}, {1,-3}, {2,-7}, {3,5}, {3,-5}, {4,-8}, {5,7},
            {5,-7}, {6,-10}, {7,10}, {7,-9}, {8,-11}, {9,12}, {9,-11}, {10,-13},
            {11,14}, {11,-13}, {12,-15}, {13,17}, {13,-15}, {14,-17}, {15,19}, {16,18},
            {16,-19}, {17,22}, {18,20}, {18,-20}, {19,26}, {20,22}, {20,-22}, {21,-27}
        }};
        if (ticks >= shifts.size())
            return 0;
        const auto [first, second] = shifts[static_cast<std::size_t>(ticks)];
        return second > 0 ? (usage >> first) + (usage >> second)
                          : (usage >> first) - (usage >> -second);
    }

} // namespace

XnuScheduler::XnuScheduler(std::uint64_t quantum_ticks,
    std::uint64_t scheduler_tick_ticks, std::size_t processor_count,
    std::uint32_t guest_ticks_per_second, std::int32_t minimum_user_priority,
    SchedulerLoadProfile load_profile)
    : processor_run_queues_(processor_count)
    , processor_contexts_(processor_count)
    , scheduler_load_ { load_profile }
    , quantum_ticks_ { quantum_ticks }
    , scheduler_tick_ticks_ { scheduler_tick_ticks }
    , guest_ticks_per_second_ { guest_ticks_per_second }
    , minimum_user_priority_ { minimum_user_priority }
    , minimum_realtime_computation_ticks_ { std::max<std::uint64_t>(1,
          static_cast<std::uint64_t>(guest_ticks_per_second) * 50 /
              xnu::scheduler::microseconds_per_second) }
    , maximum_realtime_computation_ticks_ { std::max<std::uint64_t>(1,
          static_cast<std::uint64_t>(guest_ticks_per_second) * 50'000 /
              xnu::scheduler::microseconds_per_second) }
{
    if (quantum_ticks_ == 0 || scheduler_tick_ticks_ == 0 ||
        guest_ticks_per_second == 0 || processor_run_queues_.empty()) {
        throw std::invalid_argument {
            "XNU scheduler intervals must be non-zero"
        };
    }
    if (minimum_user_priority < xnu::scheduler::minimum_priority ||
        minimum_user_priority > xnu::scheduler::maximum_user_priority) {
        throw std::invalid_argument { "XNU user priority floor is out of range" };
    }
    priority_usage_shift_ = priority_usage_shift(scheduler_tick_ticks_);
}

void XnuScheduler::set_dispatch_diagnostics(bool enabled)
{
    dispatch_diagnostics_enabled_ = enabled;
    // A perf window must not inherit queue age from before its semantic
    // boundary. Existing runnable threads begin producing samples only after
    // their next in-window enqueue.
    for (auto& [thread, record] : threads_) {
        static_cast<void>(thread);
        record.enqueued_at = { };
    }
}

bool XnuScheduler::register_thread(
    XnuThreadId thread, std::int32_t base_priority, bool runnable)
{
    // Finish all allocating operations before charging either state. A new
    // thread starts unbound and non-realtime, so its queue links are intrusive.
    const auto [task, new_task] = task_history_.try_emplace(thread.process);
    auto iterator = threads_.end();
    try {
        const auto [position, inserted] = threads_.try_emplace(thread);
        if (!inserted)
            return false;
        iterator = position;
        auto& record = iterator->second;
        record.id = thread;
        if (usage_records_.capacity() < threads_.size())
            usage_records_.reserve(std::bit_ceil(threads_.size()));
        record.task = &task->second;
        record.info.base_priority = clamp_priority(base_priority);
        record.legacy_base_priority = record.info.base_priority;
        if (const auto policy = task_qos_policies_.find(thread.process);
            policy != task_qos_policies_.end())
            record.task_qos = policy->second;
        record.info.scheduled_priority = record.info.base_priority;
        record.info.remaining_quantum = quantum_ticks_;
        record.info.scheduler_stamp = scheduler_tick_;
        recompute_priority(thread, record);
        process_threads_[thread.process].insert(thread);
    } catch (...) {
        if (iterator != threads_.end()) {
            unindex_thread(iterator->second);
            threads_.erase(iterator);
        }
        if (new_task)
            task_history_.erase(task);
        throw;
    }
    auto& record = iterator->second;
    // Publish only after registration succeeds. Map nodes survive rehash.
    if (new_task && thread.process < task_history_direct_.size())
        task_history_direct_[thread.process] = record.task;
    if (runnable) {
        transition_state(record, XnuThreadState::Runnable);
        performance_counters().record_scheduler_runnable_transition();
        begin_runnable_generation(record);
        enqueue(record, QueuePosition::Back);
    } else {
        ++waiting_count_;
    }
    return true;
}

bool XnuScheduler::remove_thread(XnuThreadId thread, std::uint64_t pending_ticks)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return false;
    retire_thread(iterator, pending_ticks);
    return true;
}

void XnuScheduler::retire_thread(ThreadMap::iterator iterator, std::uint64_t pending_ticks)
{
    auto& record = iterator->second;
    finish_host_await(record);
    if (record.info.state == XnuThreadState::Waiting) {
        --waiting_count_;
    } else {
        transition_state(record, XnuThreadState::Waiting);
    }
    release_processor_context(record);
    auto& retired = record.task->terminated_user_ticks;
    retired = saturating_add(retired, saturating_add(record.user_ticks, pending_ticks));
    remove_from_queue(record.id, record);
    unindex_thread(record);
    untrack_usage(record);
    threads_.erase(iterator);
}

std::size_t XnuScheduler::remove_process(std::uint32_t process)
{
    const auto process_iterator = process_threads_.find(process);
    // remove_thread erases the process index with its last thread. Count
    // down so we never consult that index after the final removal.
    const auto count = process_iterator == process_threads_.end()
        ? 0U : process_iterator->second.size();
    for (auto remaining = count; remaining; --remaining)
        static_cast<void>(remove_thread(*process_iterator->second.begin()));
    if (process < task_history_direct_.size())
        task_history_direct_[process] = nullptr;
    task_history_.erase(process);
    task_qos_policies_.erase(process);
    return count;
}

bool XnuScheduler::replace_process_threads(
    XnuThreadId survivor, std::int32_t base_priority,
    const PendingThreadTicksQuery& pending_ticks)
{
    const auto current = threads_.find(survivor);
    if (current == threads_.end())
        return false;
    // exec retains its caller's CPU history and retires the other threads.
    const auto user_ticks = current->second.user_ticks;
    const auto processor = current->second.info.last_processor;
    const bool installed = processor && processor_contexts_[*processor] == survivor;
    current->second.user_ticks = 0;
    const auto& owned = process_threads_.at(survivor.process);
    if (owned.size() == 1U) {
        retire_thread(current, 0);
    } else {
        // Keep a snapshot across the caller's pending-tick queries.
        const std::vector<XnuThreadId> previous { owned.begin(), owned.end() };
        for (const auto thread : previous)
            static_cast<void>(remove_thread(thread,
                thread != survivor && pending_ticks ? pending_ticks(thread) : 0));
    }
    static_cast<void>(register_thread(survivor, base_priority));
    auto& replacement = threads_.at(survivor);
    replacement.user_ticks = user_ticks;
    // exec replaces the task image, not the current native thread context.
    if (installed) {
        replacement.info.last_processor = processor;
        processor_contexts_[*processor] = survivor;
    }
    return true;
}

std::size_t XnuScheduler::process_runnable_count(std::uint32_t process) const
{
    const auto* task = find_task_history(process);
    return task ? task->runnable_count : 0U;
}

void XnuScheduler::queued_threads_by_age(
    std::uint32_t process, std::vector<XnuThreadId>& result) const
{
    result.clear();
    const auto* task = find_task_history(process);
    if (!task || !task->rank.first)
        return;
    result.reserve(task->runnable_count);
    bool ordered = true;
    std::uint64_t last_age = 0;
    for (auto* item = task->rank.first; item; item = item->rank.next) {
        result.push_back(item->id);
        ordered &= last_age <= item->runnable_enqueue_sequence;
        last_age = item->runnable_enqueue_sequence;
    }
    if (ordered)
        return;
    // Use the same FIFO age as oldest_runnable_thread. A priority change
    // can move a ready thread between queues without renewing its age.
    std::ranges::sort(result, {}, [this](XnuThreadId thread) {
        return threads_.at(thread).runnable_enqueue_sequence;
    });
}

std::size_t XnuScheduler::runnable_count_at_or_above_priority(
    std::int32_t priority) const
{
    const auto minimum = clamp_priority(priority);
    if (!minimum || !runnable_count_)
        return runnable_count_;
    // Queue membership already tracks priority changes, binding and blocking.
    // Count only populated priority buckets instead of visiting sleeping and
    // running threads on every host cooperation budget query.
    const auto count_queue = [minimum](const RunQueue& queue) {
        std::size_t count = 0;
        if (queue.high_queue < minimum)
            return count;
        if (queue.high_queue == minimum)
            return queue.counts[static_cast<std::size_t>(minimum)];
        const auto first_word = static_cast<std::size_t>(minimum) / 32U;
        const auto last_word = static_cast<std::size_t>(queue.high_queue) / 32U;
        for (auto word_index = first_word;
             word_index <= last_word; ++word_index) {
            auto word = queue.bitmap[word_index];
            if (word_index == first_word)
                word &= ~std::uint32_t { 0 } << (minimum % 32);
            while (word != 0) {
                const auto priority_index =
                    word_index * 32U +
                    static_cast<std::size_t>(std::countr_zero(word));
                count += queue.counts[priority_index];
                word &= word - 1U;
            }
        }
        return count;
    };
    auto count = count_queue(processor_set_run_queue_);
    if (processor_set_run_queue_.count == runnable_count_)
        return count;
    for (const auto& queue : processor_run_queues_)
        count += count_queue(queue);
    return count;
}

std::optional<XnuThreadId> XnuScheduler::oldest_runnable_thread(
    std::uint32_t process, std::optional<XnuThreadId> excluded) const
{
    const std::array processes { process };
    return oldest_runnable_thread(std::span { processes }, excluded);
}

std::optional<XnuThreadId> XnuScheduler::oldest_runnable_thread(
    std::span<const std::uint32_t> processes,
    std::optional<XnuThreadId> excluded) const
{
    std::optional<XnuThreadId> oldest;
    std::uint64_t oldest_enqueue_sequence =
        std::numeric_limits<std::uint64_t>::max();
    for (const auto process : processes) {
        const auto* task = find_task_history(process);
        if (!task)
            continue;
        // The per-task priority list contains only queued records.
        for (auto* item = task->rank.first; item; item = item->rank.next) {
            if (excluded == item->id)
                continue;
            if (!oldest || item->runnable_enqueue_sequence < oldest_enqueue_sequence) {
                oldest = item->id;
                oldest_enqueue_sequence = item->runnable_enqueue_sequence;
            }
        }
    }
    return oldest;
}

std::optional<XnuThreadId> XnuScheduler::oldest_runnable_thread(
    std::span<const XnuThreadId> candidates) const
{
    std::optional<XnuThreadId> oldest;
    std::uint64_t sequence = std::numeric_limits<std::uint64_t>::max();
    for (const auto thread : candidates) {
        const auto found = threads_.find(thread);
        if (found != threads_.end() && found->second.queued &&
            (!oldest || found->second.runnable_enqueue_sequence < sequence)) {
            oldest = thread;
            sequence = found->second.runnable_enqueue_sequence;
        }
    }
    return oldest;
}

std::optional<XnuThreadId> XnuScheduler::oldest_runnable_thread_except(
    std::optional<XnuThreadId> excluded) const
{
    return age_order_.head(&ThreadRecord::age, excluded);
}

std::optional<XnuThreadId> XnuScheduler::highest_priority_runnable_thread(
    std::uint32_t process, std::optional<XnuThreadId> excluded) const
{
    const auto* task = find_task_history(process);
    return !task ? std::nullopt
        : task->rank.head(&ThreadRecord::rank, excluded);
}

bool XnuScheduler::make_runnable(XnuThreadId thread)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return false;
    make_record_runnable(iterator->second);
    return true;
}

void XnuScheduler::make_record_runnable(ThreadRecord& record)
{
    const auto host_continuation = record.host_await;
    finish_host_await(record);
    if (record.suspend_count != 0) {
        record.resume_runnable = true;
        return;
    }
    if (record.info.state == XnuThreadState::Running || record.queued)
        return;
    if (record.info.state == XnuThreadState::Waiting) {
        --waiting_count_;
        performance_counters().record_scheduler_runnable_transition();
        performance_counters().record_scheduler_wakeup(false, false);
    }
    transition_state(record, XnuThreadState::Runnable);
    begin_runnable_generation(record);
    if (!host_continuation) {
        record.info.remaining_quantum = quantum_for(record);
        record.info.computation_metered = 0;
    }
    if (record.info.realtime && !host_continuation) {
        record.info.realtime_deadline = saturating_add(
            realtime_clock_ticks_, record.info.realtime_constraint);
    }
    enqueue(record, QueuePosition::Back);
}

std::size_t XnuScheduler::suspend_process(std::uint32_t process)
{
    const auto process_iterator = process_threads_.find(process);
    if (process_iterator == process_threads_.end())
        return 0;

    std::size_t changed = 0;
    for (const auto thread : process_iterator->second) {
        if (suspend_thread(thread, XnuThreadSuspension::Process))
            ++changed;
    }
    return changed;
}

std::size_t XnuScheduler::resume_process(std::uint32_t process)
{
    const auto process_iterator = process_threads_.find(process);
    if (process_iterator == process_threads_.end())
        return 0;

    std::size_t changed = 0;
    for (const auto thread : process_iterator->second) {
        if (resume_thread(thread, XnuThreadSuspension::Process))
            ++changed;
    }
    return changed;
}

XnuThreadWakeResult XnuScheduler::wake_thread(XnuThreadId thread)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return { };
    auto& record = iterator->second;
    // Guest IPC/signals cannot complete a host implementation ticket. Their
    // retained events will be delivered after its serial completion.
    if (record.host_await)
        return { true, false };
    if (record.execution_pending) {
        if (record.suspend_count != 0)
            record.resume_runnable = true;
        if (record.wake_pending)
            return XnuThreadWakeResult { true, false };
        record.wake_pending = true;
        const auto preempt = record.suspend_count == 0;
        performance_counters().record_scheduler_wakeup(true, preempt);
        return XnuThreadWakeResult { true, preempt };
    }
    // A queued runnable thread already has a scheduler-visible wake. The
    // caller still records/finishes its Mach event, but need not repeat the
    // preemption query for an unchanged queue state.
    if (record.queued || record.suspend_count != 0) {
        if (record.suspend_count != 0)
            record.resume_runnable = true;
        return XnuThreadWakeResult { true, false };
    }
    make_record_runnable(record);
    return { true, true };
}

bool XnuScheduler::block(XnuThreadId thread)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return false;
    block_record(iterator->second);
    return true;
}

void XnuScheduler::block_record(ThreadRecord& record)
{
    record.host_resume_allowed = false;
    finish_host_await(record);
    if (!record.execution_pending)
        release_processor_context(record);
    const auto was_waiting = record.info.state == XnuThreadState::Waiting;
    remove_from_queue(record.id, record);
    record.enqueued_at = { };
    transition_state(record, XnuThreadState::Waiting);
    if (!was_waiting) {
        ++waiting_count_;
        performance_counters().record_scheduler_block();
    }
    record.info.remaining_quantum = quantum_for(record);
    record.info.computation_metered = 0;
    if (record.suspend_count != 0)
        record.resume_runnable = false;
}

bool XnuScheduler::suspend_thread(XnuThreadId thread, XnuThreadSuspension reason)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end() ||
        iterator->second.suspend_count ==
            std::numeric_limits<std::uint32_t>::max()) {
        return false;
    }

    auto& record = iterator->second;
    record.host_resume_allowed = false;
    ++record.suspension_counts[static_cast<std::size_t>(reason)];
    if (record.suspend_count++ != 0)
        return true;
    record.resume_runnable = record.info.state == XnuThreadState::Runnable ||
                             record.info.state == XnuThreadState::Running;
    if (record.info.state != XnuThreadState::Waiting) {
        if (!record.execution_pending)
            release_processor_context(record);
        remove_from_queue(thread, record);
        record.enqueued_at = { };
        transition_state(record, XnuThreadState::Waiting);
        ++waiting_count_;
        performance_counters().record_scheduler_block();
    }
    return true;
}

bool XnuScheduler::resume_thread(XnuThreadId thread, XnuThreadSuspension reason)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end() ||
        iterator->second.suspension_counts[static_cast<std::size_t>(reason)] == 0)
        return false;

    auto& record = iterator->second;
    --record.suspension_counts[static_cast<std::size_t>(reason)];
    --record.suspend_count;
    if (record.suspend_count != 0)
        return true;
    if (!record.resume_runnable) {
        if (record.host_await) {
            --waiting_count_;
            transition_state(record, XnuThreadState::HostAwait);
        }
        return true;
    }
    record.resume_runnable = false;
    --waiting_count_;
    transition_state(record, XnuThreadState::Runnable);
    begin_runnable_generation(record);
    record.info.remaining_quantum = quantum_for(record);
    record.info.computation_metered = 0;
    performance_counters().record_scheduler_runnable_transition();
    performance_counters().record_scheduler_wakeup(false, false);
    enqueue(record, QueuePosition::Back);
    return true;
}

bool XnuScheduler::set_base_priority(XnuThreadId thread, std::int32_t priority)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return false;
    apply_base_priority(iterator->second, priority);
    return true;
}

void XnuScheduler::apply_base_priority(ThreadRecord& record, std::int32_t priority)
{
    const auto clamped = clamp_priority(priority);
    const auto previous_qos = std::exchange(record.info.requested_qos, {});
    record.legacy_base_priority = clamped;
    if (record.info.base_priority == clamped &&
        previous_qos.tier == XnuQosTier::Unspecified)
        return;
    record.info.base_priority = clamped;
    recompute_priority(record.id, record);
}

bool XnuScheduler::set_precedence(XnuThreadId thread,
    std::int32_t task_priority, std::int32_t importance)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return false;
    apply_precedence(iterator->second, task_priority, importance);
    return true;
}

void XnuScheduler::apply_precedence(ThreadRecord& record,
    std::int32_t task_priority, std::int32_t importance)
{
    record.importance = importance;
    const auto priority = static_cast<std::int32_t>(std::clamp<std::int64_t>(
        static_cast<std::int64_t>(task_priority) + std::clamp(importance,
            -xnu::scheduler::maximum_priority, xnu::scheduler::maximum_priority),
        minimum_user_priority_, xnu::scheduler::maximum_user_priority));
    if (record.info.failsafe) {
        record.failsafe_saved_base_priority = priority;
        if (record.failsafe_saved_realtime)
            return;
    }
    apply_base_priority(record, priority);
}

bool XnuScheduler::set_legacy_daemon_background(XnuThreadId thread,
    std::int32_t task_priority, bool background)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return false;
    auto& record = iterator->second;
    if (background) {
        if (record.legacy_daemon_background)
            return true;
        record.legacy_daemon_saved_importance = record.importance;
        record.legacy_daemon_background = true;
        apply_precedence(record, task_priority, std::numeric_limits<std::int32_t>::min());
    } else {
        record.legacy_daemon_background = false;
        apply_precedence(record, task_priority,
            std::exchange(record.legacy_daemon_saved_importance, 0));
    }
    return true;
}

bool XnuScheduler::save_legacy_daemon_importance(XnuThreadId thread,
    std::int32_t importance)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end() ||
        !iterator->second.legacy_daemon_background)
        return false;
    // proc_setthread_saved_importance changes only the value to restore;
    // it neither changes current precedence nor exits self-backgrounding.
    iterator->second.legacy_daemon_saved_importance = importance;
    return true;
}

bool XnuScheduler::set_task_priority(XnuThreadId thread, std::int32_t priority)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return false;
    auto& record = iterator->second;
    if (record.info.requested_qos.tier == XnuQosTier::Unspecified) {
        apply_precedence(record, priority, record.importance);
        return true;
    }
    record.legacy_base_priority = static_cast<std::int32_t>(std::clamp<std::int64_t>(
        static_cast<std::int64_t>(priority) + std::clamp(record.importance,
            -xnu::scheduler::maximum_priority, xnu::scheduler::maximum_priority),
        minimum_user_priority_, xnu::scheduler::maximum_user_priority));
    return true;
}

bool XnuScheduler::set_legacy_policy(XnuThreadId thread, bool timeshare,
    std::int32_t task_priority, std::int32_t priority)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return false;
    auto& record = iterator->second;
    // XNU 792 through 2782 accept but ignore legacy changes to an RT thread,
    // including a thread temporarily demoted by the scheduler failsafe.
    if (record.info.realtime ||
        (record.info.failsafe && record.failsafe_saved_realtime))
        return true;
    // User tasks have max_priority 63, below the reserved/kernel bands.
    const auto base = priority >= xnu::scheduler::maximum_user_priority
        ? xnu::scheduler::maximum_user_priority
        : static_cast<std::int32_t>(std::clamp<std::int64_t>(
              static_cast<std::int64_t>(priority) -
                  xnu::scheduler::default_base_priority + task_priority,
              xnu::scheduler::minimum_priority, xnu::scheduler::maximum_user_priority));
    apply_timeshare(record, timeshare);
    apply_precedence(record, task_priority, base - task_priority);
    return true;
}

bool XnuScheduler::set_requested_qos(XnuThreadId thread, XnuThreadQosPolicy policy)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end() || !policy.valid())
        return false;
    auto& record = iterator->second;
    record.info.requested_qos = policy;
    const auto priority = policy.tier == XnuQosTier::Unspecified
        ? record.legacy_base_priority : policy.priority();
    if (record.info.failsafe)
        record.failsafe_saved_base_priority = priority;
    else
        record.info.base_priority = priority;
    recompute_priority(thread, record);
    return true;
}

void XnuScheduler::set_task_qos_policy(std::uint32_t process, XnuTaskQosPolicy policy)
{
    const auto previous = task_qos_policies_.find(process);
    if (previous != task_qos_policies_.end() && previous->second == policy)
        return;
    task_qos_policies_.insert_or_assign(process, policy);
    const auto owned = process_threads_.find(process);
    if (owned == process_threads_.end())
        return;
    for (const auto thread : owned->second) {
        auto& record = threads_.at(thread);
        record.task_qos = policy;
        recompute_priority(thread, record);
    }
}

void XnuScheduler::set_task_background(std::uint32_t process, bool background)
{
    XnuTaskQosPolicy policy;
    if (const auto current = task_qos_policies_.find(process);
        current != task_qos_policies_.end())
        policy = current->second;
    if (policy.background != background) {
        policy.background = background;
        set_task_qos_policy(process, policy);
    }
}

bool XnuScheduler::set_qos_override_priority(
    XnuThreadId thread, std::optional<std::int32_t> priority)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return false;
    if (priority)
        priority = std::clamp(*priority, xnu::scheduler::minimum_priority,
            xnu::scheduler::maximum_user_priority);
    auto& record = iterator->second;
    if (record.info.qos_override_priority == priority)
        return true;
    record.info.qos_override_priority = priority;
    recompute_priority(thread, record);
    return true;
}

bool XnuScheduler::promote_user_thread(XnuThreadId owner, XnuThreadId donor,
    XnuUserPromotionToken& token, bool new_promotion)
{
    const auto target = threads_.find(owner);
    const auto source = threads_.find(donor);
    if (target == threads_.end() || source == threads_.end())
        return false;
    const auto& promoter = source->second;
    token.base_priority = std::max(token.base_priority,
        std::min(promoter.info.effective_base_priority,
            xnu::scheduler::maximum_user_priority));
    token.qos = std::max(token.qos, promoter.task_qos.promotion_qos(
        promoter.info.requested_qos, promoter.info.qos_override_priority
            ? &*promoter.info.qos_override_priority : nullptr,
        promoter.info.user_promotion.qos));
    auto& record = target->second;
    if (new_promotion)
        ++record.info.user_promotions;
    else
        assert(record.info.user_promotions != 0);
    record.info.user_promotion.base_priority = std::max(
        record.info.user_promotion.base_priority, token.base_priority);
    record.info.user_promotion.qos = std::max(
        record.info.user_promotion.qos, token.qos);
    recompute_priority(owner, record);
    return true;
}

bool XnuScheduler::drop_user_thread_promotion(XnuThreadId owner)
{
    const auto target = threads_.find(owner);
    if (target == threads_.end())
        return false;
    auto& record = target->second;
    assert(record.info.user_promotions != 0);
    if (--record.info.user_promotions == 0) {
        record.info.user_promotion = {};
        recompute_priority(owner, record);
    }
    return true;
}

bool XnuScheduler::depress(XnuThreadId thread, std::uint64_t duration_ticks)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return false;
    auto& record = iterator->second;
    if (record.info.depressed)
        return true;
    const auto was_queued = record.queued;
    if (was_queued)
        remove_from_queue(thread, record);
    record.info.depressed = true;
    record.info.scheduled_priority = xnu::scheduler::minimum_priority;
    if (duration_ticks != 0) {
        record.depression_deadline =
            saturating_add(elapsed_ticks_, duration_ticks);
        index_depression(thread, record);
    } else {
        record.depression_deadline.reset();
    }
    if (was_queued)
        enqueue(record, QueuePosition::Back);
    return true;
}

bool XnuScheduler::bind_thread(
    XnuThreadId thread, std::optional<std::size_t> processor)
{
    if (processor && *processor >= processor_run_queues_.size())
        return false;
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return false;
    auto& record = iterator->second;
    if (record.info.bound_processor == processor)
        return true;
    const auto was_queued = record.queued;
    if (was_queued)
        remove_from_queue(thread, record);
    record.info.bound_processor = processor;
    if (was_queued)
        enqueue(record, QueuePosition::Back);
    return true;
}

bool XnuScheduler::set_timeshare(XnuThreadId thread, bool timeshare)
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return false;
    apply_timeshare(iterator->second, timeshare);
    return true;
}

void XnuScheduler::apply_timeshare(ThreadRecord& record, bool timeshare)
{
    if (record.info.failsafe) {
        record.failsafe_saved_realtime = false;
        record.failsafe_saved_timeshare = timeshare;
        return;
    }
    if (!record.info.realtime && record.info.timeshare == timeshare)
        return;
    record.info.realtime = false;
    record.info.timeshare = timeshare;
    record.refresh_rank();
    record.info.remaining_quantum = quantum_ticks_;
    recompute_priority(record.id, record);
}

bool XnuScheduler::set_realtime(XnuThreadId thread, std::uint64_t period_ticks,
    std::uint64_t computation_ticks, std::uint64_t constraint_ticks,
    bool preemptible)
{
    const auto iterator = threads_.find(thread);
    return iterator != threads_.end() && apply_realtime(iterator->second,
        period_ticks, computation_ticks, constraint_ticks, preemptible);
}

bool XnuScheduler::apply_realtime(ThreadRecord& record, std::uint64_t period_ticks,
    std::uint64_t computation_ticks, std::uint64_t constraint_ticks,
    bool preemptible)
{
    if (constraint_ticks < computation_ticks ||
        computation_ticks < minimum_realtime_computation_ticks_ ||
        computation_ticks > maximum_realtime_computation_ticks_) {
        return false;
    }
    const auto thread = record.id;
    if (record.info.failsafe) {
        record.failsafe_saved_realtime = true;
        record.failsafe_saved_timeshare = false;
        record.info.realtime_preemptible = preemptible;
        record.info.realtime_period = period_ticks;
        record.info.realtime_computation = computation_ticks;
        record.info.realtime_constraint = constraint_ticks;
        record.info.realtime_deadline =
            saturating_add(realtime_clock_ticks_, constraint_ticks);
        return true;
    }
    // A queued RT thread can change its deadline without changing priority.
    // Remove its old ordering key before updating either field.
    const auto was_queued = record.queued;
    if (was_queued)
        remove_from_queue(thread, record);
    record.info.timeshare = false;
    record.info.realtime = true;
    record.info.realtime_preemptible = preemptible;
    record.info.realtime_period = period_ticks;
    record.info.realtime_computation = computation_ticks;
    record.info.realtime_constraint = constraint_ticks;
    record.info.realtime_deadline =
        saturating_add(realtime_clock_ticks_, constraint_ticks);
    record.info.remaining_quantum = computation_ticks;
    recompute_priority(thread, record);
    if (was_queued)
        enqueue(record, QueuePosition::Back);
    return true;
}

bool XnuScheduler::set_realtime_policy(XnuThreadId thread,
    XnuRealtimePolicy policy, std::uint64_t absolute_time_frequency)
{
    // XNU validates absolute-time values before execution-clock conversion.
    if (!absolute_time_frequency)
        return false;
    const auto computation_ns = static_cast<std::uint64_t>(policy.computation) *
                                1'000'000'000U / absolute_time_frequency;
    if (policy.constraint < policy.computation ||
        computation_ns < 50'000U || computation_ns > 50'000'000U)
        return false;
    const auto ticks = [&](std::uint32_t value) {
        return static_cast<std::uint64_t>(value) * guest_ticks_per_second_ /
               absolute_time_frequency;
    };
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end() || !apply_realtime(iterator->second,
            ticks(policy.period), ticks(policy.computation), ticks(policy.constraint),
            policy.preemptible != 0))
        return false;
    iterator->second.realtime_policy = policy;
    return true;
}

void XnuScheduler::set_realtime_clock_ticks(std::uint64_t elapsed_ticks)
{
    external_realtime_clock_ = true;
    realtime_clock_ticks_ = std::max(realtime_clock_ticks_, elapsed_ticks);
}

std::optional<XnuScheduledSlice> XnuScheduler::choose_next(
    std::optional<XnuThreadId> preferred)
{
    return choose_next(0, preferred);
}

std::optional<XnuScheduledSlice> XnuScheduler::choose_next(
    std::size_t processor, std::optional<XnuThreadId> preferred)
{
    return choose_next_for_execution(processor, preferred, Selection::Immediate);
}

std::optional<XnuScheduledSlice> XnuScheduler::reserve_slice(
    std::size_t processor, std::optional<XnuThreadId> preferred)
{
    return choose_next_for_execution(processor, preferred, Selection::Reserve);
}

XnuScheduler::ThreadRecord* XnuScheduler::reserved_record(const XnuScheduledSlice& slice)
{
    const auto found = threads_.find(slice.thread);
    if (!slice.reservation_token || found == threads_.end() ||
        found->second.execution_token != slice.reservation_token ||
        (!found->second.execution_pending && found->second.info.state != XnuThreadState::Running))
        return nullptr;
    return &found->second;
}

bool XnuScheduler::publish_reserved_slice(const XnuScheduledSlice& slice)
{
    return publish_reserved_slice_with_qos(slice).has_value();
}

std::optional<XnuThreadQosPolicy> XnuScheduler::publish_reserved_slice_with_qos(
    const XnuScheduledSlice& slice)
{
    auto* record = reserved_record(slice);
    if (!record || record->execution_pending)
        return std::nullopt;
    record->execution_pending = true;
    return record->info.requested_qos;
}

bool XnuScheduler::activate_reserved_slice(const XnuScheduledSlice& slice)
{
    auto* record = reserved_record(slice);
    if (!record)
        return false;
    record->execution_token = 0;
    record->execution_pending = true;
    dispatch_slice(*record, slice.processor, false);
    return true;
}

bool XnuScheduler::cancel_reserved_slice(const XnuScheduledSlice& slice)
{
    auto* record = reserved_record(slice);
    if (!record)
        return false;
    record->execution_token = 0;
    record->execution_pending = false;
    const bool wake = std::exchange(record->wake_pending, false);
    // A peer may have suspended or resumed this reservation. Keep its hold
    // or existing queue position, folding a latched wake into that state.
    if (record->info.state != XnuThreadState::Running) {
        if (wake)
            make_record_runnable(*record);
        if (record->info.state == XnuThreadState::Waiting)
            release_processor_context(*record);
        return true;
    }
    record->front_continuation = slice.front_continuation;
    transition_state(*record, XnuThreadState::Runnable);
    enqueue(*record, QueuePosition::Restore);
    return true;
}

std::optional<XnuScheduledSlice> XnuScheduler::reserve_native_slice(
    std::size_t processor, XnuThreadId thread)
{
    return choose_next_for_execution(processor, thread, Selection::Native);
}

bool XnuScheduler::native_slice_pending(const XnuScheduledSlice& slice) const
{
    const auto found = threads_.find(slice.thread);
    return slice.native_token != 0 && found != threads_.end() &&
           found->second.execution_pending &&
           found->second.execution_token == slice.native_token;
}

bool XnuScheduler::activate_native_slice(const XnuScheduledSlice& slice)
{
    const auto found = threads_.find(slice.thread);
    if (!slice.native_token || found == threads_.end() || !found->second.execution_pending ||
        found->second.execution_token != slice.native_token)
        return false;
    auto& record = found->second;
    record.execution_token = 0;
    if (record.info.state == XnuThreadState::Running)
        install_processor_context(record, slice.processor);
    return true;
}

bool XnuScheduler::cancel_native_slice(const XnuScheduledSlice& slice)
{
    const auto found = threads_.find(slice.thread);
    if (!slice.native_token || found == threads_.end() || !found->second.execution_pending ||
        found->second.execution_token != slice.native_token)
        return false;
    auto& record = found->second;
    record.execution_token = 0;
    record.execution_pending = false;
    const bool wake = std::exchange(record.wake_pending, false);
    if (record.info.state != XnuThreadState::Running) {
        if (wake)
            make_record_runnable(record);
        if (record.info.state == XnuThreadState::Waiting)
            release_processor_context(record);
        return true;
    }
    record.front_continuation = slice.front_continuation;
    transition_state(record, XnuThreadState::Runnable);
    enqueue(record, QueuePosition::Restore);
    return true;
}

std::optional<XnuScheduledSlice> XnuScheduler::choose_next_for_execution(
    std::size_t processor, std::optional<XnuThreadId> preferred, Selection selection)
{
    std::optional<PerformanceLatencyScope> latency;
    if (performance_counters().cpu_source_diagnostics_enabled())
        latency.emplace(PerfLatencyKind::SchedulerSelection);
    if (processor >= processor_run_queues_.size())
        return std::nullopt;
    ThreadRecord* selected_record;
    if (preferred) {
        const auto iterator = threads_.find(*preferred);
        if (iterator == threads_.end() || !iterator->second.queued ||
            (selection != Selection::Immediate && iterator->second.execution_pending) ||
            (iterator->second.info.bound_processor &&
                *iterator->second.info.bound_processor != processor)) {
            return std::nullopt;
        }
        selected_record = &iterator->second;
    } else {
        auto* selected_queue = selected_run_queue(processor);
        if (selected_queue == nullptr)
            return std::nullopt;
        selected_record = &peek_highest(*selected_queue);
    }
    auto& record = *selected_record;
    const auto thread = record.id;
    XnuScheduledSlice slice { thread, processor, record.info.remaining_quantum,
        record.enqueued_at, record.runnable_generation, record.front_continuation };
    remove_from_queue(thread, record);
    transition_state(record, XnuThreadState::Running);
    if (selection != Selection::Immediate) {
        if (++next_execution_token_ == 0)
            ++next_execution_token_;
        record.execution_token = next_execution_token_;
        if (selection == Selection::Reserve) {
            slice.reservation_token = record.execution_token;
            return slice;
        }
        slice.native_token = record.execution_token;
    }
    record.execution_pending = true;
    dispatch_slice(record, processor, selection == Selection::Native);
    return slice;
}

void XnuScheduler::dispatch_slice(ThreadRecord& record, std::size_t processor, bool native)
{
    if (record.info.depressed)
        restore_depression(record.id, record);
    track_usage(record);
    if (native) {
        if (record.info.last_processor != processor)
            release_processor_context(record);
    } else {
        install_processor_context(record, processor);
    }
    record.info.last_processor = processor;
    if (record.info.timeshare &&
        (record.info.remaining_timeslices == 0 ||
            record.info.timeslice_processor != processor)) {
        record.info.remaining_timeslices = timeshare_quanta();
        record.info.timeslice_processor = processor;
    }
    record.priority_usage_shift = processor_set_priority_shift(record);
    record.enqueued_at = { };
    performance_counters().record_scheduler_dispatch();
}

XnuPreemption XnuScheduler::preemption_for(
    XnuThreadId running_thread, std::size_t processor,
    std::span<const XnuScheduledSlice> completed_lanes, bool* equal_peer) const
{
    const auto current = threads_.find(running_thread);
    return evaluate_preemption(current == threads_.end() ? nullptr : &current->second.info,
        processor, completed_lanes, equal_peer);
}

std::optional<XnuPreemption> XnuScheduler::running_preemption(XnuThreadId thread) const
{
    const auto current = threads_.find(thread);
    if (current == threads_.end())
        return std::nullopt;
    const auto& info = current->second.info;
    if (info.state != XnuThreadState::Running || !info.last_processor)
        return std::nullopt;
    return evaluate_preemption(&info, *info.last_processor, {}, nullptr);
}

XnuPreemption XnuScheduler::evaluate_preemption(const XnuThreadSchedulingInfo* current,
    std::size_t processor, std::span<const XnuScheduledSlice> completed_lanes, bool* equal_peer) const
{
    if (equal_peer)
        *equal_peer = false;
    std::optional<PerformanceLatencyScope> latency;
    if (performance_counters().cpu_source_diagnostics_enabled())
        latency.emplace(PerfLatencyKind::SchedulerPreemptionCheck);
    const auto observe = [](XnuPreemption result) {
        const auto perf_result = [&] {
            switch (result) {
            case XnuPreemption::None:
                return PerfSchedulerPreemptionKind::None;
            case XnuPreemption::Preempt:
                return PerfSchedulerPreemptionKind::Preempt;
            case XnuPreemption::Urgent:
                return PerfSchedulerPreemptionKind::Urgent;
            }
            return PerfSchedulerPreemptionKind::None;
        }();
        performance_counters().record_scheduler_preemption_check(perf_result);
        return result;
    };
    if (processor >= processor_run_queues_.size() || !current ||
        current->state != XnuThreadState::Running) {
        return observe(XnuPreemption::None);
    }

    const auto* queue = selected_run_queue(processor);
    if (!queue)
        return observe(XnuPreemption::None);

    // Serialized lanes share a round origin. A front continuation just
    // returned by another CPU is still occupying that CPU for this round.
    // Never mask a fresh wake, a rebound thread or a different queued peer.
    const auto* head = &peek_highest(*queue);
    const auto occupied = [&](const ThreadRecord& record) {
        return !record.info.realtime && record.front_continuation && !record.info.bound_processor &&
            std::ranges::any_of(completed_lanes, [&](const auto& lane) {
                return lane.processor != processor && lane.thread == record.id &&
                    lane.runnable_generation + 1 == record.runnable_generation;
            });
    };
    if (!completed_lanes.empty() && occupied(*head)) {
        head = matching_record(processor, SIZE_MAX,
            [&](const ThreadRecord& record) { return !occupied(record); });
        if (!head)
            return observe(XnuPreemption::None);
    }
    const auto& candidate = head->info;
    const auto candidate_priority = candidate.scheduled_priority;
    const auto current_priority = current->scheduled_priority;
    if (equal_peer)
        *equal_peer = candidate_priority == current_priority;
    const auto first_timeslice = current->remaining_quantum != 0;
    bool preempt = first_timeslice ? candidate_priority > current_priority
                                   : candidate_priority >= current_priority;
    if (!preempt &&
        candidate_priority >= xnu::scheduler::realtime_queue_priority &&
        current->realtime && candidate.realtime &&
        candidate.realtime_deadline <
            current->realtime_deadline) {
        preempt = true;
    }
    if (!preempt)
        return observe(XnuPreemption::None);
    return observe(
        !candidate.timeshare &&
                candidate_priority >= xnu::scheduler::preempt_priority
            ? XnuPreemption::Urgent
            : XnuPreemption::Preempt);
}

bool XnuScheduler::should_yield(XnuThreadId running_thread) const
{
    const auto current = threads_.find(running_thread);
    if (current == threads_.end() ||
        current->second.info.state != XnuThreadState::Running ||
        !current->second.info.last_processor) {
        return false;
    }
    const auto processor = *current->second.info.last_processor;
    if (processor >= processor_run_queues_.size())
        return false;
    return processor_run_queues_[processor].count != 0 ||
           processor_set_run_queue_.count != 0;
}

bool XnuScheduler::complete_slice(XnuThreadId thread,
    std::uint64_t consumed_ticks, XnuSliceCompletion completion,
    XnuTimeAccounting time_accounting)
{
    return complete_slice(thread, XnuSliceCharge { consumed_ticks, consumed_ticks },
        completion, time_accounting);
}

bool XnuScheduler::complete_slice(XnuThreadId thread,
    XnuSliceCharge charge, XnuSliceCompletion completion,
    XnuTimeAccounting time_accounting)
{
    std::optional<PerformanceLatencyScope> latency;
    if (performance_counters().cpu_source_diagnostics_enabled())
        latency.emplace(PerfLatencyKind::SchedulerSliceCompletion);
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end() || !iterator->second.execution_pending) {
        return false;
    }

    auto& record = iterator->second;
    const auto consumed_ticks = charge.usage_ticks;
    record.execution_pending = false;
    record.execution_token = 0;
    // XNU's thread_timer_delta includes running user and kernel CPU time.
    // Interactive execution measures that same CPU duration for the quantum;
    // use it for scheduling pressure too, including translation and HLE work.
    // Architectural usage/statistics below retain instruction ticks. In
    // deterministic execution both charges already use instruction ticks.
    if (record.priority_usage_shift && record.info.timeshare) {
        record.info.scheduling_usage =
            saturating_add(record.info.scheduling_usage, charge.quantum_ticks);
    }
    record.info.cpu_usage =
        saturating_add(record.info.cpu_usage, consumed_ticks);
    record.user_ticks = saturating_add(record.user_ticks, consumed_ticks);
    record.info.remaining_quantum -=
        std::min(record.info.remaining_quantum, charge.quantum_ticks);
    if (!record.info.timeshare) {
        record.info.computation_metered =
            saturating_add(record.info.computation_metered, charge.quantum_ticks);
    }
    // Yield discards the remaining quantum but does not end a runnable
    // computation. Check the accumulated cost even for repeated short yields.
    if ((record.info.remaining_quantum == 0 || completion == XnuSliceCompletion::Yield) &&
        !record.info.timeshare &&
        record.info.computation_metered >
            xnu::scheduler::maximum_unsafe_quanta * quantum_ticks_) {
        apply_failsafe(thread, record);
    }
    if (time_accounting == XnuTimeAccounting::Advance) {
        advance_scheduler_time(consumed_ticks);
    }

    if (completion == XnuSliceCompletion::Terminate) {
        retire_thread(iterator, 0);
        return true;
    }

    if (completion == XnuSliceCompletion::HostAwait) {
        record.host_resume_allowed = record.info.remaining_quantum != 0 &&
                                     record.suspend_count == 0 &&
                                     record.info.state == XnuThreadState::Running;
        if (!record.host_await) {
            record.host_await = true;
            ++host_await_count_;
        }
        record.wake_pending = false;
        record.resume_runnable = false;
        remove_from_queue(thread, record);
        // Host work changes execution availability, not Guest wait accounting.
        // A concurrent task/thread hold continues to own the Waiting state.
        if (record.suspend_count == 0) {
            if (record.info.state == XnuThreadState::Waiting) {
                --waiting_count_;
            }
            transition_state(record, XnuThreadState::HostAwait);
        }
        if (record.info.remaining_quantum == 0) {
            performance_counters().record_scheduler_quantum_expiry();
            record.info.remaining_quantum = quantum_for(record);
            record.info.remaining_timeslices = 0;
            record.info.timeslice_processor.reset();
            recompute_priority(thread, record);
        }
        return true;
    }

    if (completion != XnuSliceCompletion::Continue ||
        record.info.remaining_quantum == 0)
        record.host_resume_allowed = false;

    if (record.info.state != XnuThreadState::Running) {
        // A suspension (possibly already resumed) changed state while this
        // slice was in flight. Preserve the hold or existing queue entry;
        // only a completed guest wait may remove its runnable continuation.
        if (completion == XnuSliceCompletion::Block && !record.wake_pending) {
            block_record(record);
            record.info.remaining_timeslices = 0;
            record.info.timeslice_processor.reset();
        } else if (record.wake_pending) {
            make_record_runnable(record);
        }
        if (record.info.state == XnuThreadState::Waiting)
            release_processor_context(record);
        record.wake_pending = false;
        return true;
    }
    if (completion == XnuSliceCompletion::Block) {
        if (record.wake_pending) {
            record.wake_pending = false;
            transition_state(record, XnuThreadState::Runnable);
            performance_counters().record_scheduler_runnable_transition();
            begin_runnable_generation(record);
            record.info.remaining_quantum = quantum_for(record);
            record.info.remaining_timeslices = 0;
            record.info.timeslice_processor.reset();
            enqueue(record, QueuePosition::Back);
            return true;
        }
        transition_state(record, XnuThreadState::Waiting);
        release_processor_context(record);
        ++waiting_count_;
        performance_counters().record_scheduler_block();
        record.info.remaining_quantum = quantum_for(record);
        record.info.remaining_timeslices = 0;
        record.info.timeslice_processor.reset();
        return true;
    }

    record.wake_pending = false;

    const auto quantum_expired = record.info.remaining_quantum == 0;
    if (quantum_expired) {
        performance_counters().record_scheduler_quantum_expiry();
    }
    if (completion == XnuSliceCompletion::HostCooperate && !quantum_expired) {
        // A host wall-time boundary is not an XNU thread_switch/yield and
        // must not reset the Guest quantum, metered computation, or dynamic
        // priority.  It does need to release the emulator's queue-head
        // continuation contract: otherwise an equal-priority peer can remain
        // runnable for hundreds of host milliseconds while an expensive HLE
        // syscall consumes almost no Guest instruction ticks.
        transition_state(record, XnuThreadState::Runnable);
        performance_counters().record_scheduler_runnable_transition();
        begin_runnable_generation(record);
        enqueue(record, QueuePosition::Back);
    } else if (completion == XnuSliceCompletion::Yield || quantum_expired) {
        record.info.remaining_quantum = quantum_for(record);
        recompute_priority(thread, record);
        transition_state(record, XnuThreadState::Runnable);
        performance_counters().record_scheduler_runnable_transition();
        begin_runnable_generation(record);
        if (completion != XnuSliceCompletion::Yield && record.info.timeshare &&
            record.info.remaining_timeslices > 1) {
            --record.info.remaining_timeslices;
            enqueue(record, QueuePosition::Front);
        } else {
            record.info.remaining_timeslices = 0;
            record.info.timeslice_processor.reset();
            enqueue(record, QueuePosition::Back);
        }
    } else {
        transition_state(record, XnuThreadState::Runnable);
        performance_counters().record_scheduler_runnable_transition();
        begin_runnable_generation(record);
        enqueue(record, QueuePosition::Front);
    }
    return true;
}

void XnuScheduler::advance_time(std::uint64_t elapsed_ticks)
{
    advance_scheduler_time(elapsed_ticks);
}

void XnuScheduler::release_processor_context(const ThreadRecord& record)
{
    if (const auto processor = record.info.last_processor;
        processor && processor_contexts_[*processor] == record.id)
        processor_contexts_[*processor].reset();
}

void XnuScheduler::install_processor_context(
    const ThreadRecord& record, std::size_t processor)
{
    if (processor_contexts_[processor] == record.id)
        return;
    // XNU thread_invoke charges the incoming thread, including returns
    // from idle. Aggregate at task lifetime; avoid scanning retired threads.
    ++record.task->context_switches;
    release_processor_context(record);
    processor_contexts_[processor] = record.id;
}

void XnuScheduler::finish_host_await(ThreadRecord& record)
{
    if (record.host_await) {
        record.host_await = false;
        --host_await_count_;
    }
}

bool XnuScheduler::host_continuation_allowed(XnuThreadId thread) const
{
    const auto record = threads_.find(thread);
    return record != threads_.end() && record->second.host_resume_allowed;
}

void XnuScheduler::synchronize_time(std::uint64_t elapsed_ticks)
{
    if (elapsed_ticks <= elapsed_ticks_)
        return;
    advance_scheduler_time(elapsed_ticks - elapsed_ticks_);
}

bool XnuScheduler::contains(XnuThreadId thread) const
{
    return threads_.contains(thread);
}

std::optional<XnuThreadSchedulingInfo> XnuScheduler::info(
    XnuThreadId thread) const
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return std::nullopt;
    auto result = iterator->second.info;
    result.scheduler_stamp = scheduler_tick_;
    result.suspend_count = iterator->second.suspend_count;
    result.execution_pending = iterator->second.execution_pending;
    return result;
}

std::optional<XnuThreadStatistics> XnuScheduler::statistics(
    XnuThreadId thread, std::uint64_t pending_ticks) const
{
    const auto iterator = threads_.find(thread);
    if (iterator == threads_.end())
        return std::nullopt;
    const auto& record = iterator->second;
    XnuThreadStatistics result { record.info,
        saturating_add(record.user_ticks, pending_ticks),
        scheduler_tick_ticks_, quantum_ticks_, guest_ticks_per_second_,
        record.suspend_count -
            record.suspension_counts[static_cast<std::size_t>(XnuThreadSuspension::CpuLimit)],
        record.suspension_counts[static_cast<std::size_t>(XnuThreadSuspension::User)] };
    result.scheduling.scheduler_stamp = scheduler_tick_;
    result.scheduling.suspend_count = record.suspend_count;
    result.scheduling.execution_pending = record.execution_pending;
    result.policy = { record.importance, record.realtime_policy,
        record.info.failsafe ? record.failsafe_saved_timeshare : record.info.timeshare,
        record.info.failsafe ? record.failsafe_saved_realtime : record.info.realtime };
    result.scheduling.cpu_usage =
        saturating_add(result.scheduling.cpu_usage, pending_ticks);
    return result;
}

std::optional<XnuTaskStatistics> XnuScheduler::task_statistics(
    std::uint32_t process, bool include_live,
    const PendingThreadTicksQuery& pending_ticks) const
{
    const auto* task = find_task_history(process);
    if (!task)
        return std::nullopt;
    XnuTaskStatistics result { task->terminated_user_ticks, 0, 0,
        guest_ticks_per_second_, task->context_switches };
    if (!include_live)
        return result;
    const auto owned = process_threads_.find(process);
    if (owned != process_threads_.end()) {
        for (const auto thread : owned->second) {
            const auto ticks = saturating_add(threads_.at(thread).user_ticks,
                pending_ticks ? pending_ticks(thread) : 0);
            result.live_user_ticks = saturating_add(result.live_user_ticks, ticks);
            // XNU THREAD_TIMES adds each thread's truncated microtime.
            const auto microseconds = static_cast<std::uint64_t>(
                std::min<__uint128_t>(
                    static_cast<__uint128_t>(ticks / guest_ticks_per_second_) * 1'000'000 +
                        (ticks % guest_ticks_per_second_) * 1'000'000 / guest_ticks_per_second_,
                    std::numeric_limits<std::uint64_t>::max()));
            result.live_user_microseconds =
                saturating_add(result.live_user_microseconds, microseconds);
        }
    }
    return result;
}

std::size_t XnuScheduler::waiting_count() const { return waiting_count_; }

std::int32_t XnuScheduler::highest_runnable_priority() const
{
    auto priority = processor_set_run_queue_.high_queue;
    if (processor_set_run_queue_.count == runnable_count_)
        return priority;
    for (const auto& run_queue : processor_run_queues_) {
        priority = std::max(priority, run_queue.high_queue);
    }
    return priority;
}

std::int32_t XnuScheduler::clamp_priority(std::int32_t priority)
{
    return std::clamp(priority, xnu::scheduler::minimum_priority,
        xnu::scheduler::maximum_priority);
}

std::uint32_t XnuScheduler::priority_usage_shift(
    std::uint64_t scheduler_tick_ticks)
{
    // sched_timebase_init() scales the 8 Hz interval by 5/3, then finds the
    // first right shift that brings it down to BASEPRI_DEFAULT.
    auto scaled_interval = (scheduler_tick_ticks / 3U) * 5U +
                           ((scheduler_tick_ticks % 3U) * 5U) / 3U;
    std::uint32_t shift = 0;
    while (scaled_interval > static_cast<std::uint64_t>(
                                 xnu::scheduler::default_base_priority)) {
        scaled_interval >>= 1U;
        ++shift;
    }
    return shift;
}

void XnuScheduler::begin_runnable_generation(ThreadRecord& record)
{
    if (++record.runnable_generation == 0)
        ++record.runnable_generation;
    // A requeue caused by a genuine runnable transition must not reuse the
    // queue age from a prior wake or prior slice. Priority-only reordering
    // does not call this helper and therefore retains the current generation.
    record.enqueued_at = { };
    record.runnable_enqueue_sequence = 0U;
}

bool XnuScheduler::is_runnable_state(XnuThreadState state)
{
    return state == XnuThreadState::Runnable ||
           state == XnuThreadState::Running;
}

void XnuScheduler::transition_state(ThreadRecord& record, XnuThreadState state)
{
    const auto was_active = record.info.state != XnuThreadState::Waiting;
    const auto active = state != XnuThreadState::Waiting;
    if (was_active != active) {
        if (active)
            scheduler_load_.enter(record.load_bucket);
        else
            scheduler_load_.leave(record.load_bucket);
    }
    const auto was_runnable = is_runnable_state(record.info.state);
    const auto is_runnable = is_runnable_state(state);
    if (was_runnable != is_runnable) {
        auto& count = record.task->runnable_count;
        if (is_runnable)
            ++count;
        else if (count)
            --count;
        else
            throw std::logic_error { "XNU process runnable count is inconsistent" };
    }
    record.info.state = state;
}

void XnuScheduler::index_depression(
    XnuThreadId thread, const ThreadRecord& record)
{
    if (record.depression_deadline) {
        depression_order_.emplace(*record.depression_deadline, thread);
    }
}

void XnuScheduler::unindex_depression(
    XnuThreadId thread, const ThreadRecord& record)
{
    if (record.depression_deadline) {
        depression_order_.erase({ *record.depression_deadline, thread });
    }
}

void XnuScheduler::index_failsafe(
    XnuThreadId thread, const ThreadRecord& record)
{
    if (record.info.failsafe) {
        failsafe_order_.emplace(record.info.failsafe_release_tick, thread);
    }
}

void XnuScheduler::unindex_failsafe(
    XnuThreadId thread, const ThreadRecord& record)
{
    if (record.info.failsafe) {
        failsafe_order_.erase({ record.info.failsafe_release_tick, thread });
    }
}

void XnuScheduler::unindex_thread(const ThreadRecord& record)
{
    const auto thread = record.id;
    unindex_depression(thread, record);
    unindex_failsafe(thread, record);
    const auto process_iterator = process_threads_.find(thread.process);
    if (process_iterator == process_threads_.end())
        return;
    process_iterator->second.erase(thread);
    if (process_iterator->second.empty())
        process_threads_.erase(process_iterator);
}

void XnuScheduler::advance_scheduler_time(std::uint64_t consumed_ticks)
{
    elapsed_ticks_ = saturating_add(elapsed_ticks_, consumed_ticks);
    if (!external_realtime_clock_)
        realtime_clock_ticks_ = elapsed_ticks_;
    expire_depressions();
    elapsed_since_scheduler_tick_ =
        saturating_add(elapsed_since_scheduler_tick_, consumed_ticks);
    if (elapsed_since_scheduler_tick_ < scheduler_tick_ticks_)
        return;
    const auto elapsed_ticks =
        elapsed_since_scheduler_tick_ / scheduler_tick_ticks_;
    elapsed_since_scheduler_tick_ %= scheduler_tick_ticks_;
    // XNU samples the runnable thread count every five seconds using
    // fixed-point exponential averages with 1, 5, and 15 minute constants.
    const auto sample_interval = 5ULL * guest_ticks_per_second_;
    auto samples = (elapsed_ticks_ - load_average_sample_tick_) / sample_interval;
    load_average_sample_tick_ += samples * sample_interval;
    const auto runnable = std::min<std::uint64_t>(scheduler_load_.runnable_threads(),
        std::numeric_limits<std::uint32_t>::max() / load_average_scale);
    const std::array<std::uint32_t, 3> decay { 1884, 2014, 2036 };
    while (samples != 0) {
        --samples;
        const auto previous = load_average_;
        for (std::size_t index = 0; index < decay.size(); ++index) {
            load_average_[index] = static_cast<std::uint32_t>(
                (decay[index] * static_cast<std::uint64_t>(previous[index]) +
                    runnable * load_average_scale * (load_average_scale - decay[index])) /
                load_average_scale);
        }
        if (previous == load_average_)
            break;
    }
    scheduler_tick_ = saturating_add(scheduler_tick_, elapsed_ticks);
    age_priorities(elapsed_ticks);
}

void XnuScheduler::expire_depressions()
{
    while (!depression_order_.empty() &&
           depression_order_.begin()->first <= elapsed_ticks_) {
        const auto [deadline, thread] = *depression_order_.begin();
        const auto iterator = threads_.find(thread);
        if (iterator == threads_.end() || !iterator->second.info.depressed ||
            !iterator->second.depression_deadline ||
            *iterator->second.depression_deadline != deadline) {
            depression_order_.erase(depression_order_.begin());
            continue;
        }
        restore_depression(thread, iterator->second);
    }
}

void XnuScheduler::restore_depression(XnuThreadId thread, ThreadRecord& record)
{
    if (!record.info.depressed)
        return;
    unindex_depression(thread, record);
    record.info.depressed = false;
    record.depression_deadline.reset();
    recompute_priority(thread, record);
}

void XnuScheduler::age_priorities(std::uint64_t elapsed_ticks)
{
    while (!failsafe_order_.empty() &&
           failsafe_order_.begin()->first <= scheduler_tick_) {
        const auto [release_tick, thread] = *failsafe_order_.begin();
        const auto iterator = threads_.find(thread);
        if (iterator == threads_.end() || !iterator->second.info.failsafe ||
            iterator->second.info.failsafe_release_tick != release_tick) {
            failsafe_order_.erase(failsafe_order_.begin());
            continue;
        }
        release_failsafe(thread, iterator->second);
    }
    // XNU scans queued/executing threads and ages dormant usage on demand.
    // Keep sleeping THREAD_BASIC_INFO usage current without repeatedly visiting
    // every registered thread: retire records from this index at zero usage.
    // Both this index and the deadline indexes are independent of run queues.
    for (std::size_t index = 0; index < usage_records_.size();) {
        auto& record = *usage_records_[index];
        record.priority_usage_shift = processor_set_priority_shift(record);
        record.info.scheduling_usage =
            decay_usage(record.info.scheduling_usage, elapsed_ticks);
        record.info.cpu_usage = decay_usage(record.info.cpu_usage, elapsed_ticks);
        record.info.scheduler_stamp = scheduler_tick_;
        recompute_priority(record.id, record);
        if (!record.execution_pending && record.info.cpu_usage == 0 &&
            record.info.scheduling_usage == 0)
            untrack_usage(record);
        else
            ++index;
    }
}

void XnuScheduler::track_usage(ThreadRecord& record)
{
    if (record.usage_index != no_usage_index)
        return;
    record.usage_index = usage_records_.size();
    usage_records_.push_back(&record);
}

void XnuScheduler::untrack_usage(ThreadRecord& record)
{
    if (record.usage_index == no_usage_index)
        return;
    auto* last = usage_records_.back();
    usage_records_[record.usage_index] = last;
    last->usage_index = record.usage_index;
    usage_records_.pop_back();
    record.usage_index = no_usage_index;
}

void XnuScheduler::recompute_priority(XnuThreadId thread, ThreadRecord& record)
{
    // Keep depression, realtime and failsafe policy authoritative. Normal
    // timeshare accounting applies to the effective base, including donations.
    auto effective_base = record.info.failsafe
        ? record.info.base_priority
        : record.task_qos.effective_priority(record.info.requested_qos,
              record.info.base_priority, record.info.qos_override_priority
                  ? &*record.info.qos_override_priority : nullptr,
              record.info.user_promotion.qos);
    if (!record.info.failsafe && record.info.user_promotions != 0) {
        effective_base = std::max(effective_base,
            record.info.user_promotion.base_priority);
        const auto maximum = record.task_qos.background ? 4
            : record.task_qos.clamp != XnuQosTier::Unspecified
                ? XnuThreadQosPolicy { record.task_qos.clamp }.priority()
                : xnu::scheduler::maximum_user_priority;
        effective_base = std::min(effective_base, maximum);
    }
    record.info.effective_base_priority = record.info.realtime
        ? xnu::scheduler::realtime_queue_priority : effective_base;
    const auto bucket = XnuSchedulerLoad::bucket(
        record.info.timeshare && !record.info.realtime, effective_base);
    if (record.load_bucket != bucket) {
        if (record.info.state != XnuThreadState::Waiting) {
            scheduler_load_.leave(record.load_bucket);
            scheduler_load_.enter(bucket);
        }
        record.load_bucket = bucket;
        record.priority_usage_shift = processor_set_priority_shift(record);
    }
    if (record.info.depressed)
        return;
    const auto penalty = static_cast<std::int32_t>(std::min<std::uint64_t>(
        record.priority_usage_shift
            ? record.info.scheduling_usage >> *record.priority_usage_shift
            : 0,
        static_cast<std::uint64_t>(xnu::scheduler::maximum_priority)));
    const auto priority = record.info.realtime
                              ? xnu::scheduler::realtime_queue_priority
                          : record.info.timeshare
                              ? std::clamp(effective_base - penalty,
                                    xnu::scheduler::minimum_priority,
                                    xnu::scheduler::maximum_kernel_priority)
                              : effective_base;
    if (priority == record.info.scheduled_priority)
        return;
    const auto was_queued = record.queued;
    if (was_queued)
        remove_from_queue(thread, record);
    record.info.scheduled_priority = priority;
    if (was_queued)
        enqueue(record, QueuePosition::Back);
}

std::uint64_t XnuScheduler::quantum_for(const ThreadRecord& record) const
{
    return record.info.realtime ? record.info.realtime_computation
                                : quantum_ticks_;
}

std::optional<std::uint32_t> XnuScheduler::processor_set_priority_shift(
    const ThreadRecord& record) const
{
    return scheduler_load_.priority_shift(record.load_bucket,
        processor_run_queues_.size(), priority_usage_shift_);
}

void XnuScheduler::apply_failsafe(XnuThreadId thread, ThreadRecord& record)
{
    if (record.info.failsafe)
        return;
    record.failsafe_saved_base_priority = record.info.base_priority;
    record.failsafe_saved_timeshare = record.info.timeshare;
    record.failsafe_saved_realtime = record.info.realtime;
    if (record.info.realtime) {
        record.info.realtime = false;
        record.info.base_priority = xnu::scheduler::minimum_priority;
    }
    record.info.timeshare = true;
    record.info.failsafe = true;
    record.info.failsafe_release_tick = saturating_add(
        scheduler_tick_, xnu::scheduler::failsafe_release_scheduler_ticks);
    index_failsafe(thread, record);
    recompute_priority(thread, record);
}

void XnuScheduler::release_failsafe(XnuThreadId thread, ThreadRecord& record)
{
    if (!record.info.failsafe)
        return;
    unindex_failsafe(thread, record);
    record.info.base_priority = record.failsafe_saved_base_priority;
    record.info.timeshare = record.failsafe_saved_timeshare;
    record.info.realtime = record.failsafe_saved_realtime;
    record.refresh_rank();
    record.info.failsafe = false;
    record.info.failsafe_release_tick = 0;
    record.info.computation_metered = 0;
    record.info.remaining_quantum = quantum_for(record);
    recompute_priority(thread, record);
}

std::uint32_t XnuScheduler::timeshare_quanta() const
{
    const auto processor_count = processor_run_queues_.size();
    auto run_queue_count = processor_set_run_queue_.count;
    if (run_queue_count >= processor_count)
        return 1;
    if (run_queue_count <= 1) {
        return static_cast<std::uint32_t>(processor_count);
    }
    return static_cast<std::uint32_t>(
        (processor_count + run_queue_count / 2U) / run_queue_count);
}

} // namespace ilemu
