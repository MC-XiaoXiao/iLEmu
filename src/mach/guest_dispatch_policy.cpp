// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Choose bounded guest dispatch hints while preserving scheduler
// eligibility.

#include "mach/guest_dispatch_policy.hpp"

#include <algorithm>
#include <stdexcept>

namespace ilemu {
namespace {

    [[nodiscard]] bool outranked_by_run_queue(
        const XnuScheduler& scheduler, const XnuThreadSchedulingInfo& info)
    {
        const auto head = scheduler.peek_candidate_for_processor(
            info.bound_processor.value_or(0U));
        return head && head->priority > info.scheduled_priority;
    }

} // namespace

GuestDispatchPolicy::GuestDispatchPolicy(
    std::chrono::nanoseconds response_period)
    : realtime_burst_period_ { response_period }
    , interaction_lease_ { response_period * 8 }
{
    if (response_period <= std::chrono::nanoseconds::zero()) {
        throw std::invalid_argument { "response period must be positive" };
    }
}

GuestDispatchDecision GuestDispatchPolicy::decide(
    const XnuScheduler& scheduler,
    const GuestDispatchObservation& observation,
    std::optional<XnuThreadId> host_continuation)
{
    observe_interaction(observation);
    auto result = decide_hint(scheduler, observation);
    const auto guest_control = result.reason == GuestDispatchReason::Debugger ||
                               result.reason == GuestDispatchReason::ExplicitHandoff;
    // A recurring chain of different UI hints must not continually displace
    // a runnable file or graphics completion. Keep ordinary-head debt below.
    const bool urgent = observation.boost_ui && result.preferred_thread &&
        (result.reason == GuestDispatchReason::InputTarget ||
            result.reason == GuestDispatchReason::QueuedInput ||
            result.reason == GuestDispatchReason::RealtimeReceiver ||
            result.reason == GuestDispatchReason::RealtimeCallback ||
            result.reason == GuestDispatchReason::FrameDependency ||
            result.reason == GuestDispatchReason::IpcDependency ||
            result.reason == GuestDispatchReason::FramePreference);
    continuation_thread_ = host_continuation;
    if (!host_continuation)
        continuation_bypasses_ = 0;
    if (host_continuation && !guest_control &&
        (!urgent || continuation_bypasses_ >= preferred_process_burst_limit)) {
        result.preferred_thread = host_continuation;
        result.reason = GuestDispatchReason::HostContinuation;
    }
    // A high-priority ordinary head can itself be a UI thread. Reserve an
    // age-based opportunity as well, subject to the same per-head debt below.
    // Retry a denied grant rather than synchronizing with every fourth turn.
    constexpr std::size_t age_interval = 12;
    if (observation.boost_ui && !guest_control) {
        if (ui_dispatches_ < age_interval)
            ++ui_dispatches_;
        if (ui_dispatches_ == age_interval) {
            if (!age_grant_ || !scheduler.is_runnable(*age_grant_))
                age_grant_ = scheduler.oldest_runnable_thread_except();
            result.preferred_thread = age_grant_;
            result.reason = GuestDispatchReason::Ordinary;
        }
    }
    const auto finish = [&] {
        // A host continuation, input hint or ordinary grant can name the
        // same issuer as a yielded frame. Honor the yield across all hints.
        const auto yielded = observation.realtime_yielded_thread;
        if (!guest_control && yielded && (!result.preferred_thread || result.preferred_thread == yielded)) {
            if (const auto peer = scheduler.oldest_runnable_thread_except(yielded)) {
                result.preferred_thread = peer;
                result.reason = GuestDispatchReason::RealtimeYieldDependency;
            } else if (result.preferred_thread == yielded) {
                result.preferred_thread.reset();
                result.reason = GuestDispatchReason::Ordinary;
            }
        }
        if (host_continuation && !guest_control && result.preferred_thread != host_continuation &&
            continuation_bypasses_ < preferred_process_burst_limit)
            ++continuation_bypasses_;
        foreground_grant_ = result.reason == GuestDispatchReason::ForegroundProcess
            ? result.preferred_thread : std::nullopt;
        return result;
    };
    if (preference_turns_.size() != scheduler.processor_count())
        preference_turns_.resize(scheduler.processor_count());
    // An ordinary decision cannot incur debt. With no displaced heads
    // outstanding there is nothing to arbitrate on any processor.
    if (guest_control || (!result.preferred_thread &&
            std::ranges::all_of(preference_turns_, [](const auto& turns) { return turns.empty(); })))
        return finish();
    // A burst break can return an empty hint. Arbitrate on the processor
    // that the input/frame owner was bypassing even on that ordinary turn.
    auto target = result.preferred_thread;
    if (!target && (observation.frame_preference_thread || observation.frame_continuation_thread)) {
        target = observation.input_target_thread ? observation.input_target_thread
                                                 : observation.frame_continuation_thread;
        if (!target)
            target = observation.frame_preference_thread;
    }
    const auto* info = target ? scheduler.find_info(*target) : nullptr;
    const auto processor = info && info->bound_processor
        ? *info->bound_processor : 0U;

    // Admission may stop after the primary (serial work, a lane limit or
    // dependent VMs). Charge distinct displaced heads before admission.
    // Actual service on any admitted lane repays that head's debt.
    std::optional<XnuThreadId> shared_head;
    std::optional<XnuThreadId> grant;
    std::optional<std::chrono::steady_clock::time_point> earliest;
    for (std::size_t lane = 0; lane < scheduler.processor_count(); ++lane) {
        const auto cpu = lane == 0 ? processor : lane <= processor ? lane - 1 : lane;
        const auto head = scheduler.peek_candidate_for_processor(cpu);
        if (!head || result.preferred_thread == head->thread || head->thread == shared_head)
            continue;
        const auto ordinary_head = head->thread;
        auto queue = cpu;
        if (scheduler.processor_count() > 1) {
            if (!head->local) {
                // The global queue can be visible on several CPUs. Keep its
                // debt on one CPU even when successive hints change lanes.
                shared_head = ordinary_head;
                queue = 0;
            }
            if (cpu != processor && info && head->priority < info->scheduled_priority)
                continue;
        }
        auto& turns = preference_turns_[queue];
        auto turn = std::find_if(turns.begin(), turns.end(), [&](const auto& entry) {
            return entry.ordinary_head == ordinary_head;
        });
        if (turn == turns.end()) {
            if (!result.preferred_thread)
                continue;
            std::erase_if(turns, [&](const auto& entry) {
                const auto* state = scheduler.find_info(entry.ordinary_head);
                return !state || state->state == XnuThreadState::Waiting;
            });
            if (turns.capacity() == 0U)
                turns.reserve(8U);
            turns.push_back(PreferenceTurn { ordinary_head,
                observation.now + realtime_burst_period_, 0U });
            turn = turns.end() - 1;
        }
        if (turn->bypasses >= preferred_process_burst_limit ||
            (turn->deadline && observation.now >= *turn->deadline)) {
            if (!grant || turn->deadline < earliest) {
                grant = ordinary_head;
                earliest = turn->deadline;
            }
        } else if (result.preferred_thread) {
            ++turn->bypasses;
        }
    }
    if (grant) {
        result.preferred_thread = grant;
        result.reason = GuestDispatchReason::Ordinary;
    }
    return finish();
}

std::optional<XnuThreadId> GuestDispatchPolicy::choose_native_thread(
    const XnuScheduler& scheduler, const GuestDispatchObservation& supplied, bool* mandatory_fairness)
{
    if (mandatory_fairness)
        *mandatory_fairness = false;
    observe_interaction(supplied);
    const auto count = scheduler.runnable_count();
    if (count == 0U) {
        age_grant_.reset();
        native_fifo_bypasses_ = 0U;
        native_bypasses_ = 0U;
        input_target_burst_ = 0U;
        if (input_process_ && supplied.now < interaction_deadline_)
            input_process_.reset();
        return std::nullopt;
    }
    const bool guest_control = supplied.debugger_thread || supplied.explicit_handoff_thread;
    const bool has_input_hint = !guest_control &&
        ((supplied.input_target_thread && supplied.input_target_thread != supplied.realtime_yielded_thread) ||
            (input_process_ && supplied.now < interaction_deadline_));
    // A single queued owner has no peer to bypass it.
    if (count == 1U && !has_input_hint) {
        age_grant_.reset();
        native_fifo_bypasses_ = 0U;
        native_bypasses_ = 0U;
        input_target_burst_ = 0U;
        return scheduler.peek_next_for_any_processor();
    }

    const auto yielded = supplied.realtime_yielded_thread;
    // A peer lane may already have served the bypassed FIFO head. Track
    // the actual head across native decisions, independently of which UI
    // owner is preferred or temporarily yielding on this turn.
    const auto fifo_head = scheduler.oldest_runnable_thread_except();
    if (age_grant_ != fifo_head) {
        age_grant_ = fifo_head;
        native_fifo_bypasses_ = 0U;
        native_bypasses_ = 0U;
    }
    // Keep the exact frame owner on control. Admission reports service
    // on every lane, so a pending FIFO grant survives a sequence of
    // different frame owners and is repaid between frames.
    if (supplied.protect_native && !guest_control && supplied.frame_preference_thread &&
        supplied.frame_preference_thread != yielded && scheduler.is_runnable(*supplied.frame_preference_thread))
        return supplied.frame_preference_thread;
    auto oldest = fifo_head;
    if (count > 1U && yielded && yielded == fifo_head)
        oldest = scheduler.oldest_runnable_thread_except(yielded);
    const auto grant = [&](std::optional<XnuThreadId> thread) {
        if (mandatory_fairness)
            return thread;
        // Priority and interactive grants can already serve the FIFO head.
        if (thread == oldest) {
            native_fifo_bypasses_ = 0U;
            native_bypasses_ = 0U;
        } else {
            ++native_fifo_bypasses_;
        }
        return thread;
    };

    // Live frame and IPC work share one bounded allowance. Changing the
    // receiver or provider cannot renew it while the same head waits.
    constexpr std::size_t frame_burst_limit = 24U;
    const auto live_hint = [&](const auto& thread) {
        return supplied.boost_ui && !guest_control && thread && thread != yielded &&
            native_fifo_bypasses_ < frame_burst_limit && scheduler.is_runnable(*thread);
    };
    const bool frame = live_hint(supplied.frame_preference_thread);
    const bool frame_work = frame || live_hint(supplied.ipc_dependency_thread);
    // Native deferred work names the oldest ready boot task or RPC server.
    // Share the UI allowance across changes of server and keep FIFO debt.
    const bool boot_work = !frame_work && !supplied.boost_ui &&
        supplied.deferred_thread && supplied.deferred_thread != yielded &&
        scheduler.is_runnable(*supplied.deferred_thread);
    const auto burst_limit = frame_work ? frame_burst_limit : (supplied.boost_ui || boot_work)
        ? 2U * preferred_process_burst_limit + 1U : preferred_process_burst_limit;
    const bool fifo_turn = native_fifo_bypasses_ >= burst_limit;
    if (mandatory_fairness && fifo_turn && !guest_control && !supplied.protect_native) {
        // An occupied VM or a resumed, uncommitted carrier can stay at the
        // FIFO head for many refills. Spend this opportunity once. Placement
        // will look for the oldest eligible owner without stopping a worker.
        native_fifo_bypasses_ = 0;
        native_bypasses_ = 0;
        age_grant_.reset();
        *mandatory_fairness = true;
        return oldest;
    }
    if (fifo_turn && !guest_control && !has_input_hint) {
        native_bypasses_ = 0U;
        return grant(oldest);
    }
    if (frame && native_bypasses_ < burst_limit) {
        ++native_bypasses_;
        return grant(supplied.frame_preference_thread);
    }

    const auto priority_head = scheduler.peek_next_for_any_processor();
    const auto use_guest_priority = priority_head != yielded;
    const auto ordinary = use_guest_priority && !fifo_turn ? priority_head : oldest;
    if (!guest_control && !supplied.input_target_thread && !supplied.frame_dependency_thread &&
        !supplied.frame_continuation_thread && !supplied.queued_input_thread &&
        !supplied.ipc_dependency_thread && !supplied.realtime_work_pending &&
        !supplied.realtime_inflight && !supplied.realtime_notification_pending &&
        !supplied.realtime_callback_thread && !supplied.frame_preference_thread &&
        !supplied.deferred_thread && !supplied.foreground_transition_process &&
        !supplied.active_process && supplied.foreground_processes.empty() &&
        !input_process_ && !supplied.interaction_generation) {
        // End the same preference bursts as an ordinary decide_hint turn.
        input_target_burst_ = 0U;
        frame_dependency_burst_ = 0U;
        preferred_process_.reset();
        preferred_process_burst_ = 0U;
        native_bypasses_ = 0U;
        return grant(ordinary);
    }

    // Most yields concern an unrelated carrier. Copy the observation only
    // when the yielded thread actually occurs in a filtered hint.
    std::optional<GuestDispatchObservation> filtered;
    if (yielded && (supplied.input_target_thread == yielded || supplied.queued_input_thread == yielded ||
            supplied.frame_dependency_thread == yielded || supplied.frame_continuation_thread == yielded ||
            supplied.ipc_dependency_thread == yielded || supplied.deferred_thread == yielded)) {
        auto& hints = filtered.emplace(supplied);
        for (auto* target : { &hints.input_target_thread, &hints.queued_input_thread,
                 &hints.frame_dependency_thread, &hints.frame_continuation_thread,
                 &hints.ipc_dependency_thread, &hints.deferred_thread })
            if (*target == yielded)
                target->reset();
    }
    const auto& observation = filtered ? *filtered : supplied;
    auto decision = decide_hint(scheduler, observation);
    // Reserve the last preferred turn for a ready guest launch destination
    // when display callbacks have kept the application off the fast path.
    if ((native_bypasses_ == burst_limit - 1U ||
            (use_guest_priority &&
                native_fifo_bypasses_ == burst_limit - 1U)) &&
        observation.foreground_transition_process &&
        !(frame_work && decision.reason == GuestDispatchReason::IpcDependency)) {
        if (const auto launching = scheduler.highest_priority_runnable_thread(
                *observation.foreground_transition_process, yielded)) {
            decision.preferred_thread = launching;
            decision.reason = GuestDispatchReason::ForegroundTransition;
        }
    }
    auto preferred = decision.preferred_thread;
    // IPC hints identify a provider task by its oldest runnable member.
    // Honor the task's run queue so a low-QoS sibling cannot take the
    // donated turn ahead of a boosted receiver.
    // A deferred boot grant also names a task by age. Keep the same FIFO
    // burst limit as other native hints and honor the task's own priorities.
    if ((decision.reason == GuestDispatchReason::IpcDependency ||
            decision.reason == GuestDispatchReason::DeferredThread) && preferred)
        preferred = scheduler.highest_priority_runnable_thread(preferred->process, yielded);
    const auto ordinary_dependency = preferred &&
        ((decision.reason == GuestDispatchReason::RealtimeDependency &&
             preferred->process != observation.realtime_process) ||
            (decision.reason == GuestDispatchReason::ForegroundTransition &&
                preferred->process != observation.foreground_transition_process));
    // A settled visible owner can have runnable work between interrupts. Use
    // the actual guest priority within that task and respect higher-priority
    // work even when its FIFO position is behind the owner.
    if (!preferred && observation.active_process &&
        !observation.realtime_work_pending && !observation.frame_dependency_thread &&
        !observation.input_target_thread && !observation.queued_input_thread &&
        !observation.foreground_transition_process) {
        const auto active = scheduler.highest_priority_runnable_thread(
            *observation.active_process, yielded);
        if (active && !outranked_by_run_queue(scheduler, *scheduler.find_info(*active)))
            preferred = active;
    }
    if (fifo_turn || !ordinary || !preferred || preferred == ordinary || preferred == yielded ||
        ordinary_dependency || native_bypasses_ >= burst_limit) {
        native_bypasses_ = 0U;
        return grant(ordinary);
    }
    if (decision.reason == GuestDispatchReason::ForegroundProcess)
        last_foreground_preference_ = preferred->process;
    ++native_bypasses_;
    return grant(preferred);
}

void GuestDispatchPolicy::observe_native_admission(std::span<const XnuScheduledSlice> admitted)
{
    if (!age_grant_ || admitted.empty())
        return;
    // A peer can discharge the debt even if the first reservation was a
    // different VM. A mandatory opportunity already reset the counter.
    if (std::ranges::find(admitted, *age_grant_, &XnuScheduledSlice::thread) != admitted.end()) {
        native_fifo_bypasses_ = 0;
        native_bypasses_ = 0;
    } else {
        ++native_fifo_bypasses_;
    }
}

void GuestDispatchPolicy::observe_execution(std::size_t /*processor*/,
    XnuThreadId thread, std::uint64_t ticks_consumed)
{
    if (ticks_consumed == 0U)
        return;
    if (thread == foreground_grant_) {
        last_foreground_preference_ = thread.process;
        foreground_grant_.reset();
    }
    if (thread == continuation_thread_)
        continuation_bypasses_ = 0;
    if (thread == age_grant_) {
        age_grant_.reset();
        ui_dispatches_ = 0;
    }
    // Real progress retires this thread's debt even after processor migration.
    for (auto& turns : preference_turns_)
        std::erase_if(turns, [&](const auto& entry) {
            return entry.ordinary_head == thread;
        });
}

GuestDispatchDecision GuestDispatchPolicy::decide_interactive_process(
    const XnuScheduler& scheduler, std::optional<XnuThreadId> candidate,
    GuestDispatchReason reason, bool boost_ui)
{
    if (!candidate) {
        preferred_process_.reset();
        preferred_process_burst_ = 0U;
        return { };
    }
    // Outside a bounded UI window, role hints respect native priority.
    if (!boost_ui && reason == GuestDispatchReason::ForegroundProcess &&
        outranked_by_run_queue(scheduler, *scheduler.find_info(*candidate)))
        return { };
    if (preferred_process_ != candidate->process) {
        preferred_process_ = candidate->process;
        preferred_process_burst_ = 0U;
    }
    if (preferred_process_burst_ >= preferred_process_burst_limit) {
        // Return one selection to the ordinary XNU queue after every bounded
        // role burst. The queue can still choose this process naturally, but
        // an unrelated higher-priority dependency cannot be starved by host
        // foreground QoS.
        preferred_process_burst_ = 0U;
        return { };
    }
    ++preferred_process_burst_;
    return { candidate, reason, false };
}

GuestDispatchDecision GuestDispatchPolicy::decide_hint(
    const XnuScheduler& scheduler,
    const GuestDispatchObservation& observation)
{
    GuestDispatchDecision result;
    const auto direct = [&](std::optional<XnuThreadId> thread,
                            GuestDispatchReason reason) {
        preferred_process_.reset();
        preferred_process_burst_ = 0U;
        result.preferred_thread = thread;
        result.reason = reason;
        return result;
    };
    const auto realtime = [&](std::optional<XnuThreadId> thread,
                              GuestDispatchReason reason) {
        if (reason != GuestDispatchReason::QueuedInput &&
            reason != GuestDispatchReason::IpcDependency && thread &&
            observation.active_process == thread->process &&
            (!observation.foreground_transition_process ||
                observation.foreground_transition_process == thread->process)) {
            // Preserve callback locality for the settled foreground owner.
            realtime_burst_deadline_.reset();
            return direct(thread, reason);
        }
        if (!realtime_burst_deadline_)
            realtime_burst_deadline_ =
                observation.now + realtime_burst_period_;
        if (observation.now >= *realtime_burst_deadline_) {
            // A stream of notifications can continuously renew its callback
            // lease, including while another process must finish a foreground
            // handoff. Bound that realtime dependency chain independently
            // of those leases. An ordinary priority selection can pick the
            // callback again while a lower-priority service worker is waiting;
            // give the oldest other runnable continuation one bounded turn.
            // Changing callback, receiver or process must not restart the burst.
            realtime_burst_deadline_.reset();
            const auto dependency = thread
                ? scheduler.oldest_runnable_thread_except(*thread)
                : std::nullopt;
            return direct(dependency, dependency
                ? GuestDispatchReason::RealtimeDependency
                : GuestDispatchReason::Ordinary);
        }
        return direct(thread, reason);
    };
    if (observation.debugger_thread) {
        return direct(observation.debugger_thread,
            GuestDispatchReason::Debugger);
    }

    if (observation.explicit_handoff_thread) {
        if (scheduler.is_runnable(*observation.explicit_handoff_thread)) {
            return direct(observation.explicit_handoff_thread,
                GuestDispatchReason::ExplicitHandoff);
        }
        result.explicit_handoff_stale = true;
    }

    if (observation.input_target_thread &&
        scheduler.is_runnable(*observation.input_target_thread)) {
        input_process_ = observation.input_target_thread->process;
        interaction_deadline_ = observation.now + interaction_lease_;
        if (++input_target_burst_ < preferred_process_burst_limit)
            return direct(observation.input_target_thread,
                GuestDispatchReason::InputTarget);
        if (input_target_burst_ > preferred_process_burst_limit) {
            if (input_target_burst_ == preferred_process_burst_limit + 1U) {
                // Firmware callbacks can spin on work owned by another
                // thread. Keep that dependency's bounded turn too.
                if (const auto dependency = scheduler.oldest_runnable_thread(
                        *input_process_, observation.input_target_thread))
                    return direct(dependency, GuestDispatchReason::InputProcess);
            }
            input_target_burst_ = 0U;
            return direct(std::nullopt, GuestDispatchReason::Ordinary);
        }
        // Let a real frame dependency use the last preferred turn before
        // ordinary-head debt is exhausted. Input remains the fallback below
        // when no frame work is ready.
    } else {
        input_target_burst_ = 0U;
    }

    // A resumed issuer shares the existing frame burst and ordinary-head
    // debt. Never displace an IPC provider, a guest yield or a higher priority
    // queue head for locality, even if the implementation turn has expired.
    const auto frame = observation.frame_dependency_thread
        ? observation.frame_dependency_thread : observation.frame_continuation_thread;
    const auto* frame_info = frame ? scheduler.find_info(*frame) : nullptr;
    const auto may_continue = [&] {
        if (frame != observation.frame_continuation_thread)
            return true;
        return frame != observation.realtime_yielded_thread &&
            (!observation.ipc_dependency_thread || !scheduler.is_runnable(*observation.ipc_dependency_thread)) &&
            !outranked_by_run_queue(scheduler, *frame_info);
    };
    if (frame_info && frame_info->state == XnuThreadState::Runnable && may_continue()) {
        // A compositor wake must not hide a queued foreground frame callback.
        // Follow the real receiver, including after touch input has ended, but
        // return every fourth decision to the existing realtime/XNU paths.
        if (++frame_dependency_burst_ <= preferred_process_burst_limit)
            return direct(frame, GuestDispatchReason::FrameDependency);
        // Do not turn the frame burst's ordinary opportunity into an input
        // preference when these two bounded bursts meet.
        if (input_target_burst_ == preferred_process_burst_limit) {
            frame_dependency_burst_ = 0U;
            return direct(std::nullopt, GuestDispatchReason::Ordinary);
        }
    }
    frame_dependency_burst_ = 0U;

    if (observation.queued_input_thread &&
        scheduler.is_runnable(*observation.queued_input_thread)) {
        // Queued input has not entered a native callback yet. Preserve active
        // input/frame dependencies and bound this receiver with the existing
        // realtime dependency budget rather than renewing an input burst.
        return realtime(observation.queued_input_thread,
            GuestDispatchReason::QueuedInput);
    }

    if (observation.ipc_dependency_thread &&
        scheduler.is_runnable(*observation.ipc_dependency_thread)) {
        // Native importance already identifies a live queued request from
        // the foreground task. Async workers need no invented wait linkage;
        // share the existing bounded dependency budget with input/display.
        return realtime(observation.ipc_dependency_thread,
            GuestDispatchReason::IpcDependency);
    }

    if (!observation.active_process && input_target_burst_ == 0U &&
        (observation.foreground_transition_process ||
            observation.interaction_generation != 0U)) {
        if (!realtime_burst_deadline_)
            realtime_burst_deadline_ =
                observation.now + realtime_burst_period_;
        if (observation.now >= *realtime_burst_deadline_) {
            // Native resume can wait for service workers after the display
            // callback lease expires. Keep handoff fairness until firmware
            // establishes foreground ownership. Before the first input or app
            // launch, ordinary boot services follow the Guest run queues.
            realtime_burst_deadline_.reset();
            const auto dependency = scheduler.oldest_runnable_thread_except();
            return direct(dependency, dependency
                ? GuestDispatchReason::ForegroundTransition
                : GuestDispatchReason::Ordinary);
        }
    }

    if (observation.realtime_work_pending &&
        observation.realtime_yielded_thread && observation.realtime_process) {
        if (const auto dependency =
                scheduler.highest_priority_runnable_thread(
                    *observation.realtime_process,
                    observation.realtime_yielded_thread)) {
            return realtime(dependency,
                GuestDispatchReason::RealtimeYieldDependency);
        }
    }

    const auto* inflight = observation.realtime_inflight && observation.realtime_inflight_thread
        ? scheduler.find_info(*observation.realtime_inflight_thread) : nullptr;
    if (inflight && inflight->state == XnuThreadState::Runnable &&
        observation.realtime_inflight_thread != observation.realtime_yielded_thread) {
        // Inflight ownership can outlive a callback that submits no frame.
        // It preserves locality, not a Guest priority donation. Let the native
        // queue preempt it without discarding the callback watermark.
        if (outranked_by_run_queue(scheduler, *inflight))
            return direct(std::nullopt, GuestDispatchReason::Ordinary);
        return realtime(observation.realtime_inflight_thread,
            GuestDispatchReason::RealtimeInflight);
    }

    if (observation.realtime_notification_pending &&
        observation.realtime_receiver_thread &&
        observation.realtime_receiver_thread !=
            observation.realtime_yielded_thread &&
        scheduler.is_runnable(*observation.realtime_receiver_thread)) {
        return realtime(observation.realtime_receiver_thread,
            GuestDispatchReason::RealtimeReceiver);
    }

    const auto* callback = observation.realtime_callback_thread
        ? scheduler.find_info(*observation.realtime_callback_thread) : nullptr;
    if (callback && callback->state == XnuThreadState::Runnable &&
        observation.realtime_callback_thread != observation.realtime_yielded_thread) {
        return realtime(observation.realtime_callback_thread,
            GuestDispatchReason::RealtimeCallback);
    }

    if (callback && callback->state != XnuThreadState::Runnable &&
        observation.realtime_process &&
        (observation.realtime_notification_pending || observation.realtime_lease_active)) {
        if (observation.realtime_receiver_thread &&
            scheduler.is_runnable(*observation.realtime_receiver_thread)) {
            return realtime(observation.realtime_receiver_thread,
                GuestDispatchReason::RealtimeReceiver);
        }
        if (const auto dependency = scheduler.highest_priority_runnable_thread(
                *observation.realtime_process, observation.realtime_callback_thread)) {
            return realtime(dependency, GuestDispatchReason::RealtimeDependency);
        }
    }

    if (inflight && inflight->state != XnuThreadState::Runnable && observation.realtime_process) {
        if (const auto dependency = scheduler.highest_priority_runnable_thread(
                *observation.realtime_process, observation.realtime_inflight_thread)) {
            return realtime(dependency, GuestDispatchReason::RealtimeDependency);
        }
    }

    if (input_target_burst_ == preferred_process_burst_limit)
        return direct(observation.input_target_thread,
            GuestDispatchReason::InputTarget);

    if (observation.active_process)
        realtime_burst_deadline_.reset();

    // Soft lane preferences compete with other hints before continuation,
    // age and queue-head arbitration. Never replace a resolved grant.
    if (observation.frame_preference_thread &&
        scheduler.is_runnable(*observation.frame_preference_thread))
        return direct(observation.frame_preference_thread, GuestDispatchReason::FramePreference);
    if (observation.deferred_thread && scheduler.is_runnable(*observation.deferred_thread))
        return direct(observation.deferred_thread, GuestDispatchReason::DeferredThread);

    if (observation.foreground_transition_process) {
        auto decision = decide_interactive_process(scheduler,
            scheduler.highest_priority_runnable_thread(*observation.foreground_transition_process),
            GuestDispatchReason::ForegroundTransition);
        decision.explicit_handoff_stale = result.explicit_handoff_stale;
        return decision;
    }
    if (input_process_ && observation.now < interaction_deadline_) {
        // Input delivery often wakes a run-loop receiver which then hands work
        // to another thread in the same process. Keep that real dependency
        // preferred for a bounded lease instead of discarding all input
        // locality after one exact-thread dispatch. If it blocks, immediately
        // fall through to the active process; if it remains runnable, the
        // existing burst limit still yields every fourth selection to XNU's
        // ordinary queue.
        if (const auto candidate = scheduler.highest_priority_runnable_thread(*input_process_)) {
            auto decision = decide_interactive_process(scheduler,
                candidate, GuestDispatchReason::InputProcess);
            decision.explicit_handoff_stale = result.explicit_handoff_stale;
            return decision;
        }
        input_process_.reset();
    }
    // Rotate process opportunities without letting an unserved low-priority
    // sibling pin the choice. Thread priority within each process stays native.
    const auto foreground = observation.foreground_processes;
    const auto previous = last_foreground_preference_
        ? std::find(foreground.begin(), foreground.end(),
              *last_foreground_preference_)
        : foreground.end();
    const auto start = previous == foreground.end()
        ? 0U : static_cast<std::size_t>(previous - foreground.begin()) + 1U;
    for (std::size_t offset = 0; offset < foreground.size(); ++offset) {
        const auto process = foreground[(start + offset) % foreground.size()];
        const auto candidate = scheduler.highest_priority_runnable_thread(process);
        if (!candidate)
            continue;
        auto decision = decide_interactive_process(scheduler,
            candidate, GuestDispatchReason::ForegroundProcess, observation.boost_ui);
        decision.explicit_handoff_stale = result.explicit_handoff_stale;
        return decision;
    }
    if (observation.active_process &&
        observation.now < interaction_deadline_) {
        auto decision = decide_interactive_process(scheduler,
            scheduler.highest_priority_runnable_thread(*observation.active_process),
            GuestDispatchReason::InteractiveProcess);
        decision.explicit_handoff_stale = result.explicit_handoff_stale;
        return decision;
    }

    preferred_process_.reset();
    preferred_process_burst_ = 0U;
    return result;
}

} // namespace ilemu
