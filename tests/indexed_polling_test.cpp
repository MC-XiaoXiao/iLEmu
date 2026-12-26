// SPDX-License-Identifier: MPL-2.0
#include "event_poll_index.hpp"
#include "native_process_runtime.hpp"
#include "guest_host_continuation.hpp"
#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel.hpp"
#include "kernel/kevent_wire.hpp"
#include "../src/kernel/workqueue_qos_probe.hpp"
#include "kernel/kernel_iokit_display.hpp"
#include "runtime/live_touch_scheduler.hpp"
#include "runtime/live_button_scheduler.hpp"
#include "mach/xnu_scheduler.hpp"

#include <cassert>
#include <fcntl.h>
#include <sstream>
#include <thread>
#include <semaphore>
#include "runtime/host_event_owner.hpp"

using namespace ilemu;

static void check_reservation(Output& output, CompatibilityKernel& kernel)
{
    runtime_detail::NativeProcessRuntime native(output, 1);
    XnuScheduler scheduler;
    const XnuThreadId id { 1, 0 };
    assert(scheduler.register_thread(id));
    const auto quantum = scheduler.info(id)->remaining_quantum;
    for (int retry = 0; retry < 2; ++retry) {
        const auto slice = scheduler.reserve_native_slice(0, id);
        assert(slice && scheduler.native_slice_pending(*slice));
        assert(native.defer_for_panel(scheduler, *slice, true));
        assert(!scheduler.activate_native_slice(*slice));
        assert(!scheduler.complete_slice(id, 0, XnuSliceCompletion::Continue));
        assert(scheduler.info(id)->remaining_quantum == quantum);
        assert(scheduler.peek_next_for_processor(0) == id);
    }
    const auto next = scheduler.reserve_native_slice(0, id);
    assert(next && !native.defer_for_panel(scheduler, *next, true));
    assert(scheduler.activate_native_slice(*next));
    GuestDispatchObservation hint {};
    hint.input_target_thread = id;
    GuestHostContinuation continuation(kernel, scheduler, id, false);
    continuation.peer_runnable = [&] { return native.has_runnable_peer(scheduler, hint); };
    assert(!continuation.peer_runnable());
    const XnuThreadId peer { 1, 1 };
    assert(scheduler.register_thread(peer));
    assert(!continuation.peer_runnable());
    hint.realtime_receiver_thread = peer;
    hint.realtime_notification_pending = true;
    assert(continuation.peer_runnable());
    hint.realtime_notification_pending = false;
    assert(!continuation.peer_runnable());
    hint.frame_preference_thread = peer;
    assert(continuation.peer_runnable());
    hint.frame_preference_thread.reset();
    hint.input_target_thread = peer;
    assert(continuation.peer_runnable());
    hint.input_target_thread.reset();
    hint.ipc_dependency_thread = peer;
    assert(continuation.peer_runnable());
    assert(continuation.eligible());
    assert(continuation.peer_deadline_);
    continuation.peer_deadline_ = std::chrono::steady_clock::now();
    assert(!continuation.eligible());
    assert(scheduler.suspend_thread(peer));
    assert(!continuation.peer_runnable());
    execution::GuestCooperationSignal input;
    const Cpu::SerialInput sample { &input, input.generation() };
    Cpu::serial_input = &sample;
    assert(continuation.eligible());
    input.notify();
    assert(!continuation.eligible());
    Cpu::serial_input = nullptr;
    assert(scheduler.complete_slice(id, 1, XnuSliceCompletion::Continue));
    assert(scheduler.info(id)->remaining_quantum == quantum - 1);
}

static void check_native_owner()
{
    using namespace std::chrono_literals;
    struct Window final : DisplayPresenter {
        std::atomic<bool> contact {};
        std::optional<VulkanPresenterConfiguration> vulkan_presenter_configuration() const override { return {}; }
        void set_host_graphics(std::shared_ptr<HostGraphicsDevice>) override {}
        void present(DisplayFrame) override {}
        void flush_presentation() override {}
        bool has_pending_presentation() override { return false; }
        std::uint64_t presented_frames() const override { return 0; }
        bool poll_events() override { return true; }
        bool wait_for_event(std::chrono::nanoseconds) override { return true; }
        std::vector<TouchInput> take_touch_events() override
        {
            if (contact.exchange(false))
                return { TouchInput { TouchPhase::Down } };
            return {};
        }
        std::vector<SystemButtonInput> take_button_events() override { return {}; }
        std::vector<RingerSwitchInput> take_ringer_switch_events() override { return {}; }
    };
    struct Channel final : ControlChannel {
        std::binary_semaphore armed { 0 }, resume { 0 };
        std::atomic<bool> notified {}, command {};
        bool closed() const override { return false; }
        bool supports_completion_wake() const noexcept override { return true; }
        void wake_event_wait() noexcept override { notified = true; }
        void wait_for(std::chrono::nanoseconds) override
        {
            if (first) {
                first = false;
                armed.release();
                assert(resume.try_acquire_for(3s));
                assert(notified);
            } else {
                std::this_thread::yield();
            }
        }
        std::vector<LiveControlCommand> poll() override
        {
            if (command.exchange(false))
                return { LiveControlCommand {} };
            return {};
        }
        bool first = true;
    };
    HostEventOwner owner;
    auto window = std::make_unique<Window>();
    auto channel = std::make_unique<Channel>();
    auto* source = window.get();
    auto* fifo = channel.get();
    auto display = owner.wrap_display(std::move(window));
    auto control = owner.wrap_control(std::move(channel));
    owner.run_guest_control([&](bool independent) {
        assert(independent && fifo->armed.try_acquire_for(3s));
        // Admission between arming the native wait and entering the OS.
        source->contact = true;
        fifo->command = true;
        owner.notify_display_input();
        owner.notify_control_input();
        fifo->resume.release();
        display->flush_presentation();
        // Synchronize after the collection following the wake.
        display->flush_presentation();
        assert(display->take_touch_events().size() == 1);
        assert(control->poll().size() == 1);
        assert(display->take_touch_events().empty() && control->poll().empty());
    }, [] { return false; }, false);
}

