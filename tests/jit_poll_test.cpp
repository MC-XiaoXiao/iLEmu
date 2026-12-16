// SPDX-License-Identifier: MPL-2.0
#include "foundation/cpu.hpp"
#include "foundation/guest_execution_coordinator.hpp"
#include "foundation/output.hpp"
#include "jit_event_poll.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel.hpp"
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
    const auto selected = [&] {
        index.begin(*dirty, false, false, false, false, false, false, false);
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

    // POSIX semaphores have no Mach object generation to subscribe to.
    kernel->wait_on_semaphore_object(
        cpu, 0, { }, { }, true, 0, { }, std::make_shared<SemaphoreState>());
    kernel->refresh_pending_event_processor_locked(0);
    assert(!kernel->pending_io_mach_observation_current_locked(
        0, state.mach_queue_generation_snapshot()));
    assert(kernel->abort_thread(cpu, true, false));
}
