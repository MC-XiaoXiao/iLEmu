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

bool XnuScheduler::RealtimeQueueKey::operator<(const RealtimeQueueKey& other) const
{
    if (deadline != other.deadline)
        return deadline < other.deadline;
    if (enqueue_sequence != other.enqueue_sequence)
        return enqueue_sequence < other.enqueue_sequence;
    return record->id < other.record->id;
}

template<XnuScheduler::Links XnuScheduler::ThreadRecord::*links, class Before>
void XnuScheduler::RunnableOrder::insert(ThreadRecord& record, Before before)
{
    auto* prev = last;
    while (prev && before(record, *prev))
        prev = (prev->*links).prev;
    auto*& position = prev ? (prev->*links).next : first;
    record.*links = { prev, position };
    (position ? (position->*links).prev : last) = &record;
    position = &record;
}

template<XnuScheduler::Links XnuScheduler::ThreadRecord::*links>
void XnuScheduler::RunnableOrder::erase(ThreadRecord& record)
{
    auto& [prev, next] = record.*links;
    (prev ? (prev->*links).next : first) = next;
    (next ? (next->*links).prev : last) = prev;
    record.*links = {};
}

std::optional<XnuThreadId> XnuScheduler::RunnableOrder::head(
    Links ThreadRecord::*links, std::optional<XnuThreadId> excluded) const
{
    const auto* item = first && excluded == first->id ? (first->*links).next : first;
    return item ? std::optional { item->id } : std::nullopt;
}

void XnuScheduler::ThreadRecord::refresh_rank()
{
    if (queued) {
        task->rank.erase<&ThreadRecord::rank>(*this);
        index_rank();
    }
}

void XnuScheduler::ThreadRecord::index_rank()
{
    task->rank.insert<&ThreadRecord::rank>(*this, [](const auto& a, const auto& b) {
        if (a.queued_priority != b.queued_priority)
            return a.queued_priority > b.queued_priority;
        if (a.info.realtime != b.info.realtime)
            return a.info.realtime;
        if (a.info.realtime && a.info.realtime_deadline != b.info.realtime_deadline)
            return a.info.realtime_deadline < b.info.realtime_deadline;
        return a.enqueue_sequence < b.enqueue_sequence;
    });
}

void XnuScheduler::enqueue(ThreadRecord& record, QueuePosition position)
{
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
                record.enqueue_sequence, &record };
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
    record.queued_priority = priority;
    if (position != QueuePosition::Restore)
        record.front_continuation = position == QueuePosition::Front;
    record.queued_processor = record.info.bound_processor;
    if (position != QueuePosition::Restore && dispatch_diagnostics_enabled_ &&
        record.enqueued_at == std::chrono::steady_clock::time_point { }) {
        record.enqueued_at = std::chrono::steady_clock::now();
    }
    age_order_.insert<&ThreadRecord::age>(record, [](const auto& a, const auto& b) {
        return a.runnable_enqueue_sequence < b.runnable_enqueue_sequence;
    });
    record.index_rank();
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
    if (!record.queued || record.queued_priority != run_queue.high_queue ||
        record.queued_processor.has_value() != local) {
        throw std::logic_error { "XNU run queue candidate is inconsistent" };
    }
    return queue_candidate(record);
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
    if (!local_run_queue.count)
        return processor_set_run_queue_.count ? &processor_set_run_queue_ : nullptr;
    if (local_run_queue.high_queue != processor_set_run_queue_.high_queue)
        return local_run_queue.high_queue > processor_set_run_queue_.high_queue
            ? &local_run_queue : &processor_set_run_queue_;
    if (candidate_is_better(*candidate_for_queue(local_run_queue, true),
            *candidate_for_queue(processor_set_run_queue_, false)))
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
        const auto& record = *run_queue.realtime_order.begin()->record;
        if (!record.queued || record.queued_priority != priority) {
            throw std::logic_error {
                "XNU realtime queue index is inconsistent"
            };
        }
        return record;
    }
    const auto& queue = run_queue.queues[static_cast<std::size_t>(priority)];
    if (queue.empty()) {
        throw std::logic_error { "XNU run queue bitmap is inconsistent" };
    }
    return queue.front();
}

std::optional<XnuScheduler::QueueCandidate> XnuScheduler::peek_candidate_for_processor(
    std::size_t processor) const
{
    const auto* queue = selected_run_queue(processor);
    return queue ? std::optional { queue_candidate(peek_highest(*queue)) } : std::nullopt;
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
    // With one queued record, priority, affinity and FIFO all agree.
    if (runnable_count_ <= 1)
        return age_order_.first ? std::optional { age_order_.first->id } : std::nullopt;
    if (processor_set_run_queue_.count == runnable_count_)
        return peek_highest(processor_set_run_queue_).id;
    auto best = candidate_for_queue(processor_set_run_queue_, false);
    for (const auto& queue : processor_run_queues_) {
        if (!queue.count || (best && queue.high_queue < best->priority))
            continue;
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
    record.queued_processor.reset();
    age_order_.erase<&ThreadRecord::age>(record);
    record.task->rank.erase<&ThreadRecord::rank>(record);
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