static void check_runnable_indices()
{
    XnuScheduler scheduler;
    const XnuThreadId a { 7, 0 }, b { 7, 1 }, c { 8, 0 };
    for (auto id : { a, b, c })
        assert(scheduler.register_thread(id, 30));
    assert(scheduler.highest_priority_runnable_thread(7) == a);
    assert(scheduler.highest_priority_runnable_thread(7, a) == b);
    assert(!scheduler.highest_priority_runnable_thread(8, c));
    assert(scheduler.set_base_priority(b, 50));
    assert(scheduler.highest_priority_runnable_thread(7) == b);
    assert(scheduler.oldest_runnable_thread_except() == a);
    assert(scheduler.oldest_runnable_thread_except(a) == b);
    assert(scheduler.set_realtime(a, 400000, 40000, 180000, true));
    assert(scheduler.set_realtime(b, 400000, 40000, 120000, true));
    assert(scheduler.highest_priority_runnable_thread(7) == b);
    assert(scheduler.set_realtime(a, 400000, 40000, 120000, true));
    assert(scheduler.highest_priority_runnable_thread(7) == b);
    assert(scheduler.set_realtime(a, 400000, 40000, 80000, true));
    assert(scheduler.highest_priority_runnable_thread(7) == a);
    const auto slice = scheduler.reserve_slice(0, a);
    assert(slice && scheduler.oldest_runnable_thread_except() == b);
    assert(scheduler.cancel_reserved_slice(*slice));
    assert(scheduler.oldest_runnable_thread_except() == a);
    const auto next = scheduler.reserve_native_slice(0, a);
    assert(next && scheduler.activate_native_slice(*next));
    assert(scheduler.complete_slice(a, 1, XnuSliceCompletion::Yield));
    assert(scheduler.oldest_runnable_thread_except() == b);
    assert(scheduler.oldest_runnable_thread_except(b) == c);
    assert(scheduler.remove_process(7) == 2);
    assert(!scheduler.highest_priority_runnable_thread(7));
    assert(!scheduler.oldest_runnable_thread_except(c));
    assert(scheduler.register_thread(a));
    assert(scheduler.highest_priority_runnable_thread(7) == a);
}

static void check_descriptor_interest(CompatibilityKernel& kernel)
{
    using namespace darwin::kqueue;
    const auto root = workqueue_descriptor;
    kernel.kqueues_[root].push_back({ .ident = 72, .filter = filter_read });
    kernel.duplicated_descriptors_[72] = 73;
    kernel.kqueues_[73].push_back({ .ident = root, .filter = filter_read });
    const auto interest = [&] {
        IoObjectGeneration::Mask mask;
        return kernel.descriptor_interest_locked(root, mask);
    };
    assert(!interest() && !interest());
    assert(kernel.apply_kevent_change(73, { 12, filter_process, event_add }) == 0);
    assert(interest() == EventPollGate::Process);
    assert(kernel.apply_kevent_change(73, { 12, filter_process, event_disable }) == 0);
    assert(!interest());
    assert(kernel.apply_kevent_change(73, { 12, filter_process, event_enable }) == 0);
    assert(interest() == EventPollGate::Process);
    assert(kernel.release_file_descriptor(72));
    assert(!interest());
    // Rebuild an empty workqueue, then race its retained subscription.
    // Only the watched receive object should dirty this negative observation.
    auto& state = *kernel.shared_state_;
    auto& queue = kernel.kqueues_.at(root);
    const auto port = state.allocate_mach_object();
    const auto name = state.mach_namespaces.allocate(kernel.process().pid, port,
        xnu::ipc::type_mask(xnu::ipc::Right::Receive));
    assert(name);
    queue.push_back({ .ident = *name, .filter = filter_mach_port });
    assert(!kernel.ready_mach_kevent_name(queue.back()));
    std::optional<std::uint64_t> now;
    assert(!kernel.workqueue_kevent_poll_required(queue, now, 0, false));
    const auto generation = state.mach_queue_generation_snapshot();
    auto dirty = [&] { return state.mach_queue_generation.dirty_since(
        kernel.workqueue_mach_subscription_, generation); };
    assert(!dirty());
    state.mach_queues[port].emplace_back();
    state.mach_queue_generation.note_enqueue(port);
    assert(dirty() && kernel.workqueue_kevent_poll_required(queue, now, 0, false));
    assert(kernel.ready_mach_kevent_name(queue.back()) == name);
    state.mach_queues.erase(port);
    assert(!kernel.ready_mach_kevent_name(queue.back()));
    assert(!kernel.workqueue_kevent_poll_required(queue, now, 0, false));
    kernel.workqueue_mach_poll_cache_.reset();
    state.mach_queue_generation.update_subscription(kernel.workqueue_mach_subscription_, {});
    kernel.kqueues_.erase(root);
    kernel.kqueues_.erase(73);
}

