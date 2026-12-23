/* SPDX-License-Identifier: MPL-2.0 */
// Standalone regression: link against ilemu_foundation and its dependencies.
// No firmware or root filesystem is needed.
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/virtual_clock.hpp"
#include "mach/xnu_scheduler.hpp"

#include <array>
#include <cassert>
#include <cstdio>
#include <span>

using namespace ilemu;

int main()
{
    constexpr std::uint64_t entry = 0x100000000ULL;
    constexpr std::uint32_t cpu_rate = 1'300'000'000;
    AddressSpace64 memory;
    // mrs x0, cntvct_el0; mrs x1, cntpct_el0; svc #0x80
    const std::array<std::uint32_t, 3> code { 0xd53be040, 0xd53be021, 0xd4001001 };
    assert(memory.map(entry, AddressSpace64::page_size, MemoryPermission::Execute));
    assert(memory.copy_in(entry, std::as_bytes(std::span(code))));
    Cpu64 cpu { memory, arm64_counter_frequency, cpu_rate };
    auto run = [&] {
        cpu.state().pc = entry;
        auto result = cpu.run(100);
        assert(result.svc == 0x80 && !result.fault && !result.exception);
        return result.ticks_consumed;
    };
    const auto baseline_ticks = run();
    assert(cpu.counter_ticks() == VirtualClock::scale_ticks(
        cpu.execution_clock_ticks(), cpu_rate, arm64_counter_frequency));

    std::uint64_t hardware_ticks = 123'000'000;
    cpu.set_counter_source([&] { return hardware_ticks; });
    auto before = cpu.execution_clock_ticks();
    assert(run() == baseline_ticks);
    assert(cpu.state().x[0] == hardware_ticks && cpu.state().x[1] == hardware_ticks);
    assert(cpu.execution_clock_ticks() - before == baseline_ticks);
    // Ten seconds pass in the hardware domain while no instructions execute.
    hardware_ticks += 10 * arm64_counter_frequency;
    assert(cpu.counter_ticks() == hardware_ticks);
    assert(cpu.execution_clock_ticks() - before == baseline_ticks);
    before = cpu.execution_clock_ticks();
    assert(run() == baseline_ticks);
    assert(cpu.state().x[0] == hardware_ticks && cpu.state().x[1] == hardware_ticks);
    assert(cpu.execution_clock_ticks() - before == baseline_ticks);

    // Fresh process CPU contexts observe the same counter, even before running.
    Cpu64 child { memory, arm64_counter_frequency, cpu_rate };
    child.set_counter_source([&] { return hardware_ticks; });
    assert(child.counter_ticks() == cpu.counter_ticks());
    child.state().pc = entry;
    assert(child.run(100).ticks_consumed == baseline_ticks);
    assert(child.state().x[0] == cpu.state().x[0]);
    cpu.set_counter_source({});
    assert(cpu.counter_ticks() == VirtualClock::scale_ticks(
        cpu.execution_clock_ticks(), cpu_rate, arm64_counter_frequency));

    // Wall-clock housekeeping must not charge host delay as guest CPU usage.
    XnuScheduler scheduler { 10000, 1000, 1, cpu_rate };
    const XnuThreadId thread { 1, 0 };
    assert(scheduler.register_thread(thread));
    auto slice = scheduler.choose_next();
    assert(slice && slice->thread == thread);
    const XnuThreadId peer { 2, 1 };
    assert(scheduler.preemption_for(thread, 0) == XnuPreemption::None);
    assert(scheduler.register_thread(peer));
    assert(scheduler.preemption_for(thread, 0) == XnuPreemption::None);
    assert(scheduler.set_base_priority(peer, 40));
    assert(scheduler.preemption_for(thread, 0) == XnuPreemption::Preempt);
    assert(scheduler.bind_thread(peer, 0) && scheduler.peek_next_for_processor(0) == peer);
    assert(scheduler.preemption_for(thread, 0) == XnuPreemption::Preempt);
    assert(scheduler.set_realtime(peer, 1'300'000, 130'000, 650'000, false));
    assert(scheduler.preemption_for(thread, 0) == XnuPreemption::Urgent);
    assert(scheduler.preemption_for(thread, 1) == XnuPreemption::None);
    assert(scheduler.remove_thread(peer));
    assert(scheduler.preemption_for(thread, 0) == XnuPreemption::None);
    assert(scheduler.complete_slice(thread, baseline_ticks,
        XnuSliceCompletion::Continue, XnuTimeAccounting::Deferred));
    const auto charged = scheduler.statistics(thread)->user_ticks;
    scheduler.synchronize_time(10ULL * cpu_rate);
    assert(scheduler.statistics(thread)->user_ticks == charged);
    assert(charged == baseline_ticks);
    std::puts("ARM64 CNTVCT/CNTPCT share hardware time; CPU charges remain instruction based");
}
