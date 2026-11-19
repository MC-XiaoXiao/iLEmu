#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "kernel/kevent_wire.hpp"
#include "kernel/mach_scheduler_abi.hpp"
#include <dynarmic/interface/exclusive_monitor.h>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>

int main()
{
    using namespace ilemu;
    using namespace darwin::kqueue;
    // Nested runtime callbacks share one table transaction. Host readers
    // cannot take the table lock until its change-published view is ready.
    {
        KernelSharedState table { DarwinGeneration::Ios6 };
        const auto before = table.process_display_snapshot.load();
        {
            const ProcessTableBoundary outer { table };
            table.processes[42].executable_path = "/test";
            table.mark_process_display_snapshot_dirty_locked();
            {
                const ProcessTableBoundary callback { table };
                assert(ProcessTableBoundary::owns(table));
            }
            assert(table.process_display_snapshot.load() == before);
            std::thread host_reader { [&] {
                assert(!ProcessTableBoundary::owns(table));
                assert(!table.process_table_mutex.try_lock());
                assert(table.process_display_snapshot.load() == before);
            } };
            host_reader.join();
        }
        const auto published = table.process_display_snapshot.load();
        assert(published != before && published->at(42).executable_path == "/test");
        { const ProcessTableBoundary unchanged { table }; }
        assert(table.process_display_snapshot.load() == published);
    }
    const auto fixture = std::filesystem::path {"build/validation/multiplex-rootfs"};
    std::filesystem::create_directories(fixture);
    AddressSpace memory;
    assert(memory.map(0x1000U, 0x9000U, MemoryPermission::Read | MemoryPermission::Write));
    std::ostringstream text; Output output {text};
    CompatibilityKernel kernel {memory, output, fixture, DeviceModel::default_model(),
        true, {}, resolve_darwin_configuration(fixture, "10A405")};
    Dynarmic::ExclusiveMonitor monitor {3U};
    Cpu a {0U, memory, monitor}, b {1U, memory, monitor}, c {2U, memory, monitor};
    const auto check = [](Cpu& cpu, std::uint32_t count, std::uint32_t error = 0U) {
        assert(((cpu.cpsr() & 0x20000000U) != 0) == (error != 0));
        assert(cpu.registers()[0] == (error ? error : count));
    };
    const auto waiting = [&](Cpu& cpu) {
        return kernel.thread_wait_kind(cpu.processor_id()) != WaitKind::None &&
            kernel.thread_waits_[cpu.processor_id()]->result == WaitResult::Waiting;
    };
    const auto finish = [&](Cpu& cpu, std::uint32_t count, std::uint32_t error = 0U) {
        if (kernel.thread_wait_kind(cpu.processor_id()) != WaitKind::None)
            assert(kernel.complete_thread_wait(cpu));
        check(cpu, count, error);
        assert(kernel.thread_wait_kind(cpu.processor_id()) == WaitKind::None);
    };
    const auto pump = [&] {
        HostSocketEvents::instance().commit(); kernel.service_host_wait_completions();
    };
    const auto until = [&](auto predicate) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds {5};
        do {
            pump(); if (predicate()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds {1});
        } while (std::chrono::steady_clock::now() < deadline);
        assert(false);
    };
    const auto pair = [&] {
        c.registers().fill(0); c.registers()[0] = 1U; c.registers()[1] = 1U;
        c.registers()[3] = 0x1000U;
        kernel.dispatch_bsd_socket(c, darwin::syscall::socket_pair); check(c, 0);
        return std::pair {*memory.read32(0x1000U), *memory.read32(0x1004U)};
    };
    const auto send = [&](std::uint32_t fd) {
        assert(memory.write8(0x5000U, 'x'));
        c.registers().fill(0); c.registers()[0] = fd; c.registers()[1] = 0x5000U;
        c.registers()[2] = 1U; kernel.dispatch_bsd_socket(c, darwin::syscall::send_to); check(c, 1U);
    };
    const auto drain = [&](std::uint32_t fd) {
        c.registers().fill(0); c.registers()[0] = fd; c.registers()[1] = 0x5000U;
        c.registers()[2] = 1U;
        kernel.dispatch_bsd_descriptor_memory(c, darwin::syscall::read); check(c, 1U);
    };
    const auto poll_entry = [&](std::uint32_t slot, std::int32_t fd, std::uint16_t events) {
        assert(memory.write32(0x2000U + slot * 8U, static_cast<std::uint32_t>(fd)));
        assert(memory.write16(0x2004U + slot * 8U, events));
        assert(memory.write16(0x2006U + slot * 8U, 0xaaaaU));
    };
    const auto poll = [&](Cpu& cpu, std::uint32_t count, std::int32_t timeout) {
        cpu.clear_halt(); cpu.registers().fill(0); cpu.registers()[0] = 0x2000U;
        cpu.registers()[1] = count; cpu.registers()[2] = static_cast<std::uint32_t>(timeout);
        kernel.dispatch_bsd_events(cpu, darwin::syscall::poll);
    };
    const auto select = [&](Cpu& cpu, std::uint32_t count, std::uint32_t rd,
                            std::uint32_t wr, std::uint32_t ex, bool zero = false,
                            bool pselect = false) {
        assert(memory.write32(0x3000U, rd)); assert(memory.write32(0x3100U, wr));
        assert(memory.write32(0x3200U, ex)); assert(memory.write64(0x3300U, 0));
        cpu.clear_halt(); cpu.registers().fill(0); cpu.registers()[0] = count;
        cpu.registers()[1] = 0x3000U; cpu.registers()[2] = 0x3100U;
        cpu.registers()[3] = 0x3200U; cpu.registers()[4] = zero ? 0x3300U : 0U;
        cpu.registers()[5] = pselect ? 0x3400U : 0U;
        kernel.dispatch_bsd_select(cpu, pselect ? 394U : 93U);
    };
    const auto queue = [&] {
        c.registers().fill(0); kernel.dispatch_bsd_kqueue(c, 362U);
        assert(!(c.cpsr() & 0x20000000U)); return c.registers()[0];
    };
    const auto change = [&](std::uint32_t fd, std::uint64_t ident, std::int16_t filter,
                            std::uint16_t flags, std::uint32_t fflags = 0U, std::int64_t data = 0) {
        assert(kernel.apply_kevent_change(fd, {ident, filter, flags, fflags, data, 0x1234U}) == 0U);
    };
    const auto kevent = [&](Cpu& cpu, std::uint32_t fd, bool zero = false,
                            std::uint32_t timeout = 0U) {
        assert(memory.write64(0x3300U, 0));
        cpu.clear_halt(); cpu.registers().fill(0); cpu.registers()[0] = fd;
        cpu.registers()[3] = 0x4000U; cpu.registers()[4] = 4U;
        cpu.registers()[5] = zero ? 0x3300U : timeout;
        kernel.dispatch_bsd_kqueue(cpu, 363U);
    };
    const KeventWireFormat wire {WireFormat::Legacy32};

    // Import all fdsets before copyout, including aliased input/output buffers.
    auto [fd, writer] = pair(); assert(fd < 32U);
    select(a, fd + 1U, 1U << fd, 0, 0); assert(waiting(a));
    assert(memory.write32(0x3000U, 0)); send(writer); pump();
    assert(!waiting(a)); assert(memory.read32(0x3000U) == 0U);
    finish(a, 1); assert(memory.read32(0x3000U) == (1U << fd)); drain(fd);
    select(a, 32U, 0, 0, 1U << 31U, true); finish(a, 0, 9U);
    assert(memory.write32(0x3000U, 1U << fd));
    a.registers().fill(0); a.registers()[0] = fd + 1U;
    a.registers()[1] = a.registers()[2] = 0x3000U;
    kernel.dispatch_bsd_select(a, 93U); finish(a, 1);
    assert(memory.read32(0x3000U) == (1U << fd));

    // Selected output wins close, fd reuse and signal; selection never re-probes.
    select(a, fd + 1U, 1U << fd, 0, 0); send(writer); pump(); assert(!waiting(a));
    assert(kernel.release_file_descriptor(fd));
    auto [replacement, replacement_writer] = pair(); assert(replacement == fd);
    assert(kernel.interrupt_thread_wait(a, false)); check(a, 1U);
    assert(memory.read32(0x3000U) == (1U << fd));
    fd = replacement; writer = replacement_writer;
    select(a, fd + 1U, 1U << fd, 0, 0); assert(kernel.release_file_descriptor(fd));
    auto reused = pair(); assert(reused.first == fd); finish(a, 0, 9U);
    fd = reused.first; writer = reused.second;

    // Poll saves input fd/events and returns one entry per ready descriptor.
    poll_entry(0, fd, darwin::poll::in); poll_entry(1, -1, darwin::poll::in);
    poll(a, 2, -1); assert(waiting(a));
    assert(memory.write32(0x2000U, 999U)); send(writer); pump(); finish(a, 1U);
    assert(memory.read16(0x2006U) == darwin::poll::in);
    assert(memory.read16(0x200eU) == 0U); drain(fd);
    poll_entry(0, fd, darwin::poll::in); poll(a, 1, -1);
    assert(kernel.release_file_descriptor(fd)); reused = pair(); assert(reused.first == fd);
    pump(); finish(a, 1); assert(memory.read16(0x2006U) == darwin::poll::invalid);
    fd = reused.first; writer = reused.second;
    poll_entry(0, 999U, darwin::poll::in); poll_entry(1, -1, darwin::poll::in);
    poll(a, 2, 0); finish(a, 1); assert(memory.read16(0x2006U) == darwin::poll::invalid);

    // Two multiplex waiters observe a stream change without consuming bytes.
    select(a, fd + 1U, 1U << fd, 0, 0); poll_entry(0, fd, darwin::poll::in);
    poll(b, 1, -1); send(writer); pump(); assert(!waiting(a) && !waiting(b));
    finish(a, 1); finish(b, 1); drain(fd);
    assert(kernel.socket_descriptor_waiters_.empty());

    // Temporary pselect masks are restored on timeout and interruption.
    kernel.signal_state_.initialize(0U, 0x400U); assert(memory.write32(0x3400U, 0x200U));
    select(a, fd + 1U, 1U << fd, 0, 0, false, true);
    assert(kernel.signal_state_.mask(0U) == 0x200U);
    assert(kernel.interrupt_thread_wait(a, true)); check(a, 0, 4);
    assert(kernel.signal_state_.mask(0U) == 0x400U);
    select(a, fd + 1U, 1U << fd, 0, 0, true, true); finish(a, 0);
    assert(kernel.signal_state_.mask(0U) == 0x400U);

    // Syscall deadlines and knote source deadlines are independent.
    poll_entry(0, fd, darwin::poll::in); poll(a, 1, 5);
    auto deadline = *kernel.thread_waits_[0U]->deadline;
    kernel.shared_state_->clock.advance_to(deadline - 1U);
    assert(!kernel.service_pending_events());
    kernel.shared_state_->clock.advance_to(deadline);
    assert(kernel.service_pending_events() == a.processor_id());
    assert(kernel.next_ready_event() == a.processor_id());
    assert(kernel.deliver_pending_event(a));
    check(a, 0); assert(memory.read16(0x2006U) == 0U);
    assert(!kernel.next_ready_event());
    const auto q = queue();
    change(q, 77, filter_timer, event_add | event_one_shot, timer_note_nanoseconds, 1000);
    kevent(a, q); deadline = *kernel.thread_waits_[0]->deadline;
    kernel.shared_state_->clock.advance_to(deadline); kernel.expire_thread_waits(deadline);
    finish(a, 1); assert(wire.read(memory, 0x4000U)->ident == 77U);
    assert(kernel.files_.require<&KernelSharedState::KqueueBackend::queue>(q).empty());

    // User, proc, nested kqueue and host topology changes publish their object.
    change(q, 80, filter_user, event_add | event_clear);
    kevent(a, q); assert(waiting(a));
    change(q, 80, filter_user, 0, user_note_trigger); pump(); finish(a, 1);
    for (int i = 0; i < 3; ++i) pump();
    assert(!kernel.shared_state_->io_events->pending());
    kevent(a, q, true); finish(a, 0);
    const auto nested = queue(); change(nested, q, filter_read, event_add);
    kevent(a, nested); change(q, 80, filter_user, 0, user_note_trigger);
    pump(); finish(a, 1); assert(wire.read(memory, 0x4000U)->ident == q);
    kevent(b, q, true); finish(b, 1);
    change(q, 42, filter_process, event_add | event_clear, process_note_exec);
    kevent(a, q); assert(waiting(a));
    auto& proc = kernel.shared_state_->process_kevent_states[42U];
    ++proc.exec_generation; proc.events.signal(); pump(); finish(a, 1);
    assert(wire.read(memory, 0x4000U)->filter == filter_process);
    kevent(a, nested); assert(waiting(a));
    assert(kernel.release_file_descriptor(q)); pump(); assert(waiting(a));
    assert(kernel.files_.require<&KernelSharedState::KqueueBackend::queue>(nested).empty()); kernel.cancel_thread_wait(0U);
    kevent(a, nested); assert(kernel.release_file_descriptor(nested)); finish(a, 0, 9);

    // Negative host samples complete poll(0), then a positive edge on the same
    // resource version wakes an infinite poll without periodic re-scanning.
    const auto make_host = [] {
        auto socket = HostSocket::create(HostNetworkPolicy::Loopback, 2U, 2U, 0U).socket;
        assert(socket); std::vector<std::byte> address(16);
        address[0] = std::byte {16}; address[1] = std::byte {2};
        address[4] = std::byte {127}; address[7] = std::byte {1};
        assert(socket->bind(address).status == HostSocketStatus::Success); return socket;
    };
    const auto host = make_host(), second_host = make_host(), sender = make_host();
    const auto host_fd = *kernel.install_host_socket(host);
    const auto second_fd = *kernel.install_host_socket(second_host);
    poll_entry(0, host_fd, darwin::poll::in); poll_entry(1, second_fd, darwin::poll::in);
    poll(a, 2, 0); until([&] {return !waiting(a);}); finish(a, 0);
    poll(a, 2, -1); until([&] {
        const auto& pending = std::get<CompatibilityKernel::PendingMultiplex>(kernel.thread_waits_[0]->continuation);
        return std::ranges::all_of(pending.watches, [](const auto& w) {return w.subscription->sampled();});
    });
    assert(waiting(a)); const auto packet = std::array {std::byte {'h'}};
    assert(sender->send(packet, host->local_address().address).status == HostSocketStatus::Success);
    until([&] {return !waiting(a);});
    assert(kernel.release_file_descriptor(host_fd)); finish(a, 1);
    assert(memory.read16(0x2006U) == darwin::poll::in);
    const auto queue_fd = queue(); change(queue_fd, second_fd, filter_read, event_add);
    kevent(a, queue_fd); change(queue_fd, second_fd, filter_read, event_disable); pump();
    assert(waiting(a));
    change(queue_fd, second_fd, filter_write, event_add | event_one_shot);
    until([&] {return !waiting(a);}); finish(a, 1);
    assert(wire.read(memory, 0x4000U)->filter == filter_write);
    poll_entry(0, second_fd, darwin::poll::in); poll(a, 1, -1);
    const auto generation = kernel.thread_waits_[0]->generation;
    kernel.cancel_thread_wait(0U); poll(a, 1, -1);
    kernel.host_completions_->publish({0U, generation}); pump(); assert(waiting(a));
    kernel.cancel_thread_wait(0U); assert(kernel.socket_descriptor_waiters_.empty());
    // Vnode notifications are bound to their path, then consumed by EV_CLEAR.
    const auto vnode_queue = queue();
    const auto vnode_path = std::filesystem::absolute(fixture / "watched");
    { std::ofstream file {vnode_path}; file << "a"; }
    const auto vnode_fd = *kernel.allocate_file_descriptor();
    kernel.files_.ensure<&KernelSharedState::VnodeBackend::path>(vnode_fd) = vnode_path;
    change(vnode_queue, vnode_fd, filter_vnode, event_add | event_clear,
        vnode_note_write | vnode_note_extend);
    kevent(a, vnode_queue); assert(waiting(a));
    { std::ofstream file {vnode_path, std::ios::app}; file << "b"; }
    static_cast<void>(kernel.shared_state_->guest_file_generation_registry->publish(
        vnode_path, GuestFileMutationKind::Write));
    pump(); finish(a, 1);
    auto vnode_event = *wire.read(memory, 0x4000U);
    assert(vnode_event.ident == vnode_fd && (vnode_event.filter_flags & vnode_note_write));
    kevent(a, vnode_queue, true); finish(a, 0);

    // Port-set topology changes and member queue messages drive Mach knotes.
    auto& state = *kernel.shared_state_;
    const auto object = state.allocate_mach_object(), set_object = state.allocate_mach_object();
    assert(state.mach_port_objects.create(object, kernel.process_.pid));
    assert(state.create_mach_port_set_locked(set_object));
    const auto name = *state.mach_namespaces.copyout(kernel.process_.pid, object,
        xnu::ipc::type_mask(xnu::ipc::Right::Receive));
    const auto set_name = *state.mach_namespaces.copyout(kernel.process_.pid, set_object,
        xnu::ipc::type_mask(xnu::ipc::Right::PortSet));
    const auto mach_queue = queue();
    change(mach_queue, set_name, filter_mach_port, event_add | event_clear);
    kevent(a, mach_queue); assert(waiting(a));
    MachMessage message;
    message.bytes.resize(24U); message.destination = object;
    state.enqueue_mach_message_locked(object, std::move(message)); pump(); assert(waiting(a));
    assert(state.insert_mach_port_set_member_locked(set_object, object));
    pump(); finish(a, 1); assert(wire.read(memory, 0x4000U)->data == name);
    kevent(a, mach_queue, true); finish(a, 1);
    assert(state.mach_queue_locked(object)->select(
        PendingMachReceive { }, state.clock.now()));
    state.note_mach_message_dequeued_locked(object);
    kevent(a, mach_queue); assert(waiting(a));
    message = {}; message.bytes.resize(24U); message.destination = object;
    state.enqueue_mach_message_locked(object, std::move(message));
    pump(); finish(a, 1); assert(wire.read(memory, 0x4000U)->data == name);
    assert(state.mach_queue_locked(object)->select(
        PendingMachReceive { }, state.clock.now()));
    state.note_mach_message_dequeued_locked(object);
    assert(state.extract_mach_port_set_member_locked(set_object, object)); pump();
    change(mach_queue, name, filter_mach_port, event_add | event_one_shot);
    kevent(a, mach_queue); assert(waiting(a));
    message = {}; message.bytes.resize(24U); message.destination = object;
    state.enqueue_mach_message_locked(object, std::move(message)); pump(); finish(a, 1);
    assert(wire.read(memory, 0x4000U)->ident == name);
    // Ulock owner and targeted wake resolve Send capabilities in this task's
    // namespace. They need no device transaction lock; stale names and a
    // Receive-only name must not become thread identities.
    const auto owner_object = state.allocate_mach_object();
    const auto waiter_object = state.allocate_mach_object();
    assert(state.mach_port_objects.create(owner_object));
    assert(state.mach_port_objects.create(waiter_object));
    state.task_thread_port_objects.set(kernel.process_.pid, 1U, owner_object);
    state.task_thread_port_objects.set(kernel.process_.pid, 0U, waiter_object);
    const auto owner_name = *state.mach_namespaces.copyout(kernel.process_.pid,
        owner_object, xnu::ipc::type_mask(xnu::ipc::Right::Send));
    const auto waiter_name = *state.mach_namespaces.copyout(kernel.process_.pid,
        waiter_object, xnu::ipc::type_mask(xnu::ipc::Right::Send));
    const auto ulock = [&](Cpu& cpu, bool wait, std::uint32_t value) {
        cpu.clear_halt(); cpu.registers().fill(0U);
        cpu.registers()[0] = wait ? 2U : 2U | 0x200U;
        cpu.registers()[1] = 0x6000U; cpu.registers()[2] = value;
        kernel.dispatch_bsd_ulock(cpu, wait ? 515U : 516U);
    };
    assert(memory.write32(0x6000U, owner_name & ~3U));
    {
        const ProcessTableBoundary boundary {state};
        const std::lock_guard device_lock {state.mach_mutex};
        ulock(a, true, owner_name & ~3U); assert(waiting(a));
        ulock(c, false, waiter_name); check(c, 0U);
        finish(a, 0U);
        c.registers().fill(0U); c.registers()[0] = owner_name;
        kernel.dispatch_mach_scheduler_trap(c,
            darwin::mach::scheduler::thread_switch_trap);
        assert(kernel.scheduler_handoffs_.at(2U).thread == 1U);
        assert(state.mach_namespaces.destroy_name(kernel.process_.pid, owner_name));
        ulock(a, true, owner_name & ~3U); check(a, 0U, 105U);
        const auto receive_name = *state.mach_namespaces.copyout(kernel.process_.pid,
            owner_object, xnu::ipc::type_mask(xnu::ipc::Right::Receive));
        assert(memory.write32(0x6000U, receive_name & ~3U));
        ulock(a, true, receive_name & ~3U); check(a, 0U, 105U);
    }
    // An abort AST belongs to its target even before that thread publishes
    // its entry's continuation. Another thread's SVC return cannot consume it.
    assert(!kernel.abort_thread(a, false, true));
    assert(kernel.thread_abort_pending(0U) && !kernel.thread_abort_pending(1U));
    kernel.complete_svc_return(b);
    assert(kernel.thread_abort_pending(0U));
    poll_entry(0U, fd, darwin::poll::in); poll(a, 1U, -1);
    assert(waiting(a));
    kernel.complete_svc_return(a);
    check(a, 0U, darwin::error::interrupted);
    assert(!kernel.thread_abort_pending(0U) && !waiting(a));
    kernel.retire_thread_continuations(0U);
    assert(!kernel.thread_abort_pending(0U));
    kernel.retire_waits(); std::filesystem::remove_all(fixture);
}