static void check_workqueue_sources(CompatibilityKernel& kernel)
{
    using namespace darwin::kqueue;
    auto& state = *kernel.shared_state_;
    auto& queues = state.mach_queue_generation;
    const auto pid = kernel.process().pid;
    auto& registrations = kernel.kqueues_[workqueue_descriptor];
    const auto receive = xnu::ipc::type_mask(xnu::ipc::Right::Receive);
    std::optional<std::uint64_t> now;
    const auto required = [&] {
        return kernel.workqueue_kevent_poll_required(registrations, now, 1, false);
    };
    // Exercise both index vectors beyond their inline capacities and keep a
    // disabled dispatch knote under observation while it has a servicer.
    for (unsigned i = 0; i < 24; ++i) {
        const auto object = state.allocate_mach_object();
        const auto name = state.mach_namespaces.allocate(pid, object, receive);
        assert(name);
        auto& port = registrations.emplace_back();
        port.ident = *name;
        port.filter = filter_mach_port;
        assert(!port.empty_mach_queue_generation);
        registrations.push_back({ .ident = i + 1U, .filter = filter_process });
    }
    registrations.front().enabled = false;
    registrations.front().workqueue_servicer = 0;
    assert(!required());
    const auto& cache = kernel.workqueue_mach_poll_cache_;
    assert(cache && kernel.workqueue_mach_indices_.size() == 24);
    assert(registrations.front().empty_mach_queue_generation);
    const auto observation = kernel.workqueue_observation_generation_;
    const auto stamp = cache->generation;
    std::vector<std::uint32_t> buckets;
    WorkqueueQosProbe probe { buckets };
    probe.add_bucket(workqueue_qos_bucket(kernel.workqueue_kevent_qos(registrations[2], {}).bucket));
    for (unsigned pass = 0; pass < 3; ++pass) {
        assert(kernel.collect_ready_kevents(0, workqueue_descriptor, 0, 0,
            WireFormat::QualityOfService, false, &probe) == 0);
        assert(kernel.workqueue_observation_generation_ == observation);
        assert(cache && cache->generation == stamp);
    }
    const auto* first_indices = kernel.workqueue_mach_indices_.data();
    const auto* other_indices = kernel.workqueue_other_indices_.data();
    const auto first = registrations.front().empty_mach_queue_object;
    const auto last = registrations[46].empty_mach_queue_object;
    queues.note_enqueue(first);
    queues.note_enqueue(last);
    assert(!required());
    assert(first_indices == kernel.workqueue_mach_indices_.data());
    assert(other_indices == kernel.workqueue_other_indices_.data());
    assert(!queues.dirty_since(kernel.workqueue_mach_subscription_, cache->generation));
    state.mach_queues[first].emplace_back();
    queues.note_enqueue(first);
    assert(required());
    state.mach_queues.erase(first);
    assert(!kernel.ready_mach_kevent_name(registrations.front()));
    // A topology change can reuse the same task-local name for a new queue.
    const auto name = static_cast<std::uint32_t>(registrations[46].ident);
    assert(state.mach_namespaces.destroy_name(pid, name));
    const auto rebound = state.allocate_mach_object();
    assert(state.mach_namespaces.install(pid, name, rebound, receive));
    queues.note_topology_change();
    assert(!required());
    assert(registrations[46].empty_mach_queue_object == rebound);
    state.mach_queues[rebound].emplace_back();
    queues.note_enqueue(rebound);
    assert(queues.dirty_since(kernel.workqueue_mach_subscription_, cache->generation));
    assert(required());
    state.mach_queues.erase(rebound);
    assert(!kernel.ready_mach_kevent_name(registrations[46]));
    // A failed readiness cache must still observe every direct source,
    // including a disabled servicer. Reject a send racing publication.
    kernel.workqueue_mach_poll_cache_.reset();
    kernel.pending_event_poll_mach_generation_ = queues.snapshot();
    queues.note_enqueue(first);
    assert(!kernel.subscribe_workqueue_sources_locked());
    kernel.pending_event_poll_mach_generation_ = queues.snapshot();
    assert(kernel.subscribe_workqueue_sources_locked());
    const auto sample = queues.snapshot();
    const auto& links = kernel.workqueue_mach_subscription_;
    for (unsigned object = 1; object < 4096; ++object) {
        xnu::ipc::ReceiveQueueGeneration::DependencyMask mask;
        xnu::ipc::ReceiveQueueGeneration::add_dependency(mask, object);
        mask.merge(links.mask);
        if (mask != links.mask)
            queues.note_enqueue(object);
    }
    assert(!queues.dirty_since(links, sample));
    queues.note_enqueue(rebound);
    assert(queues.dirty_since(links, sample));
    kernel.pending_event_poll_mach_generation_ = queues.snapshot();
    queues.note_topology_change();
    assert(!kernel.subscribe_workqueue_sources_locked());
    kernel.pending_event_poll_mach_generation_ = queues.snapshot();
    registrations.push_back({ .ident = 0, .filter = filter_mach_port, .enabled = false });
    assert(kernel.subscribe_workqueue_sources_locked());
    registrations.back().enabled = true;
    assert(!kernel.subscribe_workqueue_sources_locked());
    // A readable nested kqueue has no I/O edge for a Mach-only enqueue.
    constexpr std::uint32_t child = 73;
    kernel.kqueues_[child].push_back({ .ident = name, .filter = filter_mach_port });
    registrations.clear();
    registrations.push_back({ .ident = child, .filter = filter_read });
    kernel.workqueue_mach_poll_cache_.reset();
    assert(!kernel.subscribe_workqueue_sources_locked());
    const auto before = kernel.sample_io_locked();
    assert(!kernel.workqueue_kevent_poll_required(registrations, now, 1, false, &before));
    assert(cache && cache->nested_mach);
    state.mach_queues[rebound].emplace_back();
    queues.note_enqueue(rebound);
    assert(required());
    state.mach_queues.erase(rebound);
    kernel.workqueue_mach_poll_cache_.reset();
    queues.update_subscription(kernel.workqueue_mach_subscription_, {});
    kernel.kqueues_.erase(child);
    kernel.kqueues_.erase(workqueue_descriptor);
}

static void check_native_ui_fairness()
{
    XnuScheduler scheduler;
    const XnuThreadId oldest { 1, 0 }, receiver { 2, 0 }, callback { 3, 0 };
    for (auto id : { oldest, receiver, callback })
        assert(scheduler.register_thread(id));
    GuestDispatchPolicy policy;
    GuestDispatchObservation hint {};
    hint.realtime_notification_pending = true;
    for (const bool active : { false, true, false }) {
        hint.boost_ui = active;
        // Changing display owners must not restart the FIFO allowance.
        for (int i = 0; i < (active ? 7 : 3); ++i) {
            hint.realtime_receiver_thread = i % 2 ? callback : receiver;
            assert(policy.choose_native_thread(scheduler, hint) == hint.realtime_receiver_thread);
        }
        assert(policy.choose_native_thread(scheduler, hint) == oldest);
    }
    hint.boost_ui = true;
    hint.realtime_receiver_thread = receiver;
    hint.frame_preference_thread = callback;
    assert(policy.choose_native_thread(scheduler, hint) == callback);
    hint.frame_preference_thread = receiver;
    for (int i = 1; i < 24; ++i)
        assert(policy.choose_native_thread(scheduler, hint) == receiver);
    assert(policy.choose_native_thread(scheduler, hint) == oldest);
    hint.frame_preference_thread.reset();
    for (int i = 0; i < 4; ++i)
        assert(policy.choose_native_thread(scheduler, hint) == receiver);
    hint.boost_ui = false;
    assert(policy.choose_native_thread(scheduler, hint) == oldest);
}

