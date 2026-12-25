/* SPDX-License-Identifier: MPL-2.0 */
// Exercise LP64 workqueue requests and thread-context reuse without firmware.
#include "arm64_thread_contexts.hpp"
#include "arm64_wait_index.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/output.hpp"
#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <filesystem>
#include <iostream>
#include <limits>

using namespace ilemu;

static void check_wait_index()
{
    runtime_detail::Arm64WaitIndex waits;
    waits.update(1, { .host = true }, 50);
    waits.update(2, {}, 25);
    waits.update(3, {}, {});
    assert(waits.sources.size() == 1 && waits.sources.contains(1));
    assert(waits.deadlines.keys_due(24).empty());
    assert(waits.deadlines.keys_due(25) == std::vector<std::uint32_t> { 2 });
    waits.update(8, {}, 25);
    waits.update(6, {}, 25);
    waits.update(9, {}, 49);
    std::vector<std::uint32_t> due;
    waits.deadlines.for_each_due(49, [&](auto pid) { due.push_back(pid); });
    assert((due == std::vector<std::uint32_t> { 2, 6, 8, 9 }));
    assert(waits.deadlines.keys_due(49) == due && waits.deadlines.next_deadline() == 25);
    for (auto pid : { 6U, 8U, 9U })
        waits.update(pid, {}, {});
    waits.update(2, {}, 90);
    assert(waits.deadlines.next_deadline() == 50);
    waits.update(1, {}, {});
    assert(!waits.host_count && waits.sources.empty() && waits.deadlines.next_deadline() == 90);

    Arm64WaitSources::Generation queues;
    std::vector<std::uint32_t> ready;
    auto collect = [&] {
        ready.clear();
        waits.collect({ 1, queues.snapshot(), 1, 1 }, queues, false, ready);
    };
    collect();
    assert(ready.empty());
    Arm64WaitSources watcher;
    Arm64WaitSources::Generation::add_dependency(watcher.ports, 123);
    waits.update(4, watcher, {});
    collect();
    assert(ready == std::vector<std::uint32_t> { 4 });
    queues.note_enqueue(124);
    collect();
    assert(ready.empty());
    queues.note_enqueue(123);
    collect();
    assert(ready == std::vector<std::uint32_t> { 4 });
    constexpr auto probed = runtime_detail::Arm64WaitIndex::Update::AfterProbe;
    auto expanded = watcher;
    expanded.host = true;
    Arm64WaitSources::Generation::add_dependency(expanded.ports, 124);
    waits.update(4, expanded, 100, probed);
    collect();
    assert(ready == std::vector<std::uint32_t> { 4 } && waits.host_count == 1);

    // Removing dependencies after a probe changes the deadline but needs
    // no second probe, even when the discarded port subsequently fires.
    waits.update(4, watcher, 75, probed);
    collect();
    assert(ready.empty() && !waits.host_count && waits.deadlines.next_deadline() == 75);
    queues.note_enqueue(124);
    collect();
    assert(ready.empty());

    // A guest registration needs a first probe without a generation change.
    waits.update(4, expanded, {});
    ready.clear();
    waits.collect_registered(ready);
    assert(ready == std::vector<std::uint32_t> { 4 });
    // A publication during the probe survives even if its result shrinks.
    queues.note_enqueue(123);
    waits.update(4, watcher, {}, probed);
    assert(waits.registered.empty());
    collect();
    assert(ready == std::vector<std::uint32_t> { 4 });
    collect();
    assert(ready.empty());
    // Replacing one port with another is not a subset, even at equal size.
    Arm64WaitSources replacement;
    Arm64WaitSources::Generation::add_dependency(replacement.ports, 124);
    waits.update(4, replacement, {}, probed);
    collect();
    assert(ready == std::vector<std::uint32_t> { 4 });
    waits.update(4, { .guest_io = true }, {}, probed);
    collect();
    assert(ready == std::vector<std::uint32_t> { 4 });
    ready.clear();
    waits.collect({ 2, queues.snapshot(), 1, 1 }, queues, false, ready);
    assert(ready == std::vector<std::uint32_t> { 4 });
}

