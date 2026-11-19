// SPDX-License-Identifier: MPL-2.0
#include "kernel/kernel.hpp"
#include "kernel/kernel_bsd_interval_timer.hpp"

#include <cassert>
#include <dynarmic/interface/exclusive_monitor.h>
#include <sstream>

int main()
{
    using namespace ilemu;
    const std::filesystem::path root { "build/validation/device-deadline-rootfs" };
    std::filesystem::create_directories(root);
    AddressSpace memory;
    std::ostringstream log;
    Output output { log };
    CompatibilityKernel kernel { memory, output, root, DeviceModel::default_model(),
        true, {}, resolve_darwin_configuration(root, "10A405") };
    Dynarmic::ExclusiveMonitor monitor { 1U };
    Cpu cpu { 0U, memory, monitor };
    auto& regs = cpu.registers();
    regs[12] = -91U; // mk_timer_create
    kernel.dispatch(cpu, 0x80U);
    const auto name = regs[0];
    const auto& state = *kernel.shared_state_;
    const auto object = state.mach_namespaces.resolve(kernel.process().pid, name);
    assert(object);
    const auto due = state.clock.now() + 1000;
    regs[0] = name;
    regs[1] = static_cast<std::uint32_t>(due);
    regs[2] = static_cast<std::uint32_t>(due >> 32);
    regs[12] = -93U; // mk_timer_arm
    kernel.dispatch(cpu, 0x80U);
    assert(regs[0] == 0U);

    // The primary clock owns Mach expirations. A sibling's device pass can
    // share the same tick without duplicating notifications.
    kernel.advance_absolute_time(due - 1);
    assert(state.mach_message_count_locked(*object) == 0U);
    kernel.advance_absolute_time(due);
    kernel.service_time_dependent_devices(due);
    assert(state.mach_message_count_locked(*object) == 1U);
    assert(!state.mach_timers.at(*object).deadline);

    // A process-local timer must fire even with no shared timer due. Block
    // SIGALRM so its pending bit is observable after delivery.
    const auto alarm = 1U << (kernel_bsd::interval_timer::expiration_signal - 1);
    kernel.signal_state_.initialize(0, alarm);
    kernel.interval_timer_.set_deadline(due + 10);
    kernel.interval_timer_.interval = 10;
    kernel.service_time_dependent_devices(due + 9);
    assert(kernel.interval_timer_.deadline == due + 10);
    assert(kernel.signal_state_.pending(0) == 0U);
    kernel.advance_absolute_time(due + 35);
    assert(kernel.interval_timer_.deadline == due + 40);
    assert(kernel.signal_state_.pending(0) == alarm);
}