static void check_shared_pulse(CompatibilityKernel& kernel)
{
    using namespace std::chrono;
    using Native = runtime_detail::NativeProcessRuntime;
    auto& state = *kernel.shared_state_;
    const auto pid = kernel.process().pid;
    const auto port = state.allocate_mach_object();
    assert(state.mach_port_objects.create(port, pid));
    // A shared receive port makes the actual enqueue order observable.
    for (auto connection : { 1U, 2U }) {
        auto& reg = state.iokit_display_vsync[connection];
        reg.owner_pid = connection == 1 ? pid : pid + 1;
        reg.enabled = true;
        reg.notification_port = port;
        reg.registration_generation = connection;
        reg.next_deadline = 123;
        kernel_iokit::display::index_vsync_deadline_locked(state, connection);
    }
    kernel_iokit::display::deliver_due_vsync_locked(state, 123, pid);
    auto& queue = state.mach_queues[port];
    assert(queue.size() == 2 && queue.front().display_vsync_connection_object == 2);
    const auto client = state.iokit_display_vsync.at(2).notification_pulse;
    const auto now = client.queued + milliseconds { 4 };
    auto panel = kernel.display_vsync_scheduling_snapshot();
    assert(Native::shared_pulse_deadline(panel, client, now));
    queue.clear();
    state.task_thread_port_objects.set(pid, 70, port);
    state.observe_display_vsync_receive_locked(pid, 1, 1, 1, 70);
    assert(state.observe_display_vsync_callback_locked(pid, 0, 70) == 1);
    panel = kernel.display_vsync_scheduling_snapshot();
    assert(!panel.queued_at && panel.inflight.size() == 1);
    assert(Native::shared_pulse_deadline(panel, client, now) == client.queued + milliseconds { 6 });
    assert(!Native::shared_pulse_deadline(panel, client, now + milliseconds { 2 }));
    assert(!Native::shared_pulse_deadline(panel, { 124, client.queued }, now));
    auto& callback = state.iokit_display_vsync.at(1);
    assert(state.display_callback_current_locked(callback));
    assert(callback.callback_verified_thread_gen == state.task_thread_port_objects.thread_objects_generation);
    state.task_thread_port_objects.set(pid, 70, port + 1);
    assert(!state.display_callback_current_locked(callback));
    state.task_thread_port_objects.set(pid, 70, port);
    assert(state.display_callback_current_locked(callback));
    ++state.process_kevent_states[pid].exec_generation;
    state.note_process_event_transition();
    assert(!state.display_callback_current_locked(callback));
    state.task_thread_port_objects.erase_slot(pid, 70);
    state.iokit_display_vsync.clear();
    state.iokit_display_vsync_deadlines.clear();
    state.publish_display_schedule_locked();
    assert(!kernel.next_display_vsync_process() && !kernel.next_display_vsync_deadline());
    assert(LiveTouchScheduler {}.poll().empty());
    assert(LiveButtonScheduler {}.poll().empty());
    LiveTouchScheduler touches;
    const LiveTouchEvent gesture[] { { {}, { TouchPhase::Down } },
        { seconds { 1 }, { TouchPhase::Move } } };
    touches.schedule(gesture);
    const auto first = touches.next_deadline();
    const auto down = touches.poll();
    assert(first && down.size() == 1 && down.front().host_sample_time == first);
    assert(touches.next_deadline() == *first + seconds { 1 });
}

static void check_namespace_cache(CompatibilityKernel& kernel)
{
    using namespace xnu::ipc;
    auto& state = *kernel.shared_state_;
    auto& spaces = state.mach_namespaces;
    const auto pid = kernel.process().pid;
    const auto object = state.allocate_mach_object();
    const auto send = type_mask(Right::Send);
    const auto name = spaces.allocate(pid, object, send).value();
    KeventRegistration registration { .ident = name, .filter = darwin::kqueue::filter_mach_port };
    auto lookup = [&] { return kernel.resolve_mach_kevent_locked(registration); };
    assert(lookup()->object == object);
    const auto stamp = registration.resolved_mach_space_generation;
    state.mach_queue_generation.note_enqueue(object);
    assert(spaces.generation(pid) == stamp && lookup()->object == object);
    assert(spaces.modify_references(pid, name, Right::Send, 1));
    assert(spaces.generation(pid) == stamp);
    assert(spaces.rename(pid, name, name + 1));
    assert(!lookup());
    assert(spaces.rename(pid, name + 1, name));
    assert(lookup()->type == send);
    assert(!spaces.mark_object_dead(object).empty());
    assert(lookup()->type == type_mask(Right::DeadName));
    assert(spaces.remove_type(pid, name, type_mask(Right::DeadName)));
    assert(!lookup());
    assert(spaces.install(pid, name, object, send));
    assert(lookup()->object == object);
    // Simulate a registration inherited from a task at the same generation.
    registration.resolved_mach_pid = pid + 1;
    registration.resolved_mach_object = object + 1;
    assert(lookup()->object == object && registration.resolved_mach_pid == pid);
    assert(spaces.destroy_name(pid, name) && !lookup());

    using Queues = ReceiveQueueGeneration;
    static_assert(Queues::bucket_count == 4096);
    auto queues = std::make_unique<Queues>();
    Queues::DependencyMask mask;
    for (unsigned i = 1; i <= 8192; ++i) {
        const auto id = i * 256;
        Queues::add_dependency(mask, id);
        queues->note_enqueue(id);
        assert(queues->snapshot(id) == queues->snapshot());
    }
    assert(queues->latest(mask) == queues->snapshot());
    assert(std::popcount(mask.summary) > 16);
    Queues::DependencyMask dense;
    for (std::size_t bit = 0; bit < Queues::bucket_count; ++bit)
        dense.set(bit);
    assert(dense.summary == UINT64_MAX);
    auto copy = dense;
    assert(copy == dense);
    copy.reset();
    assert(copy.none() && !copy.word(63));
    Queues::add_dependency(copy, 19);
    assert(copy != dense && std::popcount(copy.summary) == 1);
    Queues::Subscription subscription;
    queues->update_subscription(subscription, dense);
    queues->update_subscription(subscription, copy);
    const auto before = queues->snapshot();
    queues->note_enqueue(20);
    assert(!queues->dirty_since(subscription, before));
    queues->note_enqueue(19);
    assert(queues->dirty_since(subscription, before) && queues->latest(copy) == queues->snapshot());
    mask = copy;
    assert(mask == copy);
    mask.merge(dense);
    assert(mask == dense);
    queues->update_subscription(subscription, {});
    assert(subscription.mask.none());
}