int main()
{
    check_wait_index();
    namespace sched = xnu::scheduler;
    constexpr std::uint32_t set_priority = 96;
    constexpr std::uint32_t create_pthread = 360;
    constexpr std::uint32_t terminate_pthread = 361;
    constexpr std::uint32_t register_pthread = 366;
    constexpr std::uint32_t open_workqueue = 367;
    constexpr std::uint32_t workqueue_return = 368;
    constexpr std::uint32_t request_dispatch_threads = 0x20;
    constexpr std::uint32_t return_to_workqueue = 4;
    constexpr std::uint32_t reuse_flag = 0x20000;
    constexpr std::uint64_t trampoline = 0x180000000;

    const std::filesystem::path volume { ILEMU_WORKQUEUE_VOLUME };
    std::filesystem::create_directories(volume);
    AddressSpace64 memory;
    Cpu64 cpu { memory };
    std::uint64_t counter = 0;
    cpu.set_counter_source([&counter] { return counter; });
    Output output { std::cout };
    auto shared = std::make_shared<KernelSharedState>(
        DarwinGeneration::Ios7, "13.0.0", "11A470a");
    Arm64DarwinKernel kernel { memory, output, volume, shared, ProcessContext { },
        *DeviceModel::find("iPhone6,1") };
    XnuScheduler scheduler { sched::standard_quantum_ticks,
        sched::scheduler_tick_interval, 2, sched::default_guest_ticks_per_second,
        arm64_minimum_user_base_priority };
    const auto pid = kernel.pid();
    runtime_detail::Arm64ThreadContexts threads { scheduler, pid, { } };
    kernel.attach_scheduler(scheduler);
    kernel.set_task_priority_handler([&](std::uint32_t task, std::int32_t priority) {
        assert(task == pid);
        threads.set_task_priority(priority);
    });
    assert(memory.map(trampoline, AddressSpace64::user_page_size,
        MemoryPermission::Read | MemoryPermission::Execute));

    const auto call = [&](std::uint32_t number,
                          const std::array<std::uint64_t, 6>& args = { }) {
        auto& state = cpu.state();
        state.x[16] = number;
        std::ranges::copy(args, state.x.begin());
        kernel.dispatch(cpu, 0x80);
        constexpr std::uint32_t carry = 1U << 29;
        assert((state.pstate & carry) == 0);
        return state.x[0];
    };
    assert(call(register_pthread, { trampoline, trampoline, 0x200 }) == 0);
    assert(call(open_workqueue) == 0);
    const auto set_nice = [&](std::int32_t nice) {
        assert(call(set_priority, { 0, 0, static_cast<std::uint32_t>(nice) }) == 0);
    };
    set_nice(-8);

    const auto request = [&](std::uint32_t priority) {
        std::optional<std::uint32_t> target;
        shared->task_wait_handler = [&](auto task) { target = task; };
        const auto before = kernel.wait_summary_revision();
        assert(call(workqueue_return, { request_dispatch_threads, 0, 1, priority }) == 0);
        const auto pending = kernel.wait_summary_revision();
        assert(pending > before && kernel.has_pending_workitems());
        shared->task_wait_handler = {};
        assert(target == pid && !kernel.take_thread_block());
        const auto start = kernel.take_workqueue_start(scheduler);
        assert(start && start->state.pc == trampoline);
        assert(kernel.wait_summary_revision() > pending && !kernel.has_pending_workitems());
        assert((start->state.x[4] & 0xffffU) == priority);
        assert(((start->state.x[4] & reuse_flag) != 0) == start->reuse);
        return *start;
    };
    const auto check = [&](std::uint32_t slot, std::int32_t base,
                           std::int32_t importance, bool timeshare = true) {
        const auto stats = scheduler.statistics({ pid, slot });
        assert(stats && stats->policy.importance == importance);
        assert(stats->scheduling.base_priority == base);
        assert(stats->scheduling.effective_base_priority == base);
        assert(stats->scheduling.requested_qos == XnuThreadQosPolicy { });
        assert(stats->scheduling.timeshare == timeshare);
        assert(stats->scheduling.state == XnuThreadState::Runnable);
    };
    constexpr auto background = std::numeric_limits<std::int32_t>::min();
    constexpr std::array importance { 2, 0, -2, background };
    constexpr std::array initial_base { 41, 39, 37, 4 };
    std::array<std::uint32_t, importance.size()> slots { };
    for (std::uint32_t priority = 0; priority < slots.size(); ++priority) {
        const auto start = request(priority);
        assert(!start.reuse && start.workqueue_importance == importance[priority]);
        threads.add(start);
        slots[priority] = start.slot;
        check(start.slot, initial_base[priority], importance[priority]);
    }

    set_nice(-5);
    check(0, 36, 0);
    constexpr std::array new_base { 38, 36, 34, 4 };
    for (std::size_t index = 0; index < slots.size(); ++index)
        check(slots[index], new_base[index], importance[index]);

    const auto recycled_slot = slots.back();
    const auto recycle = [&](std::uint32_t priority, bool changed_class = true) {
        threads.activate(recycled_slot, cpu);
        kernel.select_thread(recycled_slot);
        assert(call(workqueue_return, { return_to_workqueue }) == 0);
        assert(kernel.take_thread_block());
        assert(scheduler.block({ pid, recycled_slot }));
        assert(kernel.next_thread_deadline() == counter + 5ULL * cpu.counter_frequency());
        threads.activate(0, cpu);
        kernel.select_thread(0);

        const auto start = request(priority);
        assert(start.reuse && start.slot == recycled_slot);
        assert(!kernel.next_thread_deadline());
        assert(start.workqueue_importance.has_value() == changed_class);
        threads.restart(start, cpu);
        check(recycled_slot, new_base[priority], importance[priority]);
    };
    recycle(3, false);
    recycle(1); // Restores normal importance from the background sentinel.
    recycle(2);
    recycle(0);
    recycle(3);

    constexpr std::uint32_t scheduling_flags = 0x02020000U | 37U;
    assert(call(create_pthread, { trampoline, 0, 0x10000, 0, scheduling_flags }) != 0);
    const auto ordinary = kernel.take_started_thread();
    assert(ordinary && !ordinary->workqueue_importance);
    threads.add(*ordinary);
    check(ordinary->slot, 42, 6, false);
    // A hot background worker may already exist when launchd execs a new
    // image. Clearing an explicit request cannot raise a background daemon.
    const auto& policy = shared->processes.at(pid).execution_policy;
    policy->set_spawn_policy(
        DarwinProcessType::BackgroundDaemon, XnuQosTier::Unspecified, shared->darwin_version);
    assert(kernel.task_backgrounded());
    assert(call(set_priority, { 4, pid, 0 }) == 0);
    assert(scheduler.info({ pid, 0 })->effective_base_priority == 4);
    assert(scheduler.info({ pid, ordinary->slot })->effective_base_priority == 4);
    policy->set_spawn_policy(
        DarwinProcessType::InteractiveDaemon, XnuQosTier::Unspecified, shared->darwin_version);
    assert(!kernel.task_backgrounded());
    assert(call(set_priority, { 4, pid, 0 }) == 0);
    assert(scheduler.info({ pid, ordinary->slot })->effective_base_priority == 42);
    policy->set_spawn_policy(
        DarwinProcessType::AdaptiveDaemon, XnuQosTier::Unspecified, shared->darwin_version);
    const auto expect_adaptive_priority = [&](int expected) {
        static_cast<void>(kernel.collect_ready_threads(0));
        assert(scheduler.info({ pid, ordinary->slot })->effective_base_priority == expected);
    };
    expect_adaptive_priority(4);
    auto assertion = xnu::ipc::ImportanceAssertion::create(policy->importance(), {}, true);
    expect_adaptive_priority(42);
    assert(call(set_priority, { 4, pid, 0x1000 }) == 0);
    expect_adaptive_priority(4);
    assert(call(set_priority, { 4, pid, 0 }) == 0);
    expect_adaptive_priority(42);
    assertion.reset();
    expect_adaptive_priority(4);
    // A pending overcommit request is still pending when the final hold lifts.
    assert(call(workqueue_return, { request_dispatch_threads, 0, 1,
        DarwinPthreadRuntime::workqueue_overcommit }) == 0);
    assert(call(darwin::syscall::pid_suspend, { pid }) == 0);
    assert(!kernel.take_workqueue_start(scheduler));
    auto& task = shared->processes.at(pid);
    task.signal_stopped = true;
    assert(call(darwin::syscall::pid_resume, { pid }) == 0);
    assert(!kernel.take_workqueue_start(scheduler));
    task.signal_stopped = false;
    // Force port creation to fail after the request was dequeued. The
    // rollback must leave it visible and the next attempt must start it once.
    const auto occupied = shared->next_mach_object;
    assert(shared->mach_port_objects.create(occupied));
    const auto before_rollback = kernel.wait_summary_revision();
    assert(!kernel.take_workqueue_start(scheduler));
    assert(kernel.wait_summary_revision() > before_rollback && kernel.has_pending_workitems() &&
        kernel.wait_sources().host);
    assert(shared->mach_port_objects.erase(occupied));
    const auto worker = kernel.take_workqueue_start(scheduler);
    assert(!kernel.has_pending_workitems() && !kernel.take_workqueue_start(scheduler));
    assert(worker && !worker->reuse);
    threads.add(*worker);
    threads.activate(worker->slot, cpu);
    kernel.select_thread(worker->slot);
    // Libpthread must resume after its parked syscall with its pthread and
    // stack still valid. It then performs the ordinary bsdthread_terminate.
    cpu.state().pc = trampoline + 4;
    assert(call(workqueue_return, { return_to_workqueue }) == 0);
    assert(kernel.take_thread_block());
    assert(scheduler.block({ pid, worker->slot }));
    threads.activate(0, cpu);
    kernel.select_thread(0);
    const auto deadline = 5ULL * cpu.counter_frequency();
    assert(kernel.next_thread_deadline() == deadline);
    counter = deadline - 1;
    static_cast<void>(kernel.collect_ready_threads(counter));
    assert(scheduler.info({ pid, worker->slot })->state == XnuThreadState::Waiting);
    counter = deadline;
    static_cast<void>(kernel.collect_ready_threads(counter));
    assert(!kernel.next_thread_deadline());
    assert(scheduler.info({ pid, worker->slot })->state == XnuThreadState::Runnable);
    assert(!shared->arm64_workqueues.at(pid)->worker(worker->slot));
    threads.activate(worker->slot, cpu);
    kernel.select_thread(worker->slot);
    assert(cpu.state().pc == trampoline + 4 && cpu.state().sp == worker->state.sp);
    assert(memory.accessible(cpu.state().sp, 8, MemoryPermission::Read));
    assert(call(terminate_pthread, { 0, 0, worker->state.x[1], 0 }) == 0);
    assert(kernel.take_thread_termination());
    std::cout << "ARM64 workqueue classes, reuse, idle retirement, and task-priority inheritance passed\n";
}
