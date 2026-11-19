#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "kernel/kevent_wire.hpp"
#include <dynarmic/interface/exclusive_monitor.h>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <sstream>
#include <thread>

int main()
{
    using namespace ilemu;
    using namespace darwin::kqueue;
    const std::filesystem::path fixture {"build/validation/workqueue-rootfs"};
    std::filesystem::create_directories(fixture);
    AddressSpace memory;
    assert(memory.map(0x1000U, 0x80000U, MemoryPermission::Read | MemoryPermission::Write));
    std::ostringstream text; Output output {text};
    CompatibilityKernel kernel {memory, output, fixture, DeviceModel::default_model(),
        true, {}, resolve_darwin_configuration(fixture, "10A405")};
    Dynarmic::ExclusiveMonitor monitor {4U};
    Cpu caller {3U, memory, monitor};
    std::array<XnuThreadState, 3> states;
    struct Upcall { std::uint32_t processor; KeventValue event; };
    std::vector<Upcall> upcalls;
    const KeventWireFormat wire {WireFormat::QualityOfService};
    kernel.thread_state_update_handler_ = [&](auto, auto processor, auto, auto state) {
        assert(processor < states.size());
        assert(state[5] == 1U);
        upcalls.push_back({processor, *wire.read(memory, state[3])});
        return true;
    };
    kernel.thread_wake_handler_ = [&](auto, auto processor) {
        states[processor] = XnuThreadState::Runnable;
        return XnuThreadWakeResult {.handled = true};
    };
    kernel.thread_scheduling_state_query_ = [&](auto, auto processor) {
        return std::optional {states[processor]};
    };
    const auto reset = [&] {
        kernel.reset_pthread_runtime();
        kernel.files_.clear_workqueue();
        upcalls.clear();
        states.fill(XnuThreadState::Waiting);
        assert(kernel.pthread_runtime_.register_process({0x1001U, 0x1001U, 256U}));
        assert(kernel.pthread_runtime_.open_workqueue(1U, 4U));
        for (std::uint32_t processor = 0; processor < 3U; ++processor)
            assert(kernel.pthread_runtime_.add_worker({
                .processor = processor, .port_name = processor + 100U,
                .pthread_address = 0x20000U + processor * 0x20000U,
                .stack_bottom = 0x1000U + processor * 0x20000U,
                .idle = true}));
        kernel.files_.ensure<&KernelSharedState::KqueueBackend::queue>(workqueue_descriptor);
        assert(kernel.request_workqueue_kevents(nullptr));
    };
    const auto change = [&](std::uint64_t ident, std::int16_t filter,
                            std::uint16_t flags, std::uint32_t fflags = 0U,
                            std::int64_t data = 0, std::uint32_t qos = 0U) {
        assert(kernel.apply_kevent_change(workqueue_descriptor,
            {ident, filter, flags, fflags, data, 0x1234U, {}, qos}) == 0U);
    };
    const auto pump = [&] {
        HostSocketEvents::instance().commit();
        kernel.service_host_wait_completions();
        const auto deadline = kernel.workqueue_kevent_deadline();
        if (kernel.workqueue_kevent_redrive_ ||
            (deadline && kernel.shared_state_->clock.now() >= *deadline))
            assert(kernel.request_workqueue_kevents(nullptr));
    };
    const auto until = [&](auto predicate) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds {5};
        do {
            pump(); if (predicate()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds {1});
        } while (std::chrono::steady_clock::now() < end);
        assert(false);
    };

    // A source event is delivered once. An occupied bucket retains readiness
    // until its worker blocks, when a second worker takes the pending knote.
    reset();
    change(70U, filter_user, event_add | event_clear); pump();
    assert(upcalls.empty() && !kernel.workqueue_kevent_redrive_);
    const auto generation = kernel.local_timer_deadline_generation_;
    IoEventSource unrelated; unrelated.bind(kernel.shared_state_->io_events);
    unrelated.signal(); pump(); assert(!kernel.workqueue_kevent_redrive_);
    assert(kernel.local_timer_deadline_generation_ == generation);
    change(70U, filter_user, 0U, user_note_trigger); pump();
    assert(upcalls.size() == 1U && upcalls[0].event.ident == 70U);
    pump(); pump(); assert(upcalls.size() == 1U && !kernel.workqueue_kevent_redrive_);
    change(70U, filter_user, 0U, user_note_trigger); pump();
    assert(upcalls.size() == 1U);
    states[upcalls[0].processor] = XnuThreadState::Waiting;
    kernel.notify_thread_blocked(upcalls[0].processor);
    assert(upcalls.size() == 2U && upcalls[1].processor != upcalls[0].processor);
    pump(); assert(upcalls.size() == 2U);

    // A timer contributes exactly its next actual deadline, and an active
    // bucket contributes none until the worker releases the slot.
    reset();
    change(80U, filter_timer, event_add, timer_note_nanoseconds, 1000000);
    pump(); const auto deadline = *kernel.workqueue_kevent_deadline();
    const auto timer_generation = kernel.local_timer_deadline_generation_;
    pump(); assert(kernel.local_timer_deadline_generation_ == timer_generation);
    kernel.shared_state_->clock.advance_to(deadline); pump();
    assert(upcalls.size() == 1U && upcalls[0].event.ident == 80U);
    assert(!kernel.workqueue_kevent_deadline());
    kernel.shared_state_->clock.advance_to(deadline + 5000000U); pump();
    assert(upcalls.size() == 1U);
    states[upcalls[0].processor] = XnuThreadState::Waiting;
    kernel.notify_thread_blocked(upcalls[0].processor);
    assert(upcalls.size() == 2U);
    change(80U, filter_timer, event_delete); pump();
    assert(!kernel.workqueue_kevent_deadline());

    // An occupied bucket cannot hide a later timer in another bucket.
    // Replacing its QoS also moves the deadline out of the previous index.
    reset();
    // The legacy contract gives both buckets the same worker class.
    assert(kernel.pthread_runtime_.set_target_concurrency(1U, 2U));
    change(82U, filter_timer, event_add, timer_note_nanoseconds, 1000000);
    change(83U, filter_timer, event_add, timer_note_nanoseconds, 3000000, 0x0400U);
    auto& timed_queue = kernel.files_.require<&KernelSharedState::KqueueBackend::queue>(workqueue_descriptor);
    const auto second_deadline = *timed_queue.find({83U, filter_timer, false, 0U})->timer->deadline();
    pump();
    kernel.shared_state_->clock.advance_to(*kernel.workqueue_kevent_deadline()); pump();
    assert(upcalls.size() == 1U && upcalls[0].event.ident == 82U);
    assert(kernel.workqueue_kevent_deadline() == second_deadline);
    kernel.shared_state_->clock.advance_to(second_deadline); pump();
    assert(upcalls.size() == 2U && upcalls[1].event.ident == 83U);
    assert(!kernel.workqueue_kevent_deadline());
    change(83U, filter_timer, event_add, timer_note_nanoseconds, 3000000);
    pump(); assert(!kernel.workqueue_kevent_deadline());
    assert(!timed_queue.next_deadline([](auto bucket) { return bucket == 0x0400U; }));
    change(82U, filter_timer, event_delete);
    change(83U, filter_timer, event_delete); pump();
    assert(!timed_queue.next_deadline());

    // A nested kqueue's timer deadline follows the workqueue source graph.
    reset();
    caller.registers().fill(0); kernel.dispatch_bsd_kqueue(caller, 362U);
    const auto nested = caller.registers()[0];
    assert(kernel.apply_kevent_change(nested,
        {90U, filter_timer, event_add | event_one_shot,
            timer_note_nanoseconds, 1000000, 0}) == 0U);
    change(nested, filter_read, event_add | event_clear); pump();
    kernel.shared_state_->clock.advance_to(*kernel.workqueue_kevent_deadline()); pump();
    assert(upcalls.size() == 1U && upcalls[0].event.ident == nested);
    assert(!kernel.workqueue_kevent_deadline());
    assert(kernel.collect_ready_kevents(3U, nested, 0x1000U, 1U,
        WireFormat::Legacy32) == 1U);
    states[upcalls[0].processor] = XnuThreadState::Waiting;
    kernel.notify_thread_blocked(upcalls[0].processor);
    assert(kernel.apply_kevent_change(nested,
        {90U, filter_timer, event_add, timer_note_nanoseconds, 1000000, 0}) == 0U);
    pump(); assert(kernel.workqueue_kevent_deadline());
    kernel.shared_state_->clock.advance_to(*kernel.workqueue_kevent_deadline()); pump();
    assert(upcalls.size() == 2U && upcalls[1].event.ident == nested);
    assert(kernel.collect_ready_kevents(3U, nested, 0x1000U, 1U,
        WireFormat::Legacy32) == 1U);
    states[upcalls[1].processor] = XnuThreadState::Waiting;
    kernel.notify_thread_blocked(upcalls[1].processor);
    // Consuming the child timer publishes its next deadline through the link.
    assert(kernel.workqueue_kevent_deadline());

    // The host's initial negative sample establishes the subscription without
    // an upcall. A datagram arriving later drives the same subscription.
    reset();
    const auto make_host = [] {
        auto socket = HostSocket::create(HostNetworkPolicy::Loopback, 2U, 2U, 0U).socket;
        assert(socket); std::vector<std::byte> address(16);
        address[0] = std::byte {16}; address[1] = std::byte {2};
        address[4] = std::byte {127}; address[7] = std::byte {1};
        assert(socket->bind(address).status == HostSocketStatus::Success);
        return socket;
    };
    auto receiver = make_host(), sender = make_host();
    const auto fd = *kernel.install_host_socket(receiver);
    change(fd, filter_read, event_add | event_clear);
    until([&] {
        auto& queue = kernel.files_.require<&KernelSharedState::KqueueBackend::queue>(workqueue_descriptor);
        return !queue.links(*queue.begin()).subscriptions.empty();
    });
    assert(upcalls.empty());
    const std::array packet {std::byte {'x'}};
    assert(sender->send(packet, receiver->local_address().address).status == HostSocketStatus::Success);
    until([&] {return upcalls.size() == 1U;});
    assert(upcalls[0].event.ident == fd);
    assert(kernel.release_file_descriptor(fd)); pump();
    assert(kernel.workqueue_socket_watches_.empty());
    kernel.retire_waits();
    assert(kernel.workqueue_kevent_wait_.result == WaitResult::None);
    std::filesystem::remove_all(fixture);
}