static void check_handoff(CompatibilityKernel& kernel)
{
    using namespace xnu::ipc;
    auto& state = *kernel.shared_state_;
    const auto pid = kernel.process().pid;
    const auto port = state.allocate_mach_object();
    const auto set = state.allocate_mach_object();
    assert(state.mach_port_objects.create(port, pid));
    assert(state.mach_namespaces.allocate(pid, port, type_mask(Right::Receive)));
    assert(state.create_mach_port_set_locked(set));
    assert(state.insert_mach_port_set_member_locked(set, port));
    auto& waiters = state.mach_receive_waiters;
    PendingMachReceive receive {};
    receive.receive_object = port;
    for (unsigned i : { 2U, 1U, 3U }) {
        receive.wait_queue_sequence = i;
        receive.processor = i;
        waiters.wait(pid, receive);
    }
    assert(waiters.first(port) == waiters.find(1));
    waiters.cancel(pid, 1, [](auto&) { assert(false); });
    assert(waiters.first(port) == waiters.find(2));
    const auto sender = state.mach_send_waiters.wait({}, pid, 4, port, {});
    const auto before = state.mach_queue_generation.snapshot(set);
    const auto receiver = state.enqueue_mach_message_locked(port, {});
    assert(receiver && receiver->thread == 2 && waiters.first(port) == waiters.find(3));
    assert(!state.mach_queues.contains(port) && !state.mach_port_set_preposts.contains(set));
    assert(before == state.mach_queue_generation.snapshot(set));
    assert(state.mach_send_waiters.reserved(port) == 1);
    state.mach_send_waiters.retire(sender);
    waiters.retire(2);
    waiters.retire(3);
    assert(waiters.empty());
    MachNamespaceTable table;
    for (unsigned task = 1; task <= 128; ++task)
        table.create_task(task);
    assert(table.install(2, 11, port, type_mask(Right::Send)));
    assert(table.install(3, 12, port, type_mask(Right::SendOnce)));
    assert(table.install(2, 13, port, type_mask(Right::SendOnce)));
    assert(table.install(4, 14, port, type_mask(Right::Send)));
    table.destroy_task(4);
    assert(table.mark_object_dead(port).size() == 3);
    assert(table.type(2, 11) == type_mask(Right::DeadName));
    assert(table.type(3, 12) == type_mask(Right::DeadName));
    assert(table.type(2, 13) == type_mask(Right::DeadName));
    assert(!table.has_send_rights(port) && table.mark_object_dead(port).empty());
}

static void check_poll_guards(CompatibilityKernel& kernel, Cpu& cpu)
{
    using namespace darwin::kqueue;
    auto& state = *kernel.shared_state_;
    const auto pid = kernel.process().pid;
    constexpr unsigned fd = 79;
    auto& notes = kernel.kqueues_[fd];
    KeventValue change { pid, filter_process, event_add, process_note_exec };
    assert(!kernel.apply_kevent_change(fd, change));
    assert(!kernel.kevent_source_state(notes.front())->ready);
    const auto stamp = notes.front().inactive_process_generation;
    assert(stamp && !kernel.apply_kevent_change(fd, change));
    assert(notes.front().inactive_process_generation == stamp);
    {
        std::lock_guard lock { state.mach_mutex };
        assert(!kernel.kevent_source_state(notes.front())->ready);
    }
    change.filter_flags |= process_note_exit;
    assert(!kernel.apply_kevent_change(fd, change) && !notes.front().inactive_process_generation);
    assert(!kernel.kevent_source_state(notes.front())->ready);
    kernel.set_process_image("/test");
    assert(kernel.kevent_source_state(notes.front())->filter_flags == process_note_exec);
    auto& process = state.process_kevent_states[pid];
    notes.front().process_exec_generation = process.exec_generation;
    assert(!kernel.kevent_source_state(notes.front())->ready);
    ++process.exit_generation;
    state.note_process_event_transition();
    assert(kernel.kevent_source_state(notes.front())->filter_flags == process_note_exit);
    notes.clear();
    for (unsigned id : { 1U, 2U })
        assert(!kernel.apply_kevent_change(fd, { id, filter_timer, event_add, 0, 5000 }));
    unsigned samples = 0;
    const auto now = state.clock.now();
    state.clock.set_counter_source([&] { ++samples; return now; });
    assert(kernel.collect_ready_kevents(0, fd, 0, 0, WireFormat::Legacy32) == 0);
    assert(samples == 1);
    state.microstackshots.enable(false);
    assert(kernel.can_continue_thread(cpu) && samples == 1);
    const auto shared = kernel.shared_timer_deadline_snapshot();
    cpu.registers()[12] = 20;
    kernel.dispatch(cpu, 0x80);
    assert(kernel.shared_timer_deadline_snapshot().generation == shared.generation);
    state.clock.set_counter_source({});
    kernel.kqueues_.erase(fd);
    VirtualClock clock;
    const auto verified = clock.sample_host_ns();
    clock.advance_to(verified + 1000000000);
    assert(clock.last_verified_host_ns() == verified && clock.last_sampled_now() > verified);
    std::vector<std::uint32_t> buckets;
    WorkqueueQosProbe probe(buckets);
    probe.add_bucket(0x100);
    probe.add_bucket(0x200);
    assert(probe.record_ready(0) && probe.needs_redrive());
    WorkqueueQosProbe single(buckets);
    single.add_bucket(0x100);
    assert(single.record_ready(0) && !single.needs_redrive());
    auto& pthreads = kernel.pthread_runtime_;
    assert(pthreads.register_process({}) && pthreads.open_workqueue(1, 4));
    assert(pthreads.add_worker({ .processor = 9 }));
    kernel.set_thread_scheduling_state_query([](auto, auto) { return XnuThreadState::Waiting; });
    const auto generation = kernel.workqueue_observation_generation_;
    kernel.notify_thread_blocked(9);
    assert(generation == kernel.workqueue_observation_generation_);
    kernel.set_thread_scheduling_state_query({});
    pthreads.prepare_exec();
}

