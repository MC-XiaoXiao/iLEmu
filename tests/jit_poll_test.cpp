// SPDX-License-Identifier: MPL-2.0
#include "foundation/cpu.hpp"
#include "foundation/guest_execution_coordinator.hpp"
#include "foundation/host_file_pager.hpp"
#include "foundation/output.hpp"
#include "foundation/performance.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "guest_host_continuation.hpp"
#include "iokit/environment.hpp"
#include "jit_event_poll.hpp"
#include "jit_frame_continuation.hpp"
#include "jit_lane_policy.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_psynch_runtime.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel.hpp"
#include "kernel/kevent_wire.hpp"
#include "mach/guest_dispatch_policy.hpp"
#include "mach/mig_wire_abi.hpp"
#include "mach/support.hpp"
#include "network/darwin_socket_abi.hpp"
#include "network/host_network.hpp"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <iostream>
#include <latch>
#include <thread>
#include <sys/socket.h>
#include <unistd.h>

using namespace ilemu;

static void dispatch_priority()
{
    XnuScheduler scheduler;
    const XnuThreadId host { 1, 0 }, ui { 2, 0 };
    assert(scheduler.register_thread(host));
    assert(scheduler.register_thread(ui));
    GuestDispatchPolicy policy;
    GuestDispatchObservation input { };
    input.boost_ui = true;
    input.frame_dependency_thread = ui;
    input.input_target_thread = ui;
    assert(policy.decide(scheduler, input, host).preferred_thread == ui);
    for (int i = 0; i < 2; ++i)
        (void)policy.decide(scheduler, input, host);
    assert(policy.decide(scheduler, input, host).preferred_thread == host);
    input.explicit_handoff_thread = host;
    assert(policy.decide(scheduler, input, ui).reason ==
           GuestDispatchReason::ExplicitHandoff);
    input.debugger_thread = ui;
    assert(policy.decide(scheduler, input, host).reason ==
           GuestDispatchReason::Debugger);
}

static void frame_fairness()
{
    const XnuThreadId dependency { 1, 0 }, ui { 2, 0 }, host { 3, 0 };
    GuestDispatchObservation input { };
    input.boost_ui = true;
    input.frame_preference_thread = ui;
    input.input_target_thread = ui;
    input.deferred_thread = ui;
    {
        XnuScheduler scheduler(1000, 10000, 2);
        assert(scheduler.register_thread(dependency));
        assert(scheduler.register_thread(ui));
        assert(scheduler.bind_thread(dependency, 1));
        assert(scheduler.bind_thread(ui, 1));
        assert(scheduler.peek_next_for_processor(1) == dependency);
        GuestDispatchPolicy policy;
        for (int i = 0; i < 3; ++i)
            assert(policy.decide(scheduler, input).preferred_thread == ui);
        // A normal burst break must survive a frame hint. The next urgent
        // dispatch still owes the bound head service after an empty turn.
        const auto grant = policy.decide(scheduler, input);
        assert(grant.reason == GuestDispatchReason::Ordinary);
        assert(grant.preferred_thread == dependency);
        policy.observe_execution(1, dependency, 0);
        assert(policy.decide(scheduler, input).preferred_thread == dependency);
        policy.observe_execution(1, dependency, 1);
        assert(policy.decide(scheduler, input).preferred_thread == ui);
    }
    {
        XnuScheduler scheduler;
        assert(scheduler.register_thread(ui));
        assert(scheduler.register_thread(host));
        GuestDispatchPolicy policy;
        for (int i = 0; i < 3; ++i)
            assert(policy.decide(scheduler, input, host).preferred_thread == ui);
        assert(policy.decide(scheduler, input, host).reason == GuestDispatchReason::HostContinuation);
        policy.observe_execution(0, host, 0);
        assert(policy.decide(scheduler, input, host).preferred_thread == host);
        policy.observe_execution(0, host, 1);
        assert(policy.decide(scheduler, input, host).preferred_thread == ui);
    }
    {
        XnuScheduler scheduler;
        assert(scheduler.register_thread(dependency, xnu::scheduler::default_base_priority - 1));
        assert(scheduler.register_thread(ui));
        assert(scheduler.peek_next_for_processor(0) == ui);
        GuestDispatchPolicy policy;
        for (int i = 0; i < 11; ++i) {
            const auto decision = policy.decide(scheduler, input);
            const auto slice = scheduler.choose_next(0, decision.preferred_thread);
            assert(slice && slice->thread == ui);
            policy.observe_execution(0, ui, 1);
            assert(scheduler.complete_slice(ui, 1, XnuSliceCompletion::HostCooperate));
        }
        assert(policy.decide(scheduler, input).preferred_thread == dependency);
        assert(scheduler.choose_next(0, dependency));
        policy.observe_execution(0, dependency, 0);
        assert(scheduler.complete_slice(dependency, 0, XnuSliceCompletion::HostCooperate));
        assert(policy.decide(scheduler, input).preferred_thread == dependency);
        policy.observe_execution(0, dependency, 1);
        assert(policy.decide(scheduler, input).preferred_thread == ui);
        input.input_target_thread.reset();
        assert(policy.decide(scheduler, input).reason == GuestDispatchReason::FramePreference);
    }
}

static void cancelled_peer_fairness()
{
    const XnuThreadId peer { 1, 0 }, ui { 2, 0 };
    XnuScheduler scheduler(1000, 10000, 2);
    assert(scheduler.register_thread(peer, xnu::scheduler::default_base_priority - 1));
    assert(scheduler.register_thread(ui));
    const auto age = scheduler.threads_.at(peer).runnable_enqueue_sequence;
    GuestDispatchPolicy dispatch;
    GuestDispatchObservation frame { };
    frame.boost_ui = true;
    frame.frame_preference_thread = ui;
    for (int turn = 0; turn < 11; ++turn) {
        const auto hint = dispatch.decide(scheduler, frame).preferred_thread;
        const auto primary = scheduler.reserve_slice(0, hint).value();
        assert(primary.thread == ui);
        const auto skipped = scheduler.reserve_slice(1).value();
        assert(skipped.thread == peer);
        assert(scheduler.activate_reserved_slice(primary));
        assert(scheduler.cancel_reserved_slice(skipped));
        dispatch.observe_execution(0, ui, 1);
        assert(scheduler.complete_slice(ui, 1, XnuSliceCompletion::HostCooperate));
        assert(scheduler.threads_.at(peer).runnable_enqueue_sequence == age);
        assert(scheduler.oldest_runnable_thread_except() == peer);
    }
    const auto grant = dispatch.decide(scheduler, frame);
    assert(grant.reason == GuestDispatchReason::Ordinary && grant.preferred_thread == peer);
    const auto served = scheduler.reserve_slice(0, grant.preferred_thread).value();
    assert(served.thread == peer && scheduler.activate_reserved_slice(served));
    dispatch.observe_execution(0, peer, 1);
    assert(scheduler.complete_slice(peer, 1, XnuSliceCompletion::HostCooperate));
    assert(scheduler.oldest_runnable_thread_except() == ui);
}

static void cancelled_peer_history()
{
    using namespace std::chrono_literals;
    const XnuThreadId peer { 1, 0 }, previous { 2, 0 };
    XnuScheduler scheduler(1000, 10000, 2);
    assert(scheduler.register_thread(previous));
    assert(scheduler.choose_next(1, previous));
    assert(scheduler.complete_slice(previous, 1, XnuSliceCompletion::HostCooperate));
    assert(scheduler.depress(previous, 100));
    assert(scheduler.register_thread(peer));
    assert(scheduler.choose_next(0, peer));
    assert(scheduler.complete_slice(peer, 1, XnuSliceCompletion::HostAwait));
    assert(scheduler.make_runnable(peer));
    assert(scheduler.depress(peer, 100));
    const auto now = std::chrono::steady_clock::now();
    GuestExecutionPolicy execution(16ms);
    execution.commit_budget(peer, { 4ms, now + 4ms, true });
    execution.host_completed(peer);
    assert(execution.host_continuation(scheduler, now) == peer);
    const auto contexts = scheduler.processor_contexts_;
    const auto before = scheduler.info(peer).value();
    const auto switches = scheduler.task_statistics(peer.process, true)->context_switches;
    const auto deadlines = scheduler.depression_order_;
    performance_counters().reset(true);
    const auto cancelled = scheduler.reserve_slice(1, peer).value();
    assert(!scheduler.complete_slice(peer, 0, XnuSliceCompletion::HostCooperate));
    assert(scheduler.cancel_reserved_slice(cancelled));
    assert(!scheduler.cancel_reserved_slice(cancelled));
    const auto after = scheduler.info(peer).value();
    assert(scheduler.processor_contexts_ == contexts && after.last_processor == before.last_processor);
    assert(after.timeslice_processor == before.timeslice_processor &&
        after.remaining_timeslices == before.remaining_timeslices);
    assert(scheduler.task_statistics(peer.process, true)->context_switches == switches);
    assert(after.depressed && after.scheduled_priority == before.scheduled_priority &&
        scheduler.depression_order_ == deadlines);
    assert(scheduler.host_continuation_allowed(peer));
    assert(execution.host_continuation(scheduler, now + 1ms) == peer);
    assert(performance_counters().snapshot().scheduler_dispatches == 0);
    const auto retry = scheduler.reserve_slice(1, peer).value();
    assert(!scheduler.cancel_reserved_slice(cancelled));
    assert(!scheduler.activate_reserved_slice(cancelled));
    assert(scheduler.activate_reserved_slice(retry));
    assert(!scheduler.cancel_reserved_slice(retry));
    assert(!scheduler.info(peer)->depressed && scheduler.processor_contexts_[1] == peer);
    assert(scheduler.task_statistics(peer.process, true)->context_switches == switches + 1);
    assert(performance_counters().snapshot().scheduler_dispatches == 1);
    performance_counters().reset(false);
    assert(scheduler.complete_slice(peer, 1, XnuSliceCompletion::HostCooperate));
}

