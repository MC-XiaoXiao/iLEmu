// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Priority bitmap/FIFO and deadline run queues. As in XNU run_queue_enqueue
// and run_queue_dequeue, a registered thread owns its queue storage; dispatch
// uses Dynarmic's existing mcl intrusive list without allocating or parking
// nodes in an intermediate list. Policy and CPU accounting live
// in xnu_scheduler.cpp.
// https://github.com/apple-oss-distributions/xnu/blob/xnu-12377.121.6/osfmk/kern/sched_prim.c

#include "mach/xnu_scheduler.hpp"

#include <algorithm>
#include <bit>
#include <stdexcept>
#include <utility>

namespace ilemu {

void XnuScheduler::enqueue(ThreadRecord& record, QueuePosition position)
{
    const auto thread = record.id;
    if (record.queued)
        return;
    const auto priority = record.info.scheduled_priority;
    auto& run_queue =
        record.info.bound_processor
            ? processor_run_queues_.at(*record.info.bound_processor)
            : processor_set_run_queue_;
    auto& queue = run_queue.queues[static_cast<std::size_t>(priority)];
    // Cancellation restores the original FIFO/deadline key and runnable age.
    if (position != QueuePosition::Restore)
        record.enqueue_sequence = next_enqueue_sequence_++;
    // Priority aging can move a queued thread without executing it. Preserve
    // its true runnable age until a new runnable generation begins.
    if (record.runnable_enqueue_sequence == 0U)
        record.runnable_enqueue_sequence = record.enqueue_sequence + 1U;
    if (record.info.realtime &&
        priority >= xnu::scheduler::realtime_queue_priority) {
        const auto realtime_key =
            RealtimeQueueKey { record.info.realtime_deadline,
                record.enqueue_sequence, thread };
        if (record.realtime_node.empty()) {
            run_queue.realtime_order.insert(realtime_key);
        } else {
            record.realtime_node.value() = realtime_key;
            run_queue.realtime_order.insert(std::move(record.realtime_node));
        }
        record.realtime_queue_key = realtime_key;
        queue.push_back(&record);
    } else if (position == QueuePosition::Restore) {
        auto it = queue.begin();
        if (record.front_continuation) {
            while (it != queue.end() && it->front_continuation &&
                it->enqueue_sequence > record.enqueue_sequence) {
                ++it;
            }
        } else {
            while (it != queue.end() &&
                (it->front_continuation ||
                    it->enqueue_sequence < record.enqueue_sequence)) {
                ++it;
            }
        }
        queue.insert(it, &record);
    } else {
        queue.insert(position == QueuePosition::Back ? queue.end() : queue.begin(),
            &record);
    }
    record.queued = true;
    // Maintain global runnable age order (sorted by runnable_enqueue_sequence).
    // Fresh enqueues strictly exceed age_tail_ and append in O(1); priority or
    // reservation restores walk backward from age_tail_.
    if (!age_tail_ ||
        record.runnable_enqueue_sequence >= age_tail_->runnable_enqueue_sequence) {
        record.age_prev = age_tail_;
        record.age_next = nullptr;
        if (age_tail_)
            age_tail_->age_next = &record;
        else
            age_head_ = &record;
        age_tail_ = &record;
    } else {
        auto* after = age_tail_;
        while (after->age_prev &&
               after->age_prev->runnable_enqueue_sequence >
                   record.runnable_enqueue_sequence) {
            after = after->age_prev;
        }
        record.age_prev = after->age_prev;
        record.age_next = after;
        if (after->age_prev)
            after->age_prev->age_next = &record;
        else
            age_head_ = &record;
        after->age_prev = &record;
    }
    auto& process_queued = process_queued_threads_[thread.process];
    record.queued_process_index = process_queued.size();
    process_queued.push_back(&record);
    record.queued_priority = priority;
    if (position != QueuePosition::Restore)
        record.front_continuation = position == QueuePosition::Front;
    record.queued_processor = record.info.bound_processor;
    if (position != QueuePosition::Restore && dispatch_diagnostics_enabled_ &&
        record.enqueued_at == std::chrono::steady_clock::time_point { }) {
        record.enqueued_at = std::chrono::steady_clock::now();
    }
    ++runnable_count_;
    ++run_queue.count;
    ++run_queue.counts[static_cast<std::size_t>(priority)];
    run_queue.bitmap[static_cast<std::size_t>(priority) / 32U] |=
        std::uint32_t { 1 } << (static_cast<std::uint32_t>(priority) % 32U);
    run_queue.high_queue = std::max(run_queue.high_queue, priority);
}

std::optional<XnuScheduler::QueueCandidate> XnuScheduler::candidate_for_queue(
    const RunQueue& run_queue, bool local) const
{
    if (run_queue.count == 0)
        return std::nullopt;
    const auto& record = peek_highest(run_queue);
    const auto thread = record.id;
    if (!record.queued || record.queued_priority != run_queue.high_queue ||
        record.queued_processor.has_value() != local) {
        throw std::logic_error { "XNU run queue candidate is inconsistent" };
    }
    return QueueCandidate { thread, record.info.scheduled_priority,
        record.info.realtime_deadline, record.enqueue_sequence,
        record.info.realtime, record.front_continuation, local };
}

bool XnuScheduler::candidate_is_better(
    const QueueCandidate& left, const QueueCandidate& right)
{
    if (left.priority != right.priority)
        return left.priority > right.priority;
    if (left.realtime != right.realtime)
        return left.realtime;
    if (left.realtime && left.realtime_deadline != right.realtime_deadline) {
        return left.realtime_deadline < right.realtime_deadline;
    }
    // QueuePosition::Front is the scheduler's continuation contract.  The
    // local and processor-set queues are selected as one ordered set, so a
    // plain enqueue age comparison would let an older global thread displace
    // a thread that still owns the remainder of its current quantum.
    if (left.front_continuation != right.front_continuation)
        return left.front_continuation;
    if (left.enqueue_sequence != right.enqueue_sequence)
        return left.enqueue_sequence < right.enqueue_sequence;
    if (left.local != right.local)
        return left.local;
    return left.thread < right.thread;
}

XnuScheduler::RunQueue* XnuScheduler::selected_run_queue(std::size_t processor)
{
    return const_cast<RunQueue*>(
        std::as_const(*this).selected_run_queue(processor));
}

const XnuScheduler::RunQueue* XnuScheduler::selected_run_queue(
    std::size_t processor) const
{
    if (processor >= processor_run_queues_.size())
        return nullptr;
    const auto& local_run_queue = processor_run_queues_[processor];
    const auto local = candidate_for_queue(local_run_queue, true);
    const auto global = candidate_for_queue(processor_set_run_queue_, false);
    if (!local)
        return global ? &processor_set_run_queue_ : nullptr;
    if (!global || candidate_is_better(*local, *global))
        return &local_run_queue;
    return &processor_set_run_queue_;
}

XnuScheduler::ThreadRecord& XnuScheduler::peek_highest(RunQueue& run_queue)
{
    // The shared lookup only observes state; this overload is used by dispatch
    // on the owning mutable scheduler to avoid looking up the selected ID again.
    return const_cast<ThreadRecord&>(std::as_const(*this).peek_highest(run_queue));
}

const XnuScheduler::ThreadRecord& XnuScheduler::peek_highest(
    const RunQueue& run_queue) const
{
    if (run_queue.count == 0 ||
        run_queue.high_queue < xnu::scheduler::minimum_priority) {
        throw std::logic_error { "cannot peek an empty XNU run queue" };
    }
    const auto priority = run_queue.high_queue;
    if (priority >= xnu::scheduler::realtime_queue_priority) {
        if (run_queue.realtime_order.empty()) {
            throw std::logic_error {
                "XNU realtime queue index is inconsistent"
            };
        }
        const auto thread = run_queue.realtime_order.begin()->thread;
        const auto iterator = threads_.find(thread);
        if (iterator == threads_.end() || !iterator->second.queued ||
            iterator->second.queued_priority != priority) {
            throw std::logic_error {
                "XNU realtime queue index is inconsistent"
            };
        }
        return iterator->second;
    }
    const auto& queue = run_queue.queues[static_cast<std::size_t>(priority)];
    if (queue.empty()) {
        throw std::logic_error { "XNU run queue bitmap is inconsistent" };
    }
    return queue.front();
}

std::optional<XnuThreadId> XnuScheduler::peek_next_for_processor(
    std::size_t processor) const
{
    const auto* selected_queue = selected_run_queue(processor);
    if (selected_queue == nullptr)
        return std::nullopt;
    return peek_highest(*selected_queue).id;
}

std::optional<XnuThreadId> XnuScheduler::peek_next_for_any_processor() const
{
    auto best = candidate_for_queue(processor_set_run_queue_, false);
    for (const auto& queue : processor_run_queues_) {
        const auto local = candidate_for_queue(queue, true);
        if (local && (!best || candidate_is_better(*local, *best)))
            best = local;
    }
    return best ? std::optional { best->thread } : std::nullopt;
}

void XnuScheduler::remove_from_queue(XnuThreadId, ThreadRecord& record)
{
    if (!record.queued)
        return;
    const auto priority = record.queued_priority;
    auto& run_queue = record.queued_processor
                          ? processor_run_queues_.at(*record.queued_processor)
                          : processor_set_run_queue_;
    auto& queue = run_queue.queues[static_cast<std::size_t>(priority)];
    queue.erase(record);
    if (record.realtime_queue_key) {
        record.realtime_node =
            run_queue.realtime_order.extract(*record.realtime_queue_key);
        record.realtime_queue_key.reset();
    }
    record.queued = false;
    if (record.age_prev)
        record.age_prev->age_next = record.age_next;
    else
        age_head_ = record.age_next;
    if (record.age_next)
        record.age_next->age_prev = record.age_prev;
    else
        age_tail_ = record.age_prev;
    record.age_prev = nullptr;
    record.age_next = nullptr;
    if (record.queued_process_index != no_usage_index) {
        if (const auto pq = process_queued_threads_.find(record.id.process);
            pq != process_queued_threads_.end()) {
            auto& queued_list = pq->second;
            const auto idx = record.queued_process_index;
            if (idx < queued_list.size()) {
                auto* const back = queued_list.back();
                queued_list[idx] = back;
                back->queued_process_index = idx;
                queued_list.pop_back();
            }
        }
        record.queued_process_index = no_usage_index;
    }
    record.queued_processor.reset();
    --runnable_count_;
    --run_queue.count;
    --run_queue.counts[static_cast<std::size_t>(priority)];
    if (queue.empty()) {
        run_queue.bitmap[static_cast<std::size_t>(priority) / 32U] &=
            ~(std::uint32_t { 1 }
                << (static_cast<std::uint32_t>(priority) % 32U));
        if (priority == run_queue.high_queue)
            refresh_high_queue(run_queue);
    }
}

void XnuScheduler::refresh_high_queue(RunQueue& run_queue)
{
    run_queue.high_queue = -1;
    for (std::size_t word_index = run_queue.bitmap.size(); word_index-- > 0;) {
        const auto word = run_queue.bitmap[word_index];
        if (word != 0) {
            const auto highest_bit = static_cast<std::size_t>(
                31U - static_cast<unsigned>(std::countl_zero(word)));
            run_queue.high_queue =
                static_cast<std::int32_t>(word_index * 32U + highest_bit);
            return;
        }
    }
}

} // namespace ilemu