static void check_queued_kevent_redrive(CompatibilityKernel& kernel, AddressSpace& memory)
{
    using namespace darwin::kqueue;
    auto& runtime = kernel.pthread_runtime_;
    assert(runtime.register_process({}) && runtime.open_workqueue(2, 4));
    constexpr unsigned base = 0x30000000, stack = 0x10000;
    assert(memory.map(base, 2 * stack, MemoryPermission::Read | MemoryPermission::Write));
    // Occupy both default-class slots so A must wait in the workqueue.
    for (unsigned i = 0; i < 2; ++i)
        assert(runtime.add_worker({ .processor = i + 1,
            .pthread_address = base + (i + 1) * stack, .stack_bottom = base + i * stack,
            .priority = 1, .thread_class = 0x15 }));
    std::vector<std::uint64_t> delivered;
    kernel.set_thread_state_update_handler([&](auto, auto, auto, auto state) {
        assert(state[5] == 1);
        const auto event = KeventWireFormat(WireFormat::QualityOfService).read(memory, state[3]);
        assert(event);
        delivered.push_back(event->ident);
        return true;
    });
    kernel.set_thread_wake_handler([](auto, auto) { return XnuThreadWakeResult { true }; });
    kernel.set_thread_policy_handler([](auto, auto, auto, auto) { return true; });
    auto& queue = kernel.kqueues_[workqueue_descriptor];
    queue.push_back({ .ident = 1, .filter = filter_user, .flags = event_clear,
        .qos = 0, .user_triggered = true });
    queue.push_back({ .ident = 2, .filter = filter_user, .flags = event_clear, .qos = 0x200 });
    assert(kernel.request_workqueue_kevents(nullptr) && kernel.workqueue_kevent_queued_);
    queue.back().user_triggered = true;
    assert(kernel.request_workqueue_kevents(nullptr) && kernel.workqueue_kevent_deferred_redrive_);
    assert(!kernel.workqueue_kevent_redrive_ && delivered.empty());
    runtime.park_worker(1);
    assert(kernel.service_bsd_workqueue(nullptr));
    assert(delivered == std::vector<std::uint64_t> { 1 });
    assert(kernel.workqueue_kevent_redrive_ && !kernel.workqueue_kevent_deferred_redrive_);
    runtime.park_worker(2);
    assert(kernel.request_workqueue_kevents(nullptr));
    assert((delivered == std::vector<std::uint64_t> { 1, 2 }));
    kernel.set_thread_state_update_handler({});
    kernel.set_thread_wake_handler({});
    kernel.set_thread_policy_handler({});
    kernel.kqueues_.erase(workqueue_descriptor);
    kernel.reset_pthread_runtime();
    assert(kernel.request_workqueue_kevents(nullptr));
    assert(memory.unmap(base, 2 * stack));
}

static void check_socket_stamps(CompatibilityKernel& kernel, Cpu& cpu)
{
    using namespace darwin::kqueue;
    const auto socket = HostSocket::create(HostNetworkPolicy::Loopback, 2, 1, 0).socket;
    const auto fd = kernel.install_host_socket(socket).value();
    constexpr unsigned queue = 80, slot = 5;
    kernel.kqueues_[queue].push_back({ .ident = fd, .filter = filter_read });
    kernel.pending_kevents_[slot].queue_fd = queue;
    kernel.refresh_host_socket_watches(slot);
    const auto stamp = kernel.socket_watch_stamps_.at(slot);
    const auto subscription = kernel.host_socket_watches_.at(slot).front().subscription;
    kernel.refresh_host_socket_watches(slot);
    assert(kernel.host_socket_watches_.at(slot).front().subscription == subscription);
    cpu.registers()[0] = fd;
    cpu.registers()[1] = 42;
    kernel.dispatch_bsd_descriptor_memory(cpu, darwin::syscall::duplicate_to);
    assert(kernel.host_sockets_.at(42) == socket);
    kernel.refresh_host_socket_watches(slot);
    assert(kernel.socket_watch_stamps_.at(slot).sockets > stamp.sockets);
    assert(kernel.release_file_descriptor(42) && kernel.release_file_descriptor(fd));
    kernel.refresh_host_socket_watches(slot);
    assert(!kernel.host_socket_watches_.contains(slot));
    kernel.pending_kevents_.erase(slot);
    kernel.kqueues_.erase(queue);
}