static void late_admission()
{
    using namespace runtime_detail;
    using namespace std::chrono_literals;
    const XnuThreadId primary { 1, 0 }, peer { 2, 0 };
    XnuScheduler scheduler(1000, 10000, 2);
    scheduler.set_dispatch_diagnostics(true);
    assert(scheduler.register_thread(primary));
    assert(scheduler.register_thread(peer));
    const XnuThreadId sibling { 3, 0 };
    assert(scheduler.register_thread(sibling));
    const auto& record = scheduler.threads_.at(peer);
    const auto age = record.runnable_enqueue_sequence;
    const auto generation = record.runnable_generation;
    const auto since = record.enqueued_at;
    const auto now = JitLanePolicy::Clock::now();
    const auto deadline = now + 2ms;
    JitLanePolicy policy { DeviceTimePolicy::HostMappedInteractive };
    assert(policy.width(2, true, now, deadline) == 2);
    struct Reservation { XnuScheduledSlice scheduled; };
    std::vector<Reservation> batch;
    batch.push_back({ scheduler.reserve_slice(0, primary).value() });
    batch.push_back({ scheduler.reserve_slice(1, peer).value() });
    const auto before = scheduler.info(peer).value();
    assert(before.state == XnuThreadState::Running);
    GuestExecutionPolicy execution(16ms);
    GuestExecutionBudgetRequest plan { };
    plan.thread = peer;
    plan.now = now;
    const auto turn = execution.plan_budget(scheduler, plan);
    execution.commit_budget(peer, turn);
    plan.background_throttled = true;
    assert(execution.plan_budget(scheduler, plan).deadline < turn.deadline);
    policy.finalize_batch(scheduler, batch, true, true, now + 501us, deadline);
    assert(batch.size() == 1 && batch.front().scheduled.thread == primary);
    plan.background_throttled = false;
    assert(execution.plan_budget(scheduler, plan).deadline == turn.deadline);
    assert(scheduler.info(primary)->state == XnuThreadState::Running);
    const auto after = scheduler.info(peer).value();
    assert(after.state == XnuThreadState::Runnable && after.cpu_usage == before.cpu_usage &&
        after.scheduling_usage == before.scheduling_usage &&
        after.remaining_quantum == before.remaining_quantum);
    assert(record.runnable_enqueue_sequence == age && record.runnable_generation == generation &&
        record.enqueued_at == since && !record.front_continuation);
    assert(scheduler.peek_next_for_processor(1) == peer);
    assert(scheduler.activate_reserved_slice(batch.front().scheduled));
    assert(scheduler.complete_slice(primary, 1, XnuSliceCompletion::HostCooperate));
    assert(scheduler.peek_next_for_processor(0) == peer);
    assert(scheduler.choose_next(1, peer)->tick_budget == batch.front().scheduled.tick_budget);
    assert(scheduler.complete_slice(peer, 1, XnuSliceCompletion::HostCooperate));
    assert(scheduler.info(peer)->remaining_quantum == before.remaining_quantum - 1);

    // Cancelling a peer reserved behind an older same-priority head must
    // restore its original FIFO order without promoting it to front_continuation.
    {
        const XnuThreadId older { 10, 0 }, middle { 11, 0 }, newer { 12, 0 };
        XnuScheduler fifo(1000, 10000, 2);
        assert(fifo.register_thread(older));
        assert(fifo.register_thread(middle));
        assert(fifo.register_thread(newer));
        const auto skipped = fifo.reserve_slice(1, middle).value();
        assert(!skipped.front_continuation);
        assert(fifo.cancel_reserved_slice(skipped));
        assert(!fifo.threads_.at(middle).front_continuation);
        assert(fifo.peek_next_for_processor(0) == older);
        assert(fifo.choose_next(0)->thread == older);
        assert(fifo.choose_next(0)->thread == middle);
        assert(fifo.choose_next(0)->thread == newer);
    }
}

static void lane_policy()
{
    using namespace runtime_detail;
    using namespace std::chrono_literals;
    using Clock = JitLanePolicy::Clock;
    const auto now = Clock::now();
    const auto later = now + 1s;
    JitLanePolicy policy { DeviceTimePolicy::HostMappedInteractive };
    JitActivity boot { .submitted_frame = true };
    assert(boot.prioritize_display() && !boot.throttle());
    assert(policy.width(4, boot.bounded_interaction(), now, later) == 4);
    assert(policy.width(4, false, now, now + 999us) == 1);
    boot.display_callback = true;
    assert(!boot.throttle() && boot.bounded_interaction());
    boot.recent_input = true;
    assert(boot.throttle() && policy.width(4, boot.bounded_interaction(), now, later) == 2);
    assert(policy.width(1, true, now, later) == 1);
    assert(policy.width(4, true, now, now + 1499us) == 1);
    const JitLaneRole background { DarwinProcessRole::NonUi };
    assert(policy.admit_peer(false, true, false, background, true));
    assert(!policy.admit_peer(true, true, false, background, false));
    for (auto peer : { JitLaneRole { DarwinProcessRole::FocalUi },
             JitLaneRole { DarwinProcessRole::Ui }, JitLaneRole { .scanout = true },
             JitLaneRole { .foreground = true }, JitLaneRole { .input = true },
             JitLaneRole { .callback = true }, JitLaneRole { .provider = true } }) {
        assert(policy.admit_peer(true, true, false, peer, false));
        assert(!policy.admit_peer(true, false, false, peer, false));
        assert(!policy.admit_peer(true, true, true, peer, false));
        assert(!policy.admit_peer(true, true, false, peer, true));
    }
    policy.observe(now, now + 601us);
    policy.observe(now + 1ms, now + 1600us); // On time resets the streak.
    policy.observe(now + 2ms, now + 3ms);
    assert(policy.width(4, true, now + 3ms, later) == 2);
    policy.observe(now + 3ms, now + 4ms);
    assert(policy.width(4, true, now + 5ms, later) == 1);
    assert(policy.width(4, false, now + 5ms, later) == 4);
    assert(policy.width(4, true, now + 54ms, later) == 2);
    assert(policy.pairs == 4 && policy.late_pairs == 3 && policy.backoffs == 1);
}

static void poll_publication()
{
    auto dirty = std::make_shared<EventPollGate::DirtySet>();
    auto signal = std::make_shared<EventPollGate::Signal>(dirty);
    EventPollGate gate;
    gate.attach(signal);
    gate.reindex(0);
    runtime_detail::JitEventPollIndex index;
    index.begin(*dirty, true, false, false, false, false, false, false);
    gate.begin();
    gate.invalidate(); // after the scheduler drain, before narrowing interest
    gate.publish(10, EventPollGate::no_probe, 0);
    assert(gate.due(0, 0) && gate.interested(EventPollGate::Io));
    index.record(0, gate);
    index.begin(*dirty, false, false, false, false, false, false, false);
    assert(index.next() == 0 && index.selections.dirty == 1 && !index.selections.self_rearm);
    gate.begin();
    gate.publish(10, EventPollGate::no_probe, EventPollGate::Mach);
    index.record(0, gate);
    index.begin(*dirty, false, true, false, false, false, false, false);
    assert(index.next() == EventPollGate::DirtySet::capacity);
    index.begin(*dirty, false, false, false, false, false, false, false, false, true);
    assert(index.next() == 0 && index.selections.epoch == 1);
    index.begin(*dirty, false, false, false, false, false, false, false);
    signal->notify(); // a producer that races the drain survives for the next pass
    index.include_deadlines([&](auto) { return gate.due(10, 0); });
    assert(index.next() == 0 && index.selections.deadline == 1);
    index.begin(*dirty, false, false, false, false, false, false, false);
    assert(index.next() == 0 && index.selections.dirty == 2);
    for (const auto reason : { EventDelivery::AdvancedReparked, EventDelivery::NegativeCached,
             EventDelivery::TopologyChanged, EventDelivery::ProducerRace, EventDelivery::CompletedRunnable }) {
        gate.invalidate();
        index.record(0, gate, { reason, reason });
        index.begin(*dirty, false, false, false, false, false, false, false);
        assert(index.next() == 0);
    }
    assert(index.rearms.repark == 1 && index.rearms.negative == 1 &&
        index.rearms.topology == 1 && index.rearms.race == 1 && index.rearms.other == 1);
    assert(index.selections.self_rearm == 5);
}

static void frame_continuity()
{
    using namespace std::chrono_literals;
    using Snapshot = CompatibilityKernel::DisplayVSyncSchedulingSnapshot;
    const auto now = std::chrono::steady_clock::now();
    const Snapshot::Inflight frame { 1, 9, 3, 10, 101, 1, now };
    Snapshot display;
    display.inflight.push_back(frame);
    runtime_detail::JitFrameContinuation owner;
    owner.park(display, 1, { 17, {} }, now + 5ms);
    owner.delivered(1, { 17, {} }, EventDelivery::AdvancedReparked, { 18, {} });
    assert(!owner.preferred() && owner.waiting(1));
    owner.delivered(1, { 18, {} }, EventDelivery::CompletedRunnable, {});
    // Another connection can become first without hiding or renewing ours.
    display.inflight.insert(display.inflight.begin(), { 0, 2, 4, 11, 102, 1, now + 60ms });
    assert(owner.observe(display, now + 60ms) == 0 && owner.preferred() == 1);
    owner.park(display, 1, { 19, {} }, now + 90ms);
    owner.delivered(1, { 19, {} }, EventDelivery::CompletedRunnable, {});
    assert(owner.observe(display, now + 100ms) == 0 && !owner.preferred());
    display.inflight.erase(display.inflight.begin());
    owner.park(display, 1, { 20, {} }, now + 101ms);
    assert(!owner.waiting(1) && !owner.observe(display, now + 101ms));
    display.inflight.front() = { 1, 10, 3, 10, 101, 1, now + 102ms };
    owner.park(display, 1, { 20, {} }, now + 102ms);
    owner.delivered(1, { 21, {} }, EventDelivery::CompletedRunnable, {});
    assert(!owner.waiting(1) && !owner.preferred());
    owner.park(display, 1, { 21, {} }, now + 102ms);
    owner.delivered(1, { 21, {} }, EventDelivery::CompletedRunnable, {});
    assert(owner.preferred() == 1 && owner.resumed(1));
    runtime_detail::JitFrameYield yield;
    const XnuThreadId issuer { 2, 1 };
    yield.record(issuer, display);
    display.inflight.push_back(frame);
    yield.observe(display);
    yield.executed({ 1, 0 }, 0);
    yield.executed(issuer, 1);
    assert(yield.issuer() == issuer);
    display.inflight.pop_back(); // Unrelated submission.
    yield.observe(display);
    assert(yield.issuer() == issuer);
    yield.executed({ 1, 0 }, 1);
    assert(!yield.issuer());
    yield.record(issuer, display);
    display.inflight.clear(); // SwapEnd
    yield.observe(display);
    owner.observe(display, now + 103ms);
    assert(!yield.issuer() && !owner.preferred());

    const XnuThreadId head { 1, 0 }, callback { 2, 1 }, server { 3, 0 };
    XnuScheduler scheduler;
    assert(scheduler.register_thread(head));
    assert(scheduler.register_thread(callback));
    assert(scheduler.register_thread(server));
    GuestDispatchObservation observation { };
    observation.now = now;
    observation.boost_ui = true;
    observation.frame_continuation_thread = callback;
    GuestDispatchPolicy policy;
    for (int turn = 0; turn < 3; ++turn)
        assert(policy.decide(scheduler, observation).preferred_thread == callback);
    const auto debt = policy.decide(scheduler, observation);
    assert(debt.reason == GuestDispatchReason::Ordinary);
    policy.observe_execution(0, head, 1);
    observation.ipc_dependency_thread = server;
    assert(policy.decide(scheduler, observation).preferred_thread == server);
    observation.frame_dependency_thread = callback;
    assert(policy.decide(scheduler, observation).preferred_thread == server);
    observation.frame_dependency_thread.reset();
    observation.ipc_dependency_thread.reset();
    observation.realtime_yielded_thread = callback;
    assert(policy.decide(scheduler, observation).preferred_thread != callback);
    observation.frame_preference_thread = callback;
    observation.input_target_thread = callback;
    assert(policy.decide(scheduler, observation, callback).preferred_thread != callback);
    observation.input_target_thread.reset();
    observation.frame_preference_thread.reset();
    observation.realtime_yielded_thread.reset();
    XnuScheduler priority;
    assert(priority.register_thread(head, xnu::scheduler::default_base_priority + 1));
    assert(priority.register_thread(callback));
    assert(policy.decide(priority, observation).preferred_thread != callback);

    XnuScheduler bound(1000, 10000, 2);
    assert(bound.register_thread(head) && bound.bind_thread(head, 1));
    assert(bound.register_thread(callback) && bound.bind_thread(callback, 1));
    GuestDispatchPolicy bound_policy;
    for (int turn = 0; turn < 3; ++turn)
        assert(bound_policy.decide(bound, observation).preferred_thread == callback);
    assert(bound_policy.decide(bound, observation).preferred_thread == head);

    // Alternating bound hints must not split the same global head's debt
    // across CPUs, nor charge it twice when both see the same queue.
    {
        XnuScheduler global(1000, 10000, 2);
        assert(global.register_thread(head, xnu::scheduler::default_base_priority + 1));
        assert(global.register_thread(callback) && global.bind_thread(callback, 1));
        assert(global.register_thread(server) && global.bind_thread(server, 0));
        assert(global.peek_next_for_processor(0) == head && global.peek_next_for_processor(1) == head);
        GuestDispatchPolicy alternating;
        GuestDispatchObservation hint { };
        hint.now = now;
        for (const auto target : { callback, server, callback }) {
            hint.frame_preference_thread = target;
            assert(alternating.decide(global, hint).preferred_thread == target);
        }
        hint.frame_preference_thread = server;
        assert(alternating.decide(global, hint).preferred_thread == head);
        alternating.observe_execution(1, head, 1);
        assert(alternating.decide(global, hint).preferred_thread == server);
    }

    // One admitted lane. The persistent CPU-1 callback is its own queue
    // head, but CPU 0 must still receive service within the bypass budget.
    XnuScheduler split(1000, 10000, 2);
    assert(split.register_thread(head, xnu::scheduler::default_base_priority + 1));
    assert(split.bind_thread(head, 0));
    assert(split.register_thread(callback) && split.bind_thread(callback, 1));
    GuestDispatchPolicy serial;
    observation.realtime_inflight = true;
    observation.realtime_inflight_thread = callback;
    observation.active_process = callback.process;
    unsigned skipped = 0, served = 0;
    for (int turn = 0; turn < 32; ++turn) {
        const auto hint = serial.decide(split, observation).preferred_thread;
        const auto processor = hint ? split.info(*hint)->bound_processor.value() : 0U;
        const auto slice = split.reserve_slice(processor, hint).value();
        assert(split.activate_reserved_slice(slice));
        serial.observe_execution(processor, slice.thread, 1);
        if (slice.thread == head) {
            ++served;
            skipped = 0;
        } else {
            assert(slice.thread == callback && ++skipped <= 3);
        }
        assert(split.complete_slice(slice.thread, 1, XnuSliceCompletion::HostCooperate));
    }
    assert(served >= 8 && served < 32);
}

