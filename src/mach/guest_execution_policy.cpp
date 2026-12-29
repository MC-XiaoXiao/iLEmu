// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Select host cooperation budgets for scheduler-selected guest
// threads.

#include "mach/guest_execution_policy.hpp"
#include "foundation/performance.hpp"

#include <algorithm>
#include <stdexcept>

namespace ilemu {

namespace {

    constexpr auto host_check_resolution =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::microseconds { 250 });
    constexpr auto translation_safety =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::microseconds { 100 });

} // namespace

GuestExecutionPolicy::GuestExecutionPolicy(
    std::chrono::nanoseconds response_period)
    : response_period_ { response_period }
    , minimum_budget_ { std::min(response_period, host_check_resolution) }
    , initial_budget_ { std::max(minimum_budget_, response_period / 4) }
    , latency_budget_ { std::max(initial_budget_, response_period / 2) }
    , throughput_budget_ { std::max(
          latency_budget_, response_period - response_period / 4) }
{
    if (response_period_ <= std::chrono::nanoseconds::zero()) {
        throw std::invalid_argument { "response period must be positive" };
    }
}

GuestExecutionPolicy::Budget GuestExecutionPolicy::plan_budget(
    const XnuScheduler& scheduler,
    const GuestExecutionBudgetRequest& request) const
{
    PerformanceLatencyScope latency { PerfLatencyKind::GuestExecutionBudget,
        performance_counters().cpu_source_diagnostics_enabled() };
    const auto* scheduling_info = scheduler.find_info(request.thread);
    if (!scheduling_info) {
        throw std::invalid_argument {
            "guest execution budget requires a registered XNU thread"
        };
    }
    const auto found = histories_.find(request.thread);
    const auto turn = found == histories_.end() ? ThreadHistory { } : found->second;
    const auto saturation_level = turn.saturation_level;
    const auto translation_active = turn.translation_active;
    auto policy_cap = throughput_budget_;

    // A thread which just translated guest code is still building its cold
    // working set. Do not let the measured translation tail turn its next
    // cooperative slice into a throughput slice before peers can run.
    if (translation_active)
        policy_cap = initial_budget_;

    const auto equal_or_higher_competitors =
        scheduler.runnable_count_at_or_above_priority(
            scheduling_info->scheduled_priority);
    if (equal_or_higher_competitors != 0U) {
        // Complete one round of equal-priority host cooperation inside one
        // response period. The normal initial slice is not a minimum share:
        // multiplying it by a busy run queue would exceed the whole period.
        const auto contender_count = equal_or_higher_competitors + 1U;
        policy_cap = std::min(policy_cap,
            std::max(minimum_budget_,
                response_period_ / static_cast<std::chrono::nanoseconds::rep>(
                                       contender_count)));
    }
    if (equal_or_higher_competitors && scheduler.highest_runnable_priority() >
        scheduling_info->scheduled_priority) {
        // A client preference can temporarily select below the XNU queue head.
        // Return quickly so the higher-priority guest thread can win the next
        // ordinary scheduler selection.
        policy_cap = std::min(policy_cap, initial_budget_);
    }
    if (request.latency_sensitive)
        policy_cap = std::min(policy_cap, latency_budget_);

    if (request.background_throttled)
        policy_cap = std::min(policy_cap, std::chrono::nanoseconds { 350'000 });
    else if (request.interacting)
        policy_cap = std::min(policy_cap, std::chrono::nanoseconds { 1'750'000 });

    const auto adaptive_target = std::min(throughput_budget_,
        initial_budget_ * static_cast<std::int64_t>(saturation_level + 1U));
    const auto translation_floor = translation_active
        ? initial_budget_
        : std::min(policy_cap,
              std::max(initial_budget_,
                  request.jit_block_p99 + translation_safety));
    auto result =
        std::min(policy_cap, std::max(adaptive_target, translation_floor));

    const auto deadline_guard = std::max(
        translation_safety, request.jit_block_p99 + translation_safety);
    const auto limit_for_deadline = [&](const auto& delay) {
        if (!delay)
            return;
        if (*delay <= deadline_guard) {
            result = minimum_budget_;
            return;
        }
        // The cooperative stop is checked at translated-block boundaries. Keep
        // the measured translation overrun as headroom, but spend the rest of
        // the available interval instead of unconditionally discarding half.
        result = std::min(
            result, std::max(minimum_budget_, *delay - deadline_guard));
    };
    limit_for_deadline(request.host_control_delay);
    limit_for_deadline(request.guest_realtime_deadline_delay);
    result = std::clamp(result, minimum_budget_, throughput_budget_);
    if (turn.deadline > request.now) {
        // Host waits and short deferred returns share one fixed response
        // deadline. A different dispatch hint cannot renew this turn.
        result = std::min(result,
            std::max(minimum_budget_, std::chrono::duration_cast<
                std::chrono::nanoseconds>(turn.deadline - request.now)));
        return { result, std::min(turn.deadline, request.now + result), false };
    }
    return { result, request.now + result, true };
}

void GuestExecutionPolicy::commit_budget(XnuThreadId thread, const Budget& budget)
{
    auto& turn = histories_[thread];
    turn.deadline = budget.deadline;
    if (budget.new_turn) {
        turn.continuation_host_ns = 0;
        turn.continuation_budget_ns = static_cast<std::uint64_t>(budget.duration.count());
    }
}

bool GuestExecutionPolicy::needs_progress_step(XnuThreadId thread) const
{
    if (progress_step_threads_ == 0U)
        return false;
    const auto history = histories_.find(thread);
    return history != histories_.end() &&
        history->second.empty_cooperations >= maximum_empty_cooperations;
}

void GuestExecutionPolicy::host_completed(XnuThreadId thread)
{
    const auto found = histories_.find(thread);
    if (found != histories_.end() &&
        found->second.deadline != std::chrono::steady_clock::time_point {})
        host_continuation_ = thread;
}

std::optional<XnuThreadId> GuestExecutionPolicy::host_continuation(
    const XnuScheduler& scheduler, std::chrono::steady_clock::time_point now,
    bool interrupted)
{
    if (!host_continuation_)
        return std::nullopt;
    const auto thread = *host_continuation_;
    const auto history = histories_.find(thread);
    const auto* info = scheduler.find_info(thread);
    if (interrupted || history == histories_.end() ||
        history->second.deadline <= now || !info ||
        info->state != XnuThreadState::Runnable ||
        !scheduler.host_continuation_allowed(thread) ||
        scheduler.highest_runnable_priority() > info->scheduled_priority) {
        if (history != histories_.end()) {
            history->second.deadline = {};
            history->second.continuation_host_ns = 0;
        }
        host_continuation_.reset();
    }
    return host_continuation_;
}

XnuSliceCompletion GuestExecutionPolicy::observe(
    XnuThreadId thread, XnuSliceCompletion completion, bool translated_code,
    std::uint64_t host_execution_ns, std::chrono::nanoseconds host_slice_budget,
    std::uint64_t ticks_consumed, std::chrono::steady_clock::time_point execution_deadline)
{
    if (completion == XnuSliceCompletion::Terminate) {
        forget(thread);
        return completion;
    }
    auto history = histories_.find(thread);
    // Only the serial owner updates policy state. Carry the worker's actual
    // deadline across a host wait or deferred continuation.
    if (history != histories_.end() &&
        execution_deadline != std::chrono::steady_clock::time_point {})
        history->second.deadline = execution_deadline;
    if (completion == XnuSliceCompletion::HostAwait && host_continuation_ == thread)
        host_continuation_.reset();
    const auto continuation = completion == XnuSliceCompletion::Continue ||
                              completion == XnuSliceCompletion::HostAwait;
    if (continuation && host_execution_ns != 0 &&
        host_slice_budget > std::chrono::nanoseconds::zero()) {
        if (history == histories_.end())
            history = histories_.try_emplace(thread).first;
        auto& used = history->second.continuation_host_ns;
        const auto cap = static_cast<std::uint64_t>(throughput_budget_.count());
        used += std::min(host_execution_ns, cap - used);
        const auto turn_budget = history->second.continuation_budget_ns != 0
            ? history->second.continuation_budget_ns
            : static_cast<std::uint64_t>(host_slice_budget.count());
        if (used >= turn_budget ||
            (history->second.deadline != std::chrono::steady_clock::time_point {} &&
                std::chrono::steady_clock::now() >= history->second.deadline)) {
            // An expired response turn must still await its actual result.
            if (completion == XnuSliceCompletion::Continue)
                completion = XnuSliceCompletion::HostCooperate;
            history->second.deadline = {};
            used = 0;
        }
    } else if (history != histories_.end()) {
        history->second.continuation_host_ns = 0;
    }
    if (!continuation || completion == XnuSliceCompletion::HostCooperate) {
        if (history != histories_.end())
            history->second.deadline = {};
        if (host_continuation_ == thread)
            host_continuation_.reset();
    }
    if (completion == XnuSliceCompletion::HostCooperate && ticks_consumed == 0) {
        if (history == histories_.end())
            history = histories_.try_emplace(thread).first;
        auto& empty = history->second.empty_cooperations;
        if (empty < maximum_empty_cooperations) {
            ++empty;
            if (empty == maximum_empty_cooperations)
                ++progress_step_threads_;
        }
        // An empty return is not a throughput sample.
        return completion;
    }
    if (history != histories_.end()) {
        if (history->second.empty_cooperations >= maximum_empty_cooperations)
            --progress_step_threads_;
        history->second.empty_cooperations = 0;
    }
    if (translated_code) {
        if (history == histories_.end())
            history = histories_.try_emplace(thread).first;
        history->second.translation_active = true;
        history->second.saturation_level = 0U;
        return completion;
    }
    if (completion == XnuSliceCompletion::HostCooperate) {
        if (history == histories_.end())
            history = histories_.try_emplace(thread).first;
        history->second.translation_active = false;
        history->second.saturation_level = std::min<std::uint8_t>(
            maximum_saturation_level, history->second.saturation_level + 1U);
        return completion;
    }
    if (history == histories_.end())
        return completion;
    history->second.translation_active = false;
    if (history->second.saturation_level > 1U) {
        --history->second.saturation_level;
    } else if (history->second.continuation_host_ns == 0 &&
               history->second.deadline == std::chrono::steady_clock::time_point {}) {
        histories_.erase(history);
    }
    return completion;
}

void GuestExecutionPolicy::forget(XnuThreadId thread)
{
    if (const auto it = histories_.find(thread); it != histories_.end()) {
        if (it->second.empty_cooperations >= maximum_empty_cooperations)
            --progress_step_threads_;
        histories_.erase(it);
    }
    if (host_continuation_ == thread)
        host_continuation_.reset();
}

void GuestExecutionPolicy::forget_process(std::uint32_t process_id)
{
    if (host_continuation_ && host_continuation_->process == process_id)
        host_continuation_.reset();
    std::erase_if(histories_, [this, process_id](const auto& entry) {
        if (entry.first.process != process_id)
            return false;
        if (entry.second.empty_cooperations >= maximum_empty_cooperations)
            --progress_step_threads_;
        return true;
    });
}

} // namespace ilemu