static void check_admission(Output& output)
{
    using namespace runtime_detail;
    RuntimeIndex index;
    Runtime leader, peer;
    const auto initialize = [&](Runtime& runtime, std::uint32_t pid) {
        runtime.memory = std::make_unique<AddressSpace>();
        runtime.kernel = std::make_unique<CompatibilityKernel>(*runtime.memory, output,
            std::filesystem::path {}, DeviceModel::default_model(), std::nullopt,
            LockdownCapabilities {}, std::nullopt, nullptr,
            UserlandHleRegistry::RoutinePolicy::PreferFirmware);
        runtime.kernel->process_.pid = pid;
        index.insert(runtime);
    };
    initialize(leader, 11);
    initialize(peer, 12);
    GuestExecutionCoordinator coordinator(1);
    const auto count = [&](bool interactive) {
        NativeProcessRuntime native(output, 2, false, 2);
        XnuScheduler scheduler(1000, 100, 2);
        for (auto pid : { 11U, 12U })
            for (auto slot : { 0U, 1U })
                assert(scheduler.register_thread({ pid, slot }));
        GuestDispatchPolicy policy;
        std::optional<XnuThreadId> handoff { XnuThreadId { 11, 0 } };
        std::vector<XnuScheduledSlice> batch;
        native.admit(scheduler, coordinator, handoff, policy, {}, index, batch, interactive);
        if (batch.size() == 2)
            assert(batch.back().thread.process == 12);
        return batch.size();
    };
    assert(count(false) == 1);
    assert(count(true) == 1);
    leader.reported_native_runner = peer.reported_native_runner = true;
    assert(count(false) == 1);
    // The leader has a runnable sibling without compute credit. Fall back
    // to another VM even though it also has multiple runnable threads,
    // while keeping interactive UI windows barrier-free.
    leader.native_compute_credits[0] = peer.native_compute_credits[0] = 1;
    assert(count(false) == 2);
    assert(count(true) == 1);
    peer.memory->native_has_writable_aliases_.store(true);
    assert(count(false) == 1);
    peer.memory->native_has_writable_aliases_.store(false);
    leader.memory->native_has_writable_aliases_.store(true);
    assert(count(false) == 1);
}

static void check_panel_preference()
{
    using namespace std::chrono;
    CompatibilityKernel::DisplayVSyncSchedulingSnapshot panel;
    const auto now = steady_clock::now();
    panel.queued_at = now - milliseconds { 11 };
    panel.callback_pending = true;
    panel.callback = 3;
    panel.dependency = 4;
    panel.preceding_receiver = 2;
    const auto choose = [&](std::optional<std::size_t> selected = {}) {
        runtime_detail::NativeProcessRuntime::prefer_panel(panel, 1, now,
            [&](std::uint32_t, std::optional<std::size_t> slot) {
                if (!selected)
                    selected = slot;
            });
        return selected;
    };
    assert(choose(8) == 8); // Client already selected on the shared edge.
    assert(choose() == 2);
    panel.preceding_receiver.reset();
    assert(choose() == 3);
    panel.callback_pending = false;
    assert(choose() == 4);
    panel.queued_at = now - milliseconds { 12 };
    assert(!choose());
    auto& frame = panel.inflight.emplace_back();
    frame.started = now;
    frame.processor = 5;
    assert(choose() == 5);
}