// Exhaust all order-preserving interleavings of a serial poll, a split
// invalidate and an independent first-subscription producer. Model the
// individual gate stores as well as the CAS and the dirty-word exchange.
static void publication_interleavings()
{
    struct Model {
        int poll { }, invalidator { }, producer { };
        bool dirty { true }, immediate { }, all { true }, subscribed { };
        bool observed { }, ready { }, raced { }, retry { }, recorded { }, selected { };
    };
    for (const auto outcome : { EventDelivery::AdvancedReparked, EventDelivery::NegativeCached }) {
        unsigned schedules = 0;
        const auto visit = [&](auto&& self, Model state) -> void {
            if (state.poll == 8 && state.invalidator == 3 && state.producer == 2) {
                ++schedules;
                // Neither a narrowed interest nor recording a fresh deadline
                // may acknowledge an invalidation after begin().
                const bool pending = state.selected || state.dirty;
                assert(!state.raced || (state.immediate && state.all && pending));
                assert(state.observed || pending);
                assert(!state.recorded || pending);
                return;
            }
            if (state.poll < 8) {
                auto next = state;
                switch (next.poll++) {
                case 0: next.dirty = false; break; // exchange before service
                case 1: next.immediate = false; break; // begin
                case 2: next.observed = next.ready; break;
                case 3:
                    next.subscribed = true;
                    // A retired command is rechecked under the registration
                    // protocol. A negative I/O observation uses the earlier
                    // generation and rejects a newer object stamp.
                    if (outcome == EventDelivery::AdvancedReparked)
                        next.observed |= next.ready;
                    else
                        next.retry = next.ready && !next.observed;
                    break;
                case 4: next.all = false; break;
                case 5:
                    if (next.retry)
                        next.immediate = next.dirty = true;
                    if (next.immediate) // CAS failed, restore all interests
                        next.all = true;
                    break;
                case 6: next.recorded = next.retry; break;
                case 7: // The next pass either selects it or leaves a later edge intact.
                    next.selected = next.dirty;
                    next.dirty = false;
                    break;
                }
                self(self, next);
            }
            if (state.invalidator < 3) {
                auto next = state;
                switch (next.invalidator++) {
                case 0:
                    next.raced = next.poll >= 2;
                    next.immediate = true;
                    break;
                case 1: next.all = true; break;
                case 2: next.dirty = true; break;
                }
                self(self, next);
            }
            if (state.producer < 2) {
                auto next = state;
                if (next.producer++ == 0)
                    next.ready = true;
                else if (next.subscribed)
                    next.dirty = true;
                self(self, next);
            }
        };
        visit(visit, Model { });
        assert(schedules == 12870); // 13! / (8! 3! 2!)
    }
}

static void exclusive_migration()
{
    auto memory = std::make_unique<AddressSpace>();
    auto other = std::make_unique<AddressSpace>();
    constexpr std::uint32_t code = 0x1000, data = 0x2000;
    for (auto* vm : { memory.get(), other.get() }) {
        vm->map(code, AddressSpace::page_size, MemoryPermission::Read |
            MemoryPermission::Write | MemoryPermission::Execute);
        vm->map(data, AddressSpace::page_size, MemoryPermission::Read | MemoryPermission::Write);
        assert(vm->write32(code, 0xe1901f9f));     // LDREX r1, [r0]
        assert(vm->write32(code + 4, 0xe1802f93)); // STREX r2, r3, [r0]
        assert(vm->write32(code + 8, 0xe1a00000)); // MOV r0, r0
    }
    CpuCluster first(2, *memory), second(1, *other);
    GuestExecutionCoordinator coordinator(2);
    auto& a = first.cpu(0);
    auto& b = second.cpu(0);
    const auto step = [&](Cpu& cpu, unsigned pc, unsigned processor,
                          unsigned slot = 0, unsigned channel = 0) {
        cpu.set_cpsr(0x10);
        cpu.registers()[0] = data;
        cpu.registers()[3] = 42;
        cpu.registers()[15] = pc;
        GuestExecutionRequest request { };
        request.cpu = &cpu;
        request.execution_slot = slot;
        request.host_channel = channel;
        request.scheduled_processor = processor;
        request.single_step = true;
        std::array batch { &request };
        coordinator.run(batch);
        assert(!request.error && !request.result.fault && cpu.registers()[15] == pc + 4);
    };
    step(a, code, 0);
    step(a, code + 4, 0, 0, 1); // Carrier alone can change.
    assert(a.registers()[2] == 0 && memory->read32(data) == 42);
    step(a, code, 0);
    GuestExecutionRequest cancelled { };
    cancelled.cpu = &b;
    cancelled.scheduled_processor = 0;
    cancelled.absolute_deadline = std::chrono::steady_clock::now();
    std::array skipped { &cancelled };
    coordinator.run(skipped);
    assert(cancelled.skipped_before_entry);
    step(a, code + 4, 0);
    assert(a.registers()[2] == 0); // No actual switch, so the reservation survives.
    step(a, code, 0);
    step(b, code + 8, 0);
    step(a, code + 4, 0);
    assert(a.registers()[2] == 1);
    step(a, code, 0);
    step(a, code + 4, 1);
    assert(a.registers()[2] == 1);
    step(a, code, 1);
    step(a, code + 8, 1, 1);
    step(a, code + 4, 1);
    assert(a.registers()[2] == 1);
    step(a, code, 1);
    step(first.cpu(1), code + 8, 0);
    step(a, code + 4, 1);
    assert(a.registers()[2] == 1);
    step(a, code, 0);
    a.reset();
    step(a, code + 4, 0);
    assert(a.registers()[2] == 1);

    GuestExecutionRequest left { }, right { };
    left.cpu = &a;
    right.cpu = &first.cpu(1);
    left.host_channel = 0;
    right.host_channel = 1;
    std::array batch { &left, &right };
    try {
        coordinator.run(batch);
        assert(false);
    } catch (const std::invalid_argument&) { }
    step(a, code, 0); // Failed validation published neither lane.
    step(a, code + 4, 0);
    assert(a.registers()[2] == 0);

    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    left.single_step = right.single_step = true;
    right.cpu = &b;
    a.registers()[15] = b.registers()[15] = code + 8;
    left.yield_peers_on_completion = true;
    right.host_slice_budget = 10s;
    right.absolute_deadline = Clock::now() + 5s;
    // Delay worker entry until the control owner's post-execution sample.
    // No SVC, timeout or wall-clock scheduling assumption triggers this yield.
    std::latch done(1);
    const auto control = std::this_thread::get_id();
    unsigned samples = 0;
    std::atomic_uint64_t cpu_time { 0 };
    GuestExecutionCoordinator delayed(2, [&] {
        if (std::this_thread::get_id() != control)
            done.wait();
        else if (++samples == 2)
            done.count_down();
        return cpu_time.fetch_add(1000);
    });
    delayed.run_with_control_lane(batch);
    assert(!left.error && !left.result.svc && a.registers()[15] == code + 12);
    assert(left.completed_at != Clock::time_point{} && right.commit_signal &&
        right.commit_signal->generation() != right.commit_generation);
    assert(!right.error && right.result.host_yielded && !right.result.ticks_consumed &&
        b.registers()[15] == code + 8);
    assert(!left.skipped_before_entry && left.cpu_time_ns > 0);
    assert(right.skipped_before_entry && right.cpu_time_ns == 0);
    // Run the session's ordered entry accounting on the actual skipped result.
    // Neither a fresh host turn nor an empty recovery or density sample is due.
    XnuScheduler scheduler;
    GuestExecutionPolicy execution(16ms);
    GuestParallelismPolicy parallelism(1'000'000'000, 2);
    GuestDispatchPolicy dispatch;
    runtime_detail::JitSliceAccounting accounting { scheduler, execution, parallelism, dispatch };
    const XnuThreadId peer { 2, 0 };
    assert(scheduler.register_thread(peer));
    parallelism.observe(peer, 1, 1, 1, false);
    const auto before = scheduler.info(peer).value();
    const auto age = scheduler.threads_.at(peer).runnable_enqueue_sequence;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const auto scheduled = scheduler.reserve_slice(0, peer).value();
        GuestExecutionBudgetRequest plan { };
        plan.thread = peer;
        const auto budget = execution.plan_budget(scheduler, plan);
        assert(budget.new_turn);
        accounting.resolve(scheduled, right, true);
        assert(!accounting.commit_entry(scheduled, right, budget, 2));
        assert(scheduler.threads_.at(peer).runnable_enqueue_sequence == age);
        const auto after = scheduler.info(peer).value();
        assert(after.state == XnuThreadState::Runnable &&
            after.remaining_quantum == before.remaining_quantum &&
            after.cpu_usage == before.cpu_usage && after.scheduling_usage == before.scheduling_usage);
        assert(!execution.needs_progress_step(peer) && !execution.histories_.contains(peer));
    }
    parallelism.observe(peer, 1, 1, 1, false);
    assert(parallelism.should_serialize(peer)); // Skips did not dilute the first sample.
    std::array singleton { &right };
    const auto serial = scheduler.reserve_slice(0, peer).value();
    right.on_serial_entry = [&] { accounting.activate(serial); };
    right.absolute_deadline = Clock::now() - 1us;
    delayed.run(singleton);
    assert(right.skipped_before_entry && right.cpu_time_ns == 0);
    assert(!right.error && right.result.host_yielded && !right.result.host_execution_ns &&
        !right.result.ticks_consumed && b.registers()[15] == code + 8);
    accounting.resolve(serial, right, false);
    const auto retry = scheduler.reserve_slice(0, peer).value();
    right.on_serial_entry = [&] { accounting.activate(retry); };
    right.host_deadline = Clock::time_point::max();
    right.absolute_deadline = Clock::now() + 5s;
    coordinator.run(singleton);
    assert(!right.skipped_before_entry);
    assert(!right.error && right.host_slice_budget <= 5s && b.registers()[15] == code + 12);

    accounting.resolve(retry, right, false);
    assert(!scheduler.cancel_reserved_slice(retry));
    assert(scheduler.complete_slice(peer, 1, XnuSliceCompletion::HostCooperate));
    right.on_serial_entry = {};

    // Deferred traps stay in scheduler order even with reversed carriers.
    left.yield_peers_on_completion = false;
    right.absolute_deadline.reset();
    left.host_channel = 1;
    right.host_channel = 0;
    a.set_svc_dispatch_mode(SvcDispatchMode::Deferred);
    b.set_svc_dispatch_mode(SvcDispatchMode::Deferred);
    assert(memory->write32(code + 12, 0xef000001));
    assert(other->write32(code + 12, 0xef000002));
    coordinator.run(batch);
    assert(!left.error && !right.error);
    assert(batch[0]->result.svc == 1 && batch[1]->result.svc == 2);

    // Start the peer only after the primary trap. Even an expired host
    // deadline and a pending host completion cannot shorten a tick-only run.
    using runtime_detail::JitLanePolicy;
    JitLanePolicy bounded { DeviceTimePolicy::DeterministicExecution };
    const auto now = Clock::now();
    bounded.observe(now, now + 1ms);
    bounded.observe(now, now + 1ms);
    assert(!bounded.pairs && !bounded.backoffs);
    assert(bounded.width(4, true, now, now - 1ms) == 2);
    assert(bounded.width(4, false, now, now - 1ms) == 4);
    struct Lane { GuestExecutionRequest execution; };
    std::array<Lane, 2> lanes { };
    auto& primary = lanes.front().execution;
    auto& peer_run = lanes.back().execution;
    primary.cpu = &a;
    peer_run.cpu = &b;
    peer_run.host_channel = 1;
    primary.tick_budget = peer_run.tick_budget = 100;
    primary.host_deadline = peer_run.host_deadline = now - 1ms;
    bounded.configure_execution(lanes, true, now);
    assert(primary.tick_budget_only && peer_run.tick_budget_only);
    assert(!primary.yield_peers_on_completion && !peer_run.absolute_deadline);
    a.registers()[15] = code + 12;
    b.registers()[15] = code + 8;
    std::latch trapped(1);
    unsigned control_samples = 0;
    GuestExecutionCoordinator deterministic(2, [&] {
        if (std::this_thread::get_id() != control)
            trapped.wait();
        else if (++control_samples == 2)
            trapped.count_down();
        return cpu_time.fetch_add(1000);
    });
    deterministic.arm_host_completions(true);
    deterministic.notify_host_completion();
    std::array requests { &primary, &peer_run };
    deterministic.run_with_control_lane(requests);
    assert(!primary.error && !peer_run.error && primary.result.svc == 1 && peer_run.result.svc == 2);
    assert(!peer_run.skipped_before_entry && !peer_run.result.host_yielded &&
        peer_run.result.ticks_consumed > primary.result.ticks_consumed);
    assert(primary.commit_signal->generation() == primary.commit_generation);

    std::array<Lane, 2> live { };
    live.back().execution.host_slice_budget = 1ms;
    JitLanePolicy { DeviceTimePolicy::HostMappedInteractive }.configure_execution(live, true, now);
    assert(live.front().execution.yield_peers_on_completion &&
        live.back().execution.absolute_deadline == now + JitLanePolicy::peer_budget);
}

