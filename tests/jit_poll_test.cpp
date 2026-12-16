// SPDX-License-Identifier: MPL-2.0
#include "foundation/cpu.hpp"
#include "foundation/guest_execution_coordinator.hpp"
#include "foundation/output.hpp"
#include "jit_event_poll.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_psynch_runtime.hpp"
#include "kernel/kernel.hpp"
#include "kernel/kevent_wire.hpp"
#include "mach/guest_dispatch_policy.hpp"
#include "mach/support.hpp"

#include <cassert>
#include <iostream>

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
}

int main()
{
    exclusive_migration();
    dispatch_priority();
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
        kernel->pending_event_poll_candidates(
            candidates, CompatibilityKernel::PollMode::Jit, false);
        index.record(0, kernel->event_poll_gate());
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
        assert(!kernel->deliver_pending_event(cpu));
        assert(selected());
        poll();
        assert(candidates.empty());
        assert(!selected());
        state.note_io_event_transition();
        assert(!selected(true));
    };
    const auto complete = [&](std::uint32_t expected) {
        assert(selected());
        poll();
        assert(candidates == std::vector<std::size_t> { 0 });
        cpu.registers()[0] = ~0U;
        assert(kernel->deliver_pending_event(cpu));
        assert(cpu.registers()[0] == expected);
    };
    // Race a remote signal against subscription, before any prior object
    // subscription exists. Delay the scheduler callback and IO notification.
    kernel->wait_on_semaphore_object(cpu, object, { }, { }, false, local);
    kernel->refresh_pending_event_processor_locked(0);
    poll();
    assert(!kernel->deliver_pending_event(cpu));
    {
        std::lock_guard lock { state.mach_mutex };
        assert(other->signal_semaphore_object_locked(
                   object, false, true, nullptr, nullptr) == 0);
    }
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
    assert(!kernel->deliver_pending_event(cpu));
    assert(selected());
    poll();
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
        assert(!kernel->deliver_pending_event(cpu));
        assert(selected());
        poll();
        assert(candidates.empty() && !selected());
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
        assert(kernel->deliver_pending_event(cpu));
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

    // POSIX semaphores have no Mach object generation to subscribe to.
    kernel->wait_on_semaphore_object(
        cpu, 0, { }, { }, true, 0, { }, std::make_shared<SemaphoreState>());
    kernel->refresh_pending_event_processor_locked(0);
    assert(!kernel->pending_io_mach_observation_current_locked(
        0, state.mach_queue_generation_snapshot()));
    assert(kernel->abort_thread(cpu, true, false));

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
    assert(!kernel->deliver_pending_event(cpu));
    assert(selected());
    poll();
    sibling.registers()[0] = port;
    kernel->dispatch_mach_semaphore_trap(sibling, 33);
    complete(darwin::mach::success);
    assert(selected());
    poll();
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