static void check_compute_credits()
{
    using Native = runtime_detail::NativeProcessRuntime;
    assert(Native::compute_credit(0, true, 0, 0) == 2);
    assert(Native::compute_credit(0, false, 1'500'000, 0, false) == 1);
    assert(Native::compute_credit(0, false, 1'500'000, 0, true) == 0);
    assert(Native::compute_credit(2, false, 500'000, 1, false) == 0);
    assert(Native::compute_credit(2, false, 0, 0, true) == 1);
    assert(Native::compute_credit(0, false, 0, 1, false) == 0);
}

int main()
{
    check_compute_credits();
    check_panel_preference();
    check_native_owner();
    check_runnable_indices();
    check_native_ui_fairness();
    using Gate = EventPollGate;
    using Policy = UserlandHleRegistry::RoutinePolicy;
    std::ostringstream log;
    Output output(log);
    check_admission(output);
    auto memory = std::make_unique<AddressSpace>();
    Dynarmic::ExclusiveMonitor monitor { 1 };
    Cpu cpu(0, *memory, monitor);
    auto kernel = std::make_unique<CompatibilityKernel>(*memory, output,
        std::filesystem::path {}, DeviceModel::default_model(), std::nullopt,
        LockdownCapabilities {}, std::nullopt, nullptr, Policy::PreferFirmware);
    check_poll_guards(*kernel, cpu);
    check_queued_kevent_redrive(*kernel, *memory);
    check_socket_stamps(*kernel, cpu);
    check_handoff(*kernel);
    check_namespace_cache(*kernel);
    check_descriptor_interest(*kernel);
    check_reservation(output, *kernel);
    check_shared_pulse(*kernel);
    auto& state = *kernel->shared_state_;
    auto dirty = std::make_shared<Gate::DirtySet>();
    kernel->set_native_thread_execution(true);
    kernel->attach_event_poll_signal(dirty);
    constexpr std::size_t slot = 67;
    kernel->set_event_poll_slot(slot);
    check_workqueue_sources(*kernel);
    assert(kernel->userland_hle_.routine_policy() == Policy::PreferFirmware);
    assert(!kernel->opengles_hle_.jit_draws_);
    runtime_detail::EventPollIndex index;
    auto epoch = kernel->poll_epoch();
    const auto drain = [&] {
        const auto next = kernel->poll_epoch();
        index.begin(*dirty, false, next.io != epoch.io, next.hid != epoch.hid,
            next.file != epoch.file, next.vnode != epoch.vnode,
            next.process != epoch.process, next.fsevents != epoch.fsevents);
        epoch = next;
        return index.next();
    };
    const auto empty = Gate::DirtySet::capacity;
    auto& gate = kernel->poll_gate_;
    // Force a producer between the beginning and CAS of a negative observation.
    gate.begin();
    std::thread([&] { kernel->invalidate_event_poll(); }).join();
    gate.publish(Gate::never, Gate::no_probe, 0);
    assert(gate.due(0, 0) && gate.interested(Gate::File));
    assert(drain() == slot && drain() == empty);

    // A stale shared snapshot must be replaced even on a local cache hit.
    auto shared = kernel->shared_timer_deadline_snapshot();
    state.note_kernel_event_transition();
    const auto now = kernel->current_absolute_time();
    state.process_interval_timers[kernel->process().pid].deadline = now + 1000;
    kernel->note_local_device_timer_transition();
    assert(kernel->service_sibling_devices_if_due(now, shared) == now + 1000);
    assert(shared.generation == state.kernel_event_generation_snapshot());
    state.process_interval_timers.clear();
    kernel->note_local_device_timer_transition();
    assert(!kernel->service_sibling_devices_if_due(now, shared));
    assert(drain() == slot);

    kernel->hid_event_system_hle_.begin_interactive(0);
    assert(dirty->interactive_callbacks == 1);
    kernel->hid_event_system_hle_.finish_interactive(0);
    assert(dirty->interactive_callbacks == 0);
    gate.note_wait();
    assert(dirty->waits_pending.exchange(false));

    auto pair = std::make_shared<SocketPairLifetime>(
        darwin::socket::stream, state.io_object_generation);
    IoObjectGeneration::Mask objects;
    IoObjectGeneration::add_dependency(objects, pair->io_object_id);
    state.io_object_generation->subscribe(kernel->io_subscription_, objects);
    {
        SocketPairOpenDescription endpoint(pair, 0);
        assert(drain() == empty);
    }
    assert(drain() == slot);

    std::vector<std::size_t> candidates;
    const auto poll = [&] {
        kernel->pending_event_poll_candidates(candidates,
            CompatibilityKernel::PollMode::Indexed, false);
        index.record(slot, gate);
    };
    constexpr unsigned port = 73;
    PendingMachReceive receive {};
    receive.receive_object = port;
    receive.observed_queue_generation = state.mach_receive_generation_snapshot(port);
    kernel->pending_mach_receives_.insert_or_assign(receive);
    kernel->refresh_pending_event_processor_locked(0);
    assert(drain() == slot);
    poll();
    assert(candidates.empty() && drain() == empty);
    // A native slice with no guest trap or producer must preserve the
    // certified gate until a subscribed source changes.
    assert(!gate.due(0, 0));
    check_reservation(output, *kernel);
    assert(!gate.due(0, 0) && drain() == empty);
    const auto publication = kernel->pending_event_poll_candidates(candidates,
        CompatibilityKernel::PollMode::Indexed, false);
    assert(publication.outcome != EventDelivery::ProducerRace && candidates.empty());
    state.mach_queue_generation.note_enqueue(port);
    assert(drain() == slot);
    poll();
    assert(candidates.size() == 1 && candidates.front() == 0);
    kernel->pending_mach_receives_.clear();
    kernel->refresh_pending_event_processor_locked(0);

    // A finished head owned by another process keeps our AIO queued without
    // starting a host worker. The owner must still subscribe to file wakes.
    auto head = std::make_shared<FileIoOperation>();
    head->owner = kernel->process().pid + 1;
    head->error = darwin::error::io;
    auto& queue = state.file_io;
    bool woke = false;
    kernel->set_host_file_completion_wake([&] { woke = true; }, true);
    queue.push(head);
    constexpr unsigned fd = 9, address = 0x1234;
    const auto host_fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    assert(host_fd >= 0);
    kernel->file_descriptors_[fd] = "/dev/null";
    auto description = state.advisory_file_locks->open(1, host_fd);
    kernel->regular_file_open_descriptions_[fd] = description;
    auto op = std::make_shared<FileIoOperation>();
    op->owner = kernel->process().pid;
    op->description = description;
    op->description_identifier = description->identifier();
    op->synchronous = false;
    kernel->aio_completions_[address] = { fd, op };
    queue.push(op);
    poll();
    assert(gate.interested(Gate::File));
    drain();
    assert(drain() == empty);
    queue.completion_wake()();
    assert(woke && kernel->poll_epoch().file == epoch.file + 1);
    assert(kernel->poll_epoch().io == epoch.io && drain() == slot);
    kernel->pending_aio_suspends_[0].operations.push_back(op);
    const auto timeout = kernel->current_absolute_time() + 100;
    kernel->pending_aio_suspends_[0].deadline = timeout;
    kernel->note_timer_deadline_transition();
    assert(kernel->timer_deadline_snapshot({ 1, std::nullopt }).deadline == timeout);
    assert(kernel->pending_io_mach_observation_current_locked(0, 0, nullptr));
    assert(!kernel->deliver_pending_aio_suspend(cpu));
    cpu.registers()[0] = fd;
    cpu.registers()[1] = address;
    kernel->dispatch_bsd_aio(cpu, darwin::syscall::aio_cancel);
    assert(op->committed && kernel->poll_epoch().file == epoch.file + 1);
    assert(kernel->poll_epoch().io == epoch.io && drain() == slot);
    assert(kernel->deliver_pending_aio_suspend(cpu));
    queue.pop();
    head->owner = kernel->process().pid;
    queue.push(head);
    const auto local_before = kernel->local_io_event_generation_;
    const auto serviced = kernel->pending_event_poll_candidates(candidates,
        CompatibilityKernel::PollMode::Indexed, false);
    assert(head->committed && kernel->poll_epoch().file == epoch.file + 1);
    assert(kernel->local_io_event_generation_ > local_before);
    assert(serviced.outcome != EventDelivery::ProducerRace && !serviced.retry);
    assert(kernel->published_io_current_locked());
    assert(drain() == slot);

    // A separate negative process knote must wake even without descriptor interest.
    Gate watcher;
    watcher.begin();
    watcher.publish(Gate::never, Gate::no_probe, Gate::Process);
    index.record(1, watcher);
    kernel->exit_process(0);
    assert(kernel->poll_epoch().process == epoch.process + 1);
    assert(drain() == 1 && index.next() == slot);
}