// Two independent program backends exercise the real priority queue. Hold
// the lower-priority command at entry so the higher ticket can be consumed.
struct PollRenderer final : GlesProgramRenderer {
    static inline std::latch entered { 1 }, release { 1 };
    std::optional<Limits> limits() override { return {}; }
    LinkResult link(std::uint32_t, std::string_view, std::string_view,
        const std::map<std::string, std::uint32_t, std::less<>>&) override { return {}; }
    bool erase(std::uint32_t program) override
    {
        if (program == 1) {
            entered.count_down();
            release.wait();
        }
        return true;
    }
    bool contains(std::uint32_t) const override { return false; }
    std::optional<std::array<std::int32_t, 3>> precision(
        std::uint32_t, std::uint32_t) override { return {}; }
    bool readback(DisplayFrame&, GlesRenderTargetKey) override { return false; }
    void discard_target(GlesRenderTargetKey) override { }
    std::string_view name() const override { return "poll"; }
    bool draw(const DisplayFrame&, GlesRenderTargetKey, const GlesProgramDraw&,
        std::uint32_t, const GlesRasterState&) override { return false; }
};

static void display_ownership(CompatibilityKernel& kernel)
{
    using namespace std::chrono_literals;
    auto& state = *kernel.shared_state_;
    const auto pid = kernel.process_.pid;
    state.task_thread_port_objects.set(pid, 0, state.allocate_mach_object());
    state.task_thread_port_objects.set(pid, 1, state.allocate_mach_object());
    auto& registrations = state.iokit_display_vsync;
    const auto begin = [&](std::uint32_t connection, std::uint32_t slot) {
        auto& registration = registrations[connection];
        registration.enabled = true;
        registration.owner_pid = pid;
        registration.registration_generation = connection;
        registration.async_reference[iokit_abi::display_vsync::async_refcon_index] = connection;
        ++registration.sequence;
        state.observe_display_vsync_callback_locked(pid, connection, slot);
    };
    begin(2, 1);
    const auto start = registrations.at(2).callback_started;
    begin(1, 0);
    runtime_detail::JitFrameContinuation owner;
    auto snapshot = kernel.display_vsync_scheduling_snapshot();
    assert(snapshot.inflight.size() == 2);
    owner.park(snapshot, 1, { 1, {} }, start);
    owner.delivered(1, { 1, {} }, EventDelivery::CompletedRunnable, {});
    assert(owner.preferred() == 1);
    state.observe_display_vsync_swap_end_locked(pid, 1);
    snapshot = kernel.display_vsync_scheduling_snapshot();
    assert(snapshot.inflight.size() == 1 && snapshot.inflight.front().started == start);
    assert(!owner.observe(snapshot, start + 100ms) && !owner.preferred());
    begin(1, 0);
    begin(2, 1);
    state.task_thread_port_objects.set(pid, 1, state.allocate_mach_object());
    assert(kernel.display_vsync_scheduling_snapshot().inflight.size() == 1);
    begin(2, 1);
    kernel.retire_thread_continuations(1);
    assert(!registrations.at(2).last_callback_processor);
    state.task_thread_port_objects.set(pid, 1, state.allocate_mach_object());
    state.observe_display_vsync_callback_locked(pid, 2, 1); // stale replay
    state.observe_display_vsync_swap_end_locked(pid, 1);
    assert(kernel.display_vsync_scheduling_snapshot().inflight.empty());
    begin(2, 1);
    assert(kernel.display_vsync_scheduling_snapshot().inflight.size() == 1);
    ++state.process_kevent_states[pid].exec_generation;
    assert(kernel.display_vsync_scheduling_snapshot().inflight.empty());
    kernel.clear_display_observations();
    assert(!registrations.at(2).last_callback_processor);
    const auto pulse = ++registrations.at(2).sequence;
    state.observe_display_vsync_receive_locked(pid, 2, 2, pulse, 1);
    assert(kernel.display_vsync_scheduling_snapshot().dependency == 1);
    state.task_thread_port_objects.set(pid, 1, state.allocate_mach_object());
    assert(!kernel.display_vsync_scheduling_snapshot().dependency);
    registrations.clear();
    state.task_thread_port_objects.erase_slot(pid, 1);
}

int main()
{
    frame_continuity();
    publication_interleavings();
    lane_policy();
    poll_publication();
    exclusive_migration();
    dispatch_priority();
    frame_fairness();
    cancelled_peer_fairness();
    cancelled_peer_history();
    late_admission();
    Output output(std::cout);
    auto memory = std::make_unique<AddressSpace>();
    auto other_memory = std::make_unique<AddressSpace>();
    Dynarmic::ExclusiveMonitor monitor { 2 };
    Cpu cpu(0, *memory, monitor), sibling(1, *memory, monitor),
        other_cpu(1, *other_memory, monitor);
    const auto make_kernel = [&](AddressSpace& space) {
        return std::make_unique<CompatibilityKernel>(space, output,
            std::filesystem::path { }, DeviceModel::default_model(),
            std::nullopt, LockdownCapabilities { }, std::nullopt, nullptr);
    };
    {
        // Thread retirement also redrives the owning process's workqueue.
        auto display_memory = std::make_unique<AddressSpace>();
        display_ownership(*make_kernel(*display_memory));
    }
    auto kernel = make_kernel(*memory);
    auto other = make_kernel(*other_memory);
    auto& state = *kernel->shared_state_;
    other->shared_state_ = kernel->shared_state_;
    other->process_.pid = kernel->process_.pid + 1;
    auto dirty = std::make_shared<EventPollGate::DirtySet>();
    kernel->attach_event_poll_signal(dirty);
    kernel->set_event_poll_slot(0);
    const auto object = state.allocate_mach_object();
    assert(state.mach_port_objects.create(object));
    state.mach_semaphores[object].owner_pid = other->process_.pid;
    const auto thread = state.allocate_mach_object();
    assert(state.mach_port_objects.create(thread));
    state.task_thread_port_objects.set(kernel->process_.pid, 0, thread);
    const auto name = [&](CompatibilityKernel& owner, std::uint32_t port) {
        return state.mach_namespaces
            .copyout(owner.process_.pid, port,
                xnu::ipc::type_mask(xnu::ipc::Right::Send))
            .value();
    };
    const auto local = name(*kernel, object), remote = name(*other, object);
    runtime_detail::JitEventPollIndex index;
    std::vector<std::size_t> candidates;
    const auto poll = [&] {
        const auto publication = kernel->pending_event_poll_candidates(
            candidates, CompatibilityKernel::PollMode::Jit, false);
        if (candidates.empty())
            index.record(0, kernel->event_poll_gate(), publication);
    };
    const auto finish = [&] {
        assert(!candidates.empty());
        const auto outcome = kernel->finish_event_poll_delivery();
        index.record(0, kernel->event_poll_gate(), outcome);
        return outcome.outcome;
    };
    const auto deliver = [&](Cpu& target) {
        assert(candidates.size() == 1 && candidates.front() == target.processor_id());
        const auto outcome = kernel->deliver_pending_event(target);
        finish();
        return outcome == EventDelivery::CompletedRunnable;
    };
    const auto selected = [&](bool io_changed = false) {
        index.begin(*dirty, false, io_changed, false, false, false, false, false);
        index.include_deadlines([&](std::size_t) {
            return kernel->needs_event_poll(state.clock.now(), 0);
        });
        return index.next() == 0;
    };
    const auto park = [&](std::optional<std::uint64_t> timeout = { }) {
        kernel->wait_on_semaphore_object(
            cpu, object, { }, timeout, false, local);
        kernel->refresh_pending_event_processor_locked(0);
        assert(selected());
        poll();
        assert(candidates == std::vector<std::size_t> { 0 });
        assert(!deliver(cpu));
        assert(!selected());
        state.note_io_event_transition();
        assert(!selected(true));
    };
    const auto complete = [&](std::uint32_t expected) {
        assert(selected());
        poll();
        assert(candidates == std::vector<std::size_t> { 0 });
        cpu.registers()[0] = ~0U;
        assert(deliver(cpu));
        assert(cpu.registers()[0] == expected);
    };
    // Race a remote signal against subscription, before any prior object
    // subscription exists. Delay the scheduler callback and IO notification.
    kernel->wait_on_semaphore_object(cpu, object, { }, { }, false, local);
    kernel->refresh_pending_event_processor_locked(0);
    assert(selected()); // Drain the initial dirty bit before probing.
    poll();
    assert(candidates == std::vector<std::size_t>{0});
    assert(kernel->deliver_pending_event(cpu) == EventDelivery::NegativeCached);
    assert(!dirty->words[0].load());
    std::jthread racing_signal([&] {
        std::lock_guard lock { state.mach_mutex };
        assert(other->signal_semaphore_object_locked(
                   object, false, true, nullptr, nullptr) == 0);
    });
    racing_signal.join();
    finish();
    complete(darwin::mach::success);
    for (auto trap : { 33U, 34U, 35U }) {
        for (bool cross : { false, true }) {
            park();
            auto& sender = cross ? *other : *kernel;
            auto& source = cross ? other_cpu : sibling;
            source.registers()[0] = cross ? remote : local;
            source.registers()[1] =
                trap == 35U ? name(sender, thread) : xnu::ipc::null_name;
            sender.dispatch_mach_semaphore_trap(source, trap);
            assert(source.registers()[0] == 0);
            complete(darwin::mach::success);
        }
    }
    park();
    assert(kernel->interrupt_thread_wait(cpu, false));
    assert(cpu.registers()[0] == darwin::mach::aborted && selected());
    park(1000);
    kernel->advance_time_by(999);
    assert(!selected());
    kernel->advance_time_by(1);
    complete(darwin::mach::operation_timed_out);
    park();
    assert(kernel->abort_thread(cpu, true, false));
    assert(selected());
    park();
    {
        std::lock_guard lock { state.mach_mutex };
        mach_support::terminate_exited_semaphores_locked(
            state, other->process_.pid);
    }
    complete(darwin::mach::terminated);

    // Explicit destruction uses the same receive-object invalidation as
    // task exit, without any scheduler wake or generic I/O transition.
    const auto destroyed = state.allocate_mach_object();
    assert(state.mach_port_objects.create(destroyed));
    state.mach_semaphores[destroyed].owner_pid = other->process_.pid;
    kernel->wait_on_semaphore_object(cpu, destroyed, {}, {}, false, name(*kernel, destroyed));
    kernel->refresh_pending_event_processor_locked(0);
    assert(selected());
    poll();
    assert(!deliver(cpu));
    assert(!selected(true));
    {
        std::lock_guard lock { state.mach_mutex };
        for (const auto& waiter : state.mach_semaphores.at(destroyed).waiters)
            state.semaphore_terminations.insert(waiter);
        mach_support::terminate_receive_object_locked(state, destroyed);
    }
    complete(darwin::mach::terminated);

    constexpr auto address = AddressSpace::page_size;
    memory->map(address, address, MemoryPermission::Read | MemoryPermission::Write);
    const auto mapping = memory->share_mapping(address, address);
    assert(mapping && other_memory->map_shared_mapping(address, *mapping,
        AddressSpace::PageMappingMode::Shared, VmInheritance::Share));
    const auto mutex_args = [&](Cpu& target, bool shared) {
        target.registers().fill(0);
        target.registers()[0] = address;
        target.registers()[1] = DarwinPsynchRuntime::generation_increment;
        target.registers()[5] = shared ? DarwinPsynchRuntime::process_shared_flag : 0;
    };
    const auto park_mutex = [&](bool shared, bool timed = false) {
        mutex_args(cpu, shared);
        kernel->dispatch_bsd_psynch(cpu, 301); // psynch_mutexwait
        auto& wait = kernel->pending_psynch_waits_.at(0);
        assert(wait.process_shared == shared);
        if (timed) wait.deadline = state.clock.now() + 1000;
        kernel->refresh_pending_event_processor_locked(0);
        assert(selected());
        poll();
        assert(!deliver(cpu));
        assert(!selected());
        assert(selected(true) == shared);
    };
    for (bool shared : {false, true}) {
        park_mutex(shared);
        auto& source = shared ? other_cpu : sibling;
        mutex_args(source, shared);
        (shared ? other : kernel)->dispatch_bsd_psynch(source, 302); // psynch_mutexdrop
        assert(selected(shared));
        poll();
        assert(candidates == std::vector<std::size_t>{0});
        assert(deliver(cpu));
        assert(kernel->pending_psynch_waits_.empty());
    }
    park_mutex(false, true);
    kernel->advance_time_by(999);
    assert(!selected(true));
    kernel->advance_time_by(1);
    complete(60); // ETIMEDOUT
    park_mutex(false);
    assert(kernel->interrupt_thread_wait(cpu, false) && selected());
    assert(kernel->pending_psynch_waits_.empty());

    auto& queue = kernel->kqueues_[darwin::kqueue::workqueue_descriptor];
    queue.emplace_back().filter = darwin::kqueue::filter_user;
    kernel->note_local_io_event_transition_locked(true);
    assert(selected());
    poll();
    assert(kernel->workqueue_mach_poll_cache_ && kernel->workqueue_timer_snapshot_);
    const auto observed = kernel->workqueue_mach_poll_cache_->local_generation;
    const auto scoped = kernel->workqueue_mach_poll_cache_->scoped_generation;
    kernel->note_local_io_event_transition_locked();
    assert(selected());
    poll();
    assert(kernel->workqueue_mach_poll_cache_->local_generation == observed);
    assert(kernel->workqueue_mach_poll_cache_->scoped_generation == scoped);
    assert(kernel->workqueue_timer_snapshot_->generation == observed);
    assert(!selected(true));
    kernel->note_local_io_event_transition_locked(true);
    assert(selected());
    poll();
    assert(kernel->workqueue_mach_poll_cache_->local_generation != observed);
    kernel->note_workqueue_kevent_transition();
    assert(!kernel->workqueue_timer_snapshot_ && selected());
    kernel->kqueues_.erase(darwin::kqueue::workqueue_descriptor);
    poll();

    // Settle the first rejected probes, then exercise the scheduler's actual
    // selection path. None of these waits require periodic host polling.
    const auto settle = [&] {
        for (unsigned pass = 0; pass < 4 && selected(); ++pass) {
            poll();
            for (auto slot : candidates)
                assert(kernel->deliver_pending_event(slot ? sibling : cpu) != EventDelivery::CompletedRunnable);
            if (!candidates.empty())
                finish();
        }
        assert(!kernel->event_poll_gate().armed());
        for (unsigned pass = 0; pass < 100; ++pass)
            assert(!selected());
    };
    constexpr std::uint32_t fd = 42;
    const auto sem = std::make_shared<SemaphoreState>();
    kernel->wait_on_semaphore_object(cpu, 0, {}, {}, true, fd, {}, sem);
    kernel->refresh_pending_event_processor_locked(0);
    assert(kernel->pending_io_mach_observation_current_locked(
        0, state.mach_queue_generation_snapshot()));
    settle();
    // A global IPC transition during rejected delivery cannot erase a
    // semaphore observation with a known empty Mach dependency set.
    const auto before = kernel->sample_io_locked();
    const auto stamp = state.mach_queue_generation_snapshot();
    const auto aggregate = kernel->io_event_generation_snapshot_locked();
    state.mach_queue_generation.note_enqueue(thread);
    kernel->remember_pending_io_not_ready_locked(0, aggregate, stamp, before);
    assert(kernel->pending_io_poll_cache_.find(0));
    assert(!kernel->pending_io_poll_required_locked(0));
    assert(!selected(true));
    sibling.registers().fill(0);
    sibling.registers()[12] = 20; // getpid
    kernel->dispatch(sibling, 0x80);
    assert(sibling.registers()[0] == kernel->process_.pid && !selected());

    constexpr unsigned signo = 30; // SIGUSR1
    assert(memory->write32(address, 1U << (signo - 1)));
    sibling.registers()[0] = address;
    sibling.registers()[1] = address + 4;
    kernel->dispatch_bsd_signal_wait(sibling);
    kernel->refresh_pending_event_processor_locked(1);
    settle();
    assert(kernel->deliver_signal_to_thread(signo, 1, other->process_.pid, 0) == 0);
    assert(selected());
    poll();
    assert(std::find(candidates.begin(), candidates.end(), 1) != candidates.end());
    for (auto slot : candidates)
        assert((kernel->deliver_pending_event(slot ? sibling : cpu) ==
            EventDelivery::CompletedRunnable) == (slot == 1));
    finish();
    assert(memory->read32(address + 4) == signo);
    settle();
    other->posix_semaphore_descriptors_[fd] = sem;
    other_cpu.registers()[0] = fd;
    other->dispatch_bsd_posix_semaphore(other_cpu, darwin::syscall::posix_semaphore_post);
    assert(other_cpu.registers()[0] == 0);
    complete(0);

    const auto& locks = state.advisory_file_locks;
    const auto holder = locks->open(fd, -1);
    const auto contender = locks->open(fd, -1);
    assert(locks->try_acquire(*holder, bsd::AdvisoryLockKind::Exclusive));
    kernel->pending_flocks_[0] = { fd, bsd::AdvisoryLockKind::Shared, contender, 0 };
    kernel->refresh_pending_event_processor_locked(0);
    settle();
    locks->release(*holder);
    complete(0);
    locks->release(*contender);
    const bsd::RecordLockRange range { bsd::AdvisoryLockKind::Exclusive, 0, {} };
    const auto remote_owner = bsd::RecordLockOwner::process(other->process_.pid);
    assert(locks->try_set_record_lock(fd, remote_owner, range));
    kernel->pending_record_locks_[0] = { fd, fd, range, 0,
        bsd::RecordLockOwner::process(kernel->process_.pid), contender, {} };
    kernel->refresh_pending_event_processor_locked(0);
    settle();
    locks->release_process_record_locks(other->process_.pid);
    complete(0);
    locks->release_process_record_locks(kernel->process_.pid);

    // A parked page read has already subscribed this task to File. A sibling
    // submits a write whose copyin fails inline, without any worker wake.
    {
        auto read = std::make_shared<FilePageRead>();
        read->reliable_completion_wake_ = true;
        kernel->wait_for_file_page(cpu,
            { read, address, AddressSpace::page_size, MemoryPermission::Read });
        settle();
        assert(kernel->event_poll_gate().interested(EventPollGate::File));
        auto* file = std::tmpfile();
        assert(file);
        const int descriptor = ::dup(::fileno(file));
        assert(descriptor >= 0);
        assert(std::fclose(file) == 0);
        kernel->file_descriptors_[fd] = "/aio";
        kernel->regular_file_open_descriptions_[fd] = locks->open(fd, descriptor);
        kernel->file_status_flags_[fd] = darwin::open_flag::read_write;
        namespace aio = darwin::aio;
        for (unsigned i = 0; i < aio::control_block_size; i += sizeof(std::uint32_t))
            assert(memory->write32(address + i, 0));
        assert(memory->write32(address + aio::descriptor_offset, fd));
        assert(memory->write32(address + aio::buffer_offset, address + AddressSpace::page_size));
        assert(memory->write32(address + aio::byte_count_offset, 1));
        assert(memory->write32(address + aio::notification_offset, aio::notify_none));
        sibling.registers().fill(0);
        sibling.registers()[0] = address;
        sibling.registers()[12] = darwin::syscall::aio_write;
        kernel->dispatch(sibling, 0x80);
        assert(sibling.registers()[0] == 0);
        const auto operation = kernel->aio_completions_.at(address).operation;
        assert(!operation->request && !operation->committed &&
            state.file_io.completed(kernel->process_.pid) == operation);
        assert(selected());
        poll();
        assert(candidates.empty() && operation->committed &&
            operation->error == darwin::error::bad_address && state.file_io.empty());
        settle();
        assert(kernel->event_poll_gate().interested(EventPollGate::File));
        kernel->pending_file_page_faults_.erase(0);
        cpu.clear_halt();
        kernel->refresh_pending_event_processor_locked(0);
        kernel->aio_completions_.erase(address);
        assert(kernel->release_file_descriptor(fd));
        settle();
    }

    // A blocked sender and receiver share a destination. Granting space
    // wakes the sender, whose ordered commit enqueues the receiver's message.
    const auto dest = state.allocate_mach_object();
    assert(state.mach_port_objects.create(dest, kernel->process_.pid));
    const auto receiver = state.mach_namespaces.copyout(kernel->process_.pid,
        dest, xnu::ipc::type_mask(xnu::ipc::Right::Receive)).value();
    sibling.registers().fill(0);
    sibling.registers()[0] = address;
    sibling.registers()[1] = darwin::mach_message::option_receive;
    sibling.registers()[3] = 256;
    sibling.registers()[4] = receiver;
    sibling.registers()[12] = -31U; // mach_msg_trap, receive only
    kernel->begin_mach_receive(sibling, {});
    kernel->refresh_pending_event_processor_locked(1);
    assert(kernel->pending_mach_receives_.contains(1));
    // A property write can schedule an interrupt without a Mach enqueue or
    // any change to the parked receiver's wait topology.
    {
        auto& hid = kernel->hid_event_system_hle_;
        hid.consumer_process_ = kernel->process_.pid;
        hid.consumer_processor_ = 1;
        state.hid_event_queue.open({ hid.consumer_process_, hid.consumer_processor_, 0 });
        state.ambient_light_input.open(state.clock.now());
        assert(kernel->pending_mach_receives_.at(1).hid_callback_allowed);
        settle();
        assert(kernel->poll_interested_in_hid());
        KernelSharedState::IOKitService service;
        const auto configure = [&](std::string_view xml, auto direct) {
            const auto epoch = kernel->poll_epoch();
            {
                std::lock_guard lock { state.mach_mutex };
                const auto status = kernel_iokit::environment::set_hid_properties_locked(
                    state, service, std::as_bytes(std::span { xml }));
                if (status == iokit_abi::unsupported)
                    direct(); // Builds without the optional plist parser.
                else
                    assert(status == iokit_abi::success);
            }
            const auto updated = kernel->poll_epoch();
            assert(updated.hid != epoch.hid && updated.receivers == epoch.receivers);
            const auto epochs = index.selections.epoch;
            index.begin(*dirty, false, false, updated.hid != epoch.hid,
                false, false, false, false);
            assert(index.next() == 0 && index.selections.epoch == epochs + 1);
            poll();
        };
        configure("<dict><key>IOHIDALSContinuousMode</key><integer>1</integer></dict>",
            [&] { state.ambient_light_input.set_continuous(true, state.clock.now()); });
        assert(candidates == std::vector<std::size_t>{1});
        const auto sampled = state.clock.now();
        assert(state.ambient_light_input.sample(sampled, 100));
        finish(); // The sample was consumed outside candidate delivery.
        assert(selected());
        poll();
        assert(candidates.empty() && !selected());
        assert(!kernel->needs_event_poll(sampled + 1'000'000, 0));
        configure("<dict><key>ReportInterval</key><integer>1000</integer></dict>",
            [&] { state.ambient_light_input.set_report_interval(1000, sampled); });
        assert(candidates.empty() && !selected());
        assert(!kernel->needs_event_poll(sampled + 999'999, 0));
        assert(kernel->needs_event_poll(sampled + 1'000'000, 0));
        kernel->advance_time_by(1'000'000);
        assert(selected());
        poll();
        assert(candidates == std::vector<std::size_t>{1});
        assert(state.ambient_light_input.sample(state.clock.now(), 100));
        finish();
        hid.reset(kernel->process_.pid);
        settle();
    }
    KernelSharedState::MachMessage message;
    message.destination = dest;
    message.bytes.resize(darwin::mig_wire::message_header_size);
    mach_support::write_little_word(message.bytes, darwin::mig_wire::header_size_offset,
        darwin::mig_wire::message_header_size);
    const auto ticket = state.mach_send_waiters.wait(std::move(message),
        kernel->process_.pid, 0, dest, {});
    kernel->pending_mach_sends_.emplace(0, CompatibilityKernel::PendingMachSend {
        ticket, {}, {}, darwin::mig_wire::message_header_size });
    kernel->refresh_pending_event_processor_locked(0);
    settle();
    {
        std::lock_guard lock { state.mach_mutex };
        state.grant_mach_send_slots_locked(dest, 1);
    }
    assert(selected());
    poll();
    assert(!candidates.empty() && candidates.front() == 0);
    assert(kernel->deliver_pending_event(cpu) == EventDelivery::CompletedRunnable);
    finish();
    assert(selected());
    poll();
    assert(candidates == std::vector<std::size_t>{1});
    assert(deliver(sibling));
    assert(sibling.registers()[0] == darwin::mach::success);
    settle();

    // An empty Mach knote with no previous observation can resolve now.
    // A stale empty observation must not turn into a permanent retry either.
    auto& knote = kernel->kqueues_[fd].emplace_back();
    knote.ident = receiver;
    knote.filter = darwin::kqueue::filter_mach_port;
    knote.enabled = true;
    CompatibilityKernel::MachPollDependencies dependencies;
    assert(!kernel->kevent_mach_poll_required(fd, &dependencies));
    assert(dependencies.size() == 1 && dependencies.front().object == dest);
    state.mach_queue_generation.note_enqueue(dest);
    assert(!kernel->mach_kevent_observation_current(knote));
    assert(!kernel->kevent_mach_poll_required(fd, nullptr));
    assert(kernel->mach_kevent_observation_current(knote));
    kernel->kqueues_.erase(fd);

    using namespace std::chrono_literals;
    const auto await = [](auto ready) {
        const auto timeout = std::chrono::steady_clock::now() + 5s;
        while (!ready()) {
            assert(std::chrono::steady_clock::now() < timeout);
            std::this_thread::yield();
        }
    };
    std::latch release(1);
    const auto job = enqueue_gles_host_work(0, [&](DisplayFrame&) {
        release.wait();
        return true;
    });
    assert(job && kernel->userland_hle_.run_kernel_operation(cpu, kernel->process_.pid,
        "wait", [&](UserlandHleCall& call) {
            call.suspend_for_host([job] { return job->ready(); },
                [](UserlandHleCall& resumed) { resumed.set_return(42); });
        }));
    kernel->refresh_pending_event_processor_locked(0);
    settle();
    assert(kernel->event_poll_gate().interested(EventPollGate::Graphics));
    const auto graphics = kernel->poll_epoch().graphics;
    release.count_down();
    await([&] { return job->ready() && kernel->poll_epoch().graphics != graphics; });
    index.begin(*dirty, false, false, false, false, false, false, false, true);
    assert(index.next() == 0);
    poll();
    assert(candidates == std::vector<std::size_t>{0});
    assert(deliver(cpu) && cpu.registers()[0] == 42);
    settle();

    // An import may split its work with an immediately ready continuation.
    // Neither stage enqueues a graphics command to wake a sleeping lane.
    {
        XnuScheduler scheduler;
        const XnuThreadId issuer { kernel->process_.pid, 0 };
        assert(scheduler.register_thread(issuer));
        assert(scheduler.choose_next(0, issuer));
        GuestHostContinuation turn { *kernel, scheduler, issuer, false };
        UserlandHleCall call { kernel->userland_hle_, cpu, *memory, output, issuer.process, "split" };
        call.saved_arguments_ = cpu.registers();
        call.suspend_for_host([] { return true; }, [](UserlandHleCall& next) {
            next.suspend_for_host([] { return true; },
                [](UserlandHleCall& done) { done.set_return(43); });
        });
        assert(kernel->userland_hle_.finish_call(call));
        assert(kernel->thread_awaits_host(0));
        CpuRunResult result { };
        assert(turn.resume(cpu, result, std::chrono::steady_clock::now() + 1s));
        assert(cpu.registers()[0] == 43 && !kernel->thread_awaits_host(0));
        settle();
    }

    // One executing command and two later commands in the same FIFO. An
    // unrelated task and a sibling CPU both wait on the last sequence.
    {
        std::latch first(1), second(1), third(1);
        const auto enqueue = [](std::latch& barrier) {
            return enqueue_gles_host_work(0, [&barrier](DisplayFrame&) {
                barrier.wait();
                return true;
            });
        };
        const auto a = enqueue(first), b = enqueue(second), c = enqueue(third);
        assert(a && b && c);
        auto& hle = kernel->userland_hle_;
        assert(hle.run_kernel_operation(cpu, kernel->process_.pid, "chain",
            [&](UserlandHleCall& call) {
                call.suspend_for_host([a] { return a->ready(); },
                    [b](UserlandHleCall& resumed) {
                        resumed.suspend_for_host([b] { return b->ready(); },
                            [](UserlandHleCall& done) { done.set_return(51); }, b->ticket());
                    }, a->ticket());
            }));
        kernel->refresh_pending_event_processor_locked(0);
        other->attach_event_poll_signal(dirty);
        other->set_event_poll_slot(1);
        const auto wait_last = [&](CompatibilityKernel& owner, Cpu& target) {
            assert(owner.userland_hle_.run_kernel_operation(target, owner.process_.pid, "last",
                [&](UserlandHleCall& call) {
                    call.suspend_for_host([c] { return c->ready(); },
                        [](UserlandHleCall& done) { done.set_return(52); }, c->ticket());
                }));
            owner.refresh_pending_event_processor_locked(target.processor_id());
        };
        wait_last(*kernel, sibling);
        wait_last(*other, other_cpu);
        const auto begin_graphics = [&] {
            index.begin(*dirty, false, false, false, false, false, false, false, true);
        };
        begin_graphics();
        assert(index.next() == 0);
        poll();
        assert(candidates.empty());
        assert(index.next() == 1);
        std::vector<std::size_t> remote_candidates;
        const auto poll_other = [&] {
            other->pending_event_poll_candidates(remote_candidates,
                CompatibilityKernel::PollMode::Jit, false);
        };
        poll_other();
        assert(remote_candidates.empty());
        index.record(1, other->event_poll_gate());
        assert(!kernel->event_poll_gate().interested(EventPollGate::Graphics));
        assert(!other->event_poll_gate().interested(EventPollGate::Graphics));
        const auto no_slot = EventPollGate::DirtySet::capacity;
        begin_graphics();
        assert(index.next() == no_slot);
        const auto release_ticket = [&](std::latch& barrier, std::uint64_t mask) {
            barrier.count_down();
            await([&] { return (dirty->words[0].load(std::memory_order_acquire) & mask) == mask; });
            assert(dirty->words[0].load() == mask);
        };
        release_ticket(first, 1);
        begin_graphics();
        assert(index.next() == 0 && index.next() == no_slot);
        poll();
        assert(candidates == std::vector<std::size_t>{0});
        assert(kernel->deliver_pending_event(cpu) == EventDelivery::AdvancedReparked);
        assert(kernel->host_wait_sequence(0) == b->sequence());
        assert(finish() == EventDelivery::AdvancedReparked);
        assert(!kernel->event_poll_gate().interested(EventPollGate::Graphics));
        begin_graphics();
        assert(index.next() == no_slot);
        release_ticket(second, 1);
        begin_graphics();
        assert(index.next() == 0 && index.next() == no_slot);
        poll();
        assert(candidates == std::vector<std::size_t>{0});
        assert(kernel->deliver_pending_event(cpu) == EventDelivery::CompletedRunnable);
        // A producer racing the final publish for CPU 0 must still reach
        // both exact observers, including CPU 1 in the same task.
        release_ticket(third, 3);
        assert(finish() == EventDelivery::CompletedRunnable);
        assert(cpu.registers()[0] == 51);
        begin_graphics();
        assert(index.next() == 0 && index.next() == 1 && index.next() == no_slot);
        poll();
        assert(deliver(sibling) && sibling.registers()[0] == 52);
        poll_other();
        assert(remote_candidates == std::vector<std::size_t>{1});
        assert(other->deliver_pending_event(other_cpu) == EventDelivery::CompletedRunnable);
        assert(other->finish_event_poll_delivery().outcome == EventDelivery::CompletedRunnable);
        index.record(1, other->event_poll_gate());
        assert(other_cpu.registers()[0] == 52);
        begin_graphics();
        assert(index.next() == no_slot);
    }
    shutdown_gles_program_worker();

    const auto park_ticket = [&](Cpu& target, const std::shared_ptr<GlesWorkResult>& result) {
        assert(kernel->userland_hle_.run_kernel_operation(target, kernel->process_.pid, "ticket",
            [&](UserlandHleCall& call) {
                call.suspend_for_host([result] { return result->ready(); },
                    [](UserlandHleCall& done) { done.set_return(55); }, result->ticket());
            }));
        kernel->refresh_pending_event_processor_locked(target.processor_id());
    };
    {
        std::latch old_release(1), new_release(1);
        const auto old = enqueue_gles_host_work(0, [&](DisplayFrame&) {
            old_release.wait();
            return true;
        });
        const auto old_owner = old->ticket().source.lock();
        assert(old_owner);
        shutdown_gles_program_worker();
        const auto fresh = enqueue_gles_host_work(0, [&](DisplayFrame&) {
            new_release.wait();
            return true;
        });
        assert(old->sequence() == fresh->sequence() && old->ticket() != fresh->ticket());
        // Register both watches only after the replacement executor exists.
        park_ticket(cpu, old);
        park_ticket(sibling, fresh);
        settle();
        assert(!kernel->event_poll_gate().interested(EventPollGate::Graphics));
        old_release.count_down();
        await([&] { return dirty->words[0].load() == 1; });
        complete(55);
        assert(!fresh->ready() && !selected());
        new_release.count_down();
        await([&] { return dirty->words[0].load() == 1; });
        assert(selected());
        poll();
        assert(deliver(sibling) && !selected());
    }
    shutdown_gles_program_worker();
    configure_gles_program_renderer_factory([](std::string*) -> std::unique_ptr<GlesProgramRenderer> {
        return std::make_unique<PollRenderer>();
    });
    {
        const auto backend = [&] {
            std::shared_ptr<GlesValueResult<GlesProgramWorker::Initialization>> init;
            auto worker = GlesProgramWorker::begin_create(init);
            assert(worker && init);
            await([&] { return init->completion->ready(); });
            assert(init->completion->succeeded());
            worker->complete_initialization(std::move(init->value));
            return worker;
        };
        auto low = backend(), high = backend();
        std::latch release_queue(1);
        const auto barrier = enqueue_gles_host_work(0, [&](DisplayFrame&) {
            release_queue.wait();
            return true;
        });
        assert(barrier);
        const auto earlier = low->enqueue_erase(1, 2)->completion;
        const auto later = high->enqueue_erase(2, 0)->completion;
        assert(earlier->sequence() < later->sequence());
        park_ticket(cpu, earlier);
        park_ticket(sibling, later);
        settle();
        release_queue.count_down();
        await([] { return PollRenderer::entered.try_wait(); });
        assert(later->ready() && !earlier->ready() && selected());
        poll();
        assert(candidates == std::vector<std::size_t>{1} && deliver(sibling));
        kernel->retire_thread_continuations(0);
        settle();
        PollRenderer::release.count_down();
        // A barrier proves observer notification has finished.
        const auto fence = enqueue_gles_host_work(0, [](DisplayFrame&) { return true; });
        await([&] { return fence->ready(); });
        assert(earlier->ready() && !selected());
    }
    shutdown_gles_program_worker();
    configure_gles_program_renderer_factory(nullptr);

    bool ready = false;
    assert(kernel->userland_hle_.run_kernel_operation(cpu, kernel->process_.pid,
        "legacy", [&](UserlandHleCall& call) {
            call.suspend_until([&] { return ready; },
                [](UserlandHleCall& resumed) { resumed.set_return(43); });
        }));
    kernel->refresh_pending_event_processor_locked(0);
    assert(selected());
    const auto start = std::chrono::steady_clock::now();
    poll();
    const auto probe = kernel->event_poll_gate().host_deadline();
    assert(probe >= start + 2ms && probe < std::chrono::steady_clock::time_point::max());
    assert(!selected());
    assert(kernel->needs_event_poll(state.clock.now(), EventPollGate::host_ns(probe)));
    ready = true;
    kernel->note_local_device_timer_transition();
    complete(43);
    settle();

    // The worker publishes a host-only snapshot. Only a serial commit can
    // expose it to the guest, and only the subscribed task needs to wake.
    int sockets[2];
    assert(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sockets) == 0);
    auto host = std::shared_ptr<HostSocket>(new HostSocket(sockets[0],
        HostNetworkPolicy::Loopback, darwin::socket::local, darwin::socket::stream,
        HostSocket::StreamState::Connected));
    kernel->host_sockets_[fd] = host;
    kernel->virtual_descriptors_[fd] = "socket";
    kernel->pending_polls_[0] = { address, {{ fd, darwin::poll::in }}, 0, {} };
    kernel->refresh_pending_event_processor_locked(0);
    auto& events = HostSocketEvents::instance();
    await([&] {
        events.commit();
        return kernel->host_socket_watches_.at(0).front().subscription->sampled();
    });
    settle();
    assert(::write(sockets[1], "x", 1) == 1);
    await([&] { events.commit(); return host->readable(); });
    complete(1);
    assert(::close(sockets[1]) == 0);
    kernel->host_sockets_.erase(fd);
    kernel->virtual_descriptors_.erase(fd);
    host.reset();
    settle();
    sibling.registers().fill(0);
    sibling.registers()[0] = darwin::socket::local;
    sibling.registers()[1] = darwin::socket::stream;
    sibling.registers()[3] = address;
    kernel->dispatch_bsd_socket(sibling, darwin::syscall::socket_pair);
    assert(sibling.registers()[0] == 0);
    const auto reader = memory->read32(address).value();
    const auto writer = memory->read32(address + 4).value();
    kernel->pending_polls_[0] = { address,
        {{ static_cast<std::int32_t>(reader), darwin::poll::in }}, 0, {} };
    kernel->refresh_pending_event_processor_locked(0);
    settle();
    assert(!selected(true)); // unrelated descriptor traffic
    assert(kernel->release_file_descriptor(writer));
    complete(1); // peer close exposes EOF
    assert(kernel->release_file_descriptor(reader));
    settle();
    assert(index.selections.epoch && index.selections.dirty &&
        index.selections.deadline && index.selections.self_rearm);

    // Exercise the serial poll/deliver/record protocol with real clock waits.
    // Initial negatives publish directly, with both deadlines retained.
    const auto timer = [&](std::size_t slot, std::uint64_t delay) {
        kernel->pending_timers_[slot].deadline = state.clock.now() + delay;
        kernel->note_timer_deadline_transition();
        kernel->refresh_pending_event_processor_locked(slot);
    };
    const auto check_clean = [&] {
        const auto rearms = index.selections.self_rearm;
        assert(!kernel->needs_event_poll(state.clock.now(), 0));
        assert(!selected() && index.selections.self_rearm == rearms);
    };
    timer(0, 0);
    complete(darwin::mach::success);
    check_clean();

    timer(0, 0);
    timer(1, 0);
    assert(selected());
    poll();
    assert((candidates == std::vector<std::size_t>{0, 1}));
    assert(kernel->deliver_pending_event(cpu) == EventDelivery::CompletedRunnable);
    assert(kernel->deliver_pending_event(sibling) == EventDelivery::CompletedRunnable);
    finish();
    check_clean();

    timer(0, 100);
    timer(1, 200);
    assert(selected());
    poll();
    assert((candidates == std::vector<std::size_t>{0, 1}));
    assert(kernel->deliver_pending_event(cpu) == EventDelivery::NegativeCached);
    assert(kernel->deliver_pending_event(sibling) == EventDelivery::NegativeCached);
    assert(finish() == EventDelivery::NegativeCached);
    check_clean();
    kernel->advance_time_by(100);
    complete(darwin::mach::success);
    check_clean();
    // Retiring the first timer must leave the sibling's deadline armed.
    assert(!kernel->needs_event_poll(state.clock.now() + 99, 0));
    assert(kernel->needs_event_poll(state.clock.now() + 100, 0));
    kernel->advance_time_by(100);
    assert(selected());
    poll();
    assert(deliver(sibling));
    check_clean();

    // A chained timed HLE and a first negative timer share one batch.
    // Publishing the new host probe must preserve the guest deadline.
    for (const bool race : { false, true }) {
        bool done = false;
        timer(1, 200);
        assert(kernel->userland_hle_.run_kernel_operation(cpu, kernel->process_.pid,
            "timed", [&](UserlandHleCall& call) {
                call.suspend_until([] { return true; }, [&](UserlandHleCall& resumed) {
                    resumed.suspend_until([&] { return done; },
                        [](UserlandHleCall& final_call) { final_call.set_return(53); });
                });
            }));
        kernel->refresh_pending_event_processor_locked(0);
        assert(selected());
        poll();
        assert((candidates == std::vector<std::size_t>{0, 1}));
        assert(kernel->deliver_pending_event(cpu) == EventDelivery::AdvancedReparked);
        assert(kernel->deliver_pending_event(sibling) == EventDelivery::NegativeCached);
        if (race) {
            std::jthread producer([&] { kernel->invalidate_event_poll(); });
        }
        const auto outcome = finish();
        if (race) {
            assert(outcome == EventDelivery::ProducerRace);
            assert(selected());
            poll();
            assert(candidates.empty());
        } else {
            assert(outcome == EventDelivery::AdvancedReparked);
            check_clean();
        }
        assert(kernel->event_poll_gate().host_deadline() != std::chrono::steady_clock::time_point::max());
        assert(kernel->needs_event_poll(state.clock.now() + 200, 0));
        done = true;
        kernel->note_local_device_timer_transition();
        complete(53);
        kernel->advance_time_by(200);
        assert(selected());
        poll();
        assert(deliver(sibling));
        check_clean();
    }

    // The second candidate was ready at scan time, negative at delivery,
    // then released before publication. The first repark is still asleep.
    {
        bool first_ready = false, second_ready = true;
        unsigned first_probes = 0, second_probes = 0;
        auto& hle = kernel->userland_hle_;
        assert(hle.run_kernel_operation(cpu, kernel->process_.pid, "first",
            [&](UserlandHleCall& call) {
                call.suspend_until([] { return true; }, [&](UserlandHleCall& resumed) {
                    resumed.suspend_until([&] { ++first_probes; return first_ready; },
                        [](UserlandHleCall& done) { done.set_return(56); });
                });
            }));
        assert(hle.run_kernel_operation(sibling, kernel->process_.pid, "second",
            [&](UserlandHleCall& call) {
                call.suspend_until([&] { ++second_probes; return second_ready; },
                    [](UserlandHleCall& done) { done.set_return(57); });
            }));
        kernel->refresh_pending_event_processor_locked(0);
        kernel->refresh_pending_event_processor_locked(1);
        assert(selected());
        poll();
        assert((candidates == std::vector<std::size_t>{0, 1}));
        assert(kernel->deliver_pending_event(cpu) == EventDelivery::AdvancedReparked);
        assert(second_probes == 1 && !dirty->words[0].load());
        second_ready = false;
        assert(kernel->deliver_pending_event(sibling) == EventDelivery::NegativeCached);
        second_ready = true;
        const auto publication = kernel->finish_event_poll_delivery();
        assert(publication.retry == EventDelivery::NegativeCached);
        assert(first_probes == 1 && second_probes == 3);
        index.record(0, kernel->event_poll_gate(), publication);
        const auto negative = index.rearms.negative;
        assert(selected() && index.rearms.negative == negative + 1);
        poll();
        assert(deliver(sibling) && sibling.registers()[0] == 57);
        first_ready = true;
        kernel->note_local_device_timer_transition();
        complete(56);
        check_clean();
    }
    // Remaining positive candidates must not be probed or notified during
    // their siblings' delivery. Each readiness predicate runs exactly twice.
    {
        unsigned probes = 0;
        for (auto* target : { &cpu, &sibling }) {
            assert(kernel->userland_hle_.run_kernel_operation(*target, kernel->process_.pid, "batch",
                [&](UserlandHleCall& call) {
                    call.suspend_until([&] { ++probes; return true; },
                        [](UserlandHleCall& done) { done.set_return(58); });
                }));
            kernel->refresh_pending_event_processor_locked(target->processor_id());
        }
        assert(selected());
        poll();
        assert(kernel->deliver_pending_event(cpu) == EventDelivery::CompletedRunnable);
        assert(kernel->deliver_pending_event(sibling) == EventDelivery::CompletedRunnable);
        const auto publication = kernel->finish_event_poll_delivery();
        assert(!publication.retry && probes == 4 && !dirty->words[0].load());
        const auto self = index.selections.self_rearm;
        const auto external = index.selections.dirty;
        // An invalidation between publication and record is producer-owned.
        std::jthread producer([&] { kernel->invalidate_event_poll(); });
        producer.join();
        index.record(0, kernel->event_poll_gate(), publication);
        assert(selected() && index.selections.self_rearm == self && index.selections.dirty == external + 1);
        poll();
        assert(candidates.empty());
        check_clean();
    }

    // A ready follow-up still parks once and gets exactly one retry.
    assert(kernel->userland_hle_.run_kernel_operation(cpu, kernel->process_.pid,
        "already-ready", [](UserlandHleCall& call) {
            call.suspend_until([] { return true; }, [](UserlandHleCall& resumed) {
                resumed.suspend_until([] { return true; },
                    [](UserlandHleCall& done) { done.set_return(54); });
            });
        }));
    kernel->refresh_pending_event_processor_locked(0);
    assert(selected());
    poll();
    assert(kernel->deliver_pending_event(cpu) == EventDelivery::AdvancedReparked);
    assert(finish() == EventDelivery::AdvancedReparked);
    const auto ready_rearms = index.rearms.repark;
    complete(54);
    assert(index.rearms.repark == ready_rearms + 1);
    check_clean();

    // A producer invalidating after the scan and before publication wins,
    // including when the last waiter has already left the topology.
    for (bool after_removal : {false, true}) {
        timer(0, 0);
        assert(selected());
        poll();
        std::latch release_producer(1);
        std::jthread producer([&] {
            release_producer.wait();
            kernel->invalidate_event_poll();
        });
        if (after_removal)
            assert(kernel->deliver_pending_event(cpu) == EventDelivery::CompletedRunnable);
        release_producer.count_down();
        producer.join();
        if (!after_removal)
            assert(kernel->deliver_pending_event(cpu) == EventDelivery::CompletedRunnable);
        finish();
        assert(kernel->needs_event_poll(0, 0) && selected());
        poll();
        assert(candidates.empty());
        check_clean();
    }

    // An object notifier only sets the dirty word. Signal a parked sibling
    // after its negative probe, while the other CPU is being retired.
    kernel->wait_on_semaphore_object(cpu, 0, {}, {}, true, fd, {}, sem);
    kernel->refresh_pending_event_processor_locked(0);
    settle();
    timer(1, 0);
    assert(selected());
    poll();
    assert(candidates == std::vector<std::size_t>{1});
    std::jthread signal_waiter([&] {
        std::lock_guard lock { state.mach_mutex };
        assert(other->signal_semaphore_state_locked(*sem, false, true, nullptr) == 0);
    });
    assert(kernel->deliver_pending_event(sibling) == EventDelivery::CompletedRunnable);
    signal_waiter.join();
    finish();
    complete(0);
    check_clean();

    // A skipped candidate is still actionable on the next pass.
    timer(0, 0);
    timer(1, 0);
    assert(selected());
    poll();
    assert(kernel->deliver_pending_event(cpu) == EventDelivery::CompletedRunnable);
    assert(finish() == EventDelivery::TopologyChanged);
    assert(selected());
    poll();
    assert(deliver(sibling));
    check_clean();

    // A local NOTE_TRIGGER changes no shared I/O generation. The workqueue
    // must still redrive its EVFILT_READ on the inner kqueue in this pass.
    namespace kq = darwin::kqueue;
    assert(kernel->pthread_runtime_.register_process({}));
    assert(kernel->pthread_runtime_.open_workqueue(1,
        DarwinPthreadRuntime::maximum_workqueue_priority_count));
    kernel->dispatch_bsd_kqueue(sibling, 362); // kqueue
    const auto inner = sibling.registers()[0];
    const auto change_user = [&](bool trigger) {
        KeventValue change{};
        change.filter = kq::filter_user;
        change.flags = trigger ? 0 : kq::event_add;
        change.filter_flags = trigger ? kq::user_note_trigger : 0;
        const KeventWireFormat wire{kq::WireFormat::Legacy32};
        assert(wire.write(*memory, address, change));
        sibling.registers().fill(0);
        sibling.registers()[0] = inner;
        sibling.registers()[1] = address;
        sibling.registers()[2] = 1;
        kernel->dispatch_bsd_kqueue(sibling, 363); // kevent
        assert(sibling.registers()[0] == 0);
    };
    change_user(false);
    kernel->kqueues_.try_emplace(kq::workqueue_descriptor);
    assert(kernel->apply_kevent_change(kq::workqueue_descriptor,
        KeventValue{.ident = inner, .filter = kq::filter_read, .flags = kq::event_add}) == 0);
    kernel->note_workqueue_kevent_transition();
    assert(selected());
    poll();
    assert(kernel->workqueue_mach_poll_cache_ && !kernel->workqueue_kevent_queued_);
    const auto retained = kernel->workqueue_mach_poll_cache_->local_generation;

    const auto unrelated = state.allocate_mach_object();
    assert(state.mach_port_objects.create(unrelated));
    state.mach_semaphores[unrelated].owner_pid = kernel->process_.pid;
    const auto port = name(*kernel, unrelated);
    kernel->wait_on_semaphore_object(cpu, unrelated, {}, {}, false, port);
    kernel->refresh_pending_event_processor_locked(0);
    assert(selected());
    poll();
    assert(!deliver(cpu));
    assert(!selected());
    sibling.registers()[0] = port;
    kernel->dispatch_mach_semaphore_trap(sibling, 33);
    complete(darwin::mach::success);
    // This unrelated semaphore wake leaves the installed workqueue
    // observation intact. A real NOTE_TRIGGER below still selects it.
    check_clean();
    assert(kernel->workqueue_mach_poll_cache_ &&
        kernel->workqueue_mach_poll_cache_->local_generation == retained);
    assert(!kernel->pthread_runtime_.has_pending_workitems());
    assert(!selected());

    change_user(true);
    assert(selected());
    poll();
    // No thread creation callback is installed, so the requested worker
    // remains queued for service instead of consuming the event.
    assert(kernel->workqueue_kevent_queued_);
    assert(kernel->pthread_runtime_.has_pending_workitems());
}
