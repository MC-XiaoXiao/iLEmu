#include "kernel/kernel.hpp"
#include "kernel/kernel_mach_task_identity.hpp"
#include "mach/clock_mig_ids.hpp"
#include "mach/support.hpp"
#include <cassert>
#include <dynarmic/interface/exclusive_monitor.h>
#include <sstream>

int main()
{
    using namespace ilemu;
    using namespace xnu::ipc;
    const std::filesystem::path root { "build/validation/mach-receive-rootfs" };
    std::filesystem::create_directories(root);
    AddressSpace memory;
    std::ostringstream trace;
    Output output { trace };
    CompatibilityKernel kernel { memory, output, root,
        DeviceModel::default_model(), true, { },
        resolve_darwin_configuration(root, "10A405") };
    Dynarmic::ExclusiveMonitor monitor { 1U };
    Cpu cpu { 0U, memory, monitor };
    assert(memory.map(
        0x1000U, 0x1000U, MemoryPermission::Read | MemoryPermission::Write));
    auto& state = *kernel.shared_state_;
    const auto destination = state.allocate_mach_object();
    assert(state.mach_port_objects.create(destination, kernel.process().pid));
    const auto name = *state.mach_namespaces.copyout(
        kernel.process().pid, destination, type_mask(Right::Receive));
    const auto message = [&] {
        MachMessage value;
        value.destination = destination;
        value.bytes.resize(40U);
        mach_support::write_little_word(value.bytes, 4U, 40U);
        mach_support::write_little_word(value.bytes, 20U, 1234U);
        return value;
    };
    const auto receive = [&](std::uint32_t capacity, bool large) {
        cpu.registers()[0] = 0x1000U;
        cpu.registers()[1] =
            darwin::mach_message::option_receive |
            (large ? darwin::mach_message::option_receive_large : 0U);
        cpu.registers()[3] = capacity;
        cpu.registers()[4] = name;
        kernel.begin_mach_receive(cpu, { });
        return cpu.registers()[0];
    };
    state.enqueue_mach_message_locked(destination, message());
    const auto sequence = state.mach_port_objects.sequence_number(destination);
    assert(receive(24U, true) == darwin::mach_message::receive_too_large);
    assert(state.message_queue(destination)->size() == 1U);
    assert(state.mach_port_objects.sequence_number(destination) == sequence);
    assert(receive(256U, false) == 0U);
    assert(state.message_queue(destination)->empty());
    assert(memory.read32(0x1014U) == 1234U);

    // A copyout error after a body right was installed must retain the new
    // task right, release its in-flight hold, and consume the selected message.
    const auto carried = state.allocate_mach_object();
    assert(state.mach_port_objects.create(carried));
    auto invalid = message();
    mach_support::write_little_word(invalid.bytes, 0U, 0x80000000U);
    mach_support::write_little_word(invalid.bytes, 24U, 1U);
    mach_support::write_little_word(invalid.bytes, 28U, carried);
    mach_support::write_little_word(invalid.bytes, 36U, 17U << 16U);
    invalid.port_transfers.push_back(
        { 28U, 0U, { }, carried, Right::Send, 17U });
    invalid.receive_pointer_fixups.push_back({ 400U, 0U });
    ++state.mach_inflight_send_rights[carried];
    state.enqueue_mach_message_locked(destination, std::move(invalid));
    assert(receive(256U, false) == darwin::mach_message::receive_invalid_data);
    assert(state.message_queue(destination)->empty());
    assert(state.mach_namespaces.owns_right(
        kernel.process().pid, carried, Right::Send));
    assert(state.mach_inflight_send_rights.at(carried) == 0U);

    // The combined clock RPC must receive an older ordinary message before
    // its own reply. The reply remains queued and owns its send-once token.
    const auto clock_object = mach_task_identity::initial_clock_name;
    const auto clock_name = *state.mach_namespaces.copyout(
        kernel.process().pid, clock_object, type_mask(Right::Send));
    constexpr auto clock_get_time = xnu::mig::clock::id(
        xnu::mig::clock::Routine::clock_get_time);
    state.enqueue_mach_message_locked(destination, message());
    const std::array<std::uint32_t, 6> request {
        19U | (21U << 8U), 24U, clock_name, name, 0U, clock_get_time };
    assert(memory.copy_in(0x1000U, std::as_bytes(std::span { request })));
    cpu.registers()[0] = 0x1000U;
    cpu.registers()[1] = darwin::mach_message::option_send |
        darwin::mach_message::option_receive;
    cpu.registers()[2] = 24U;
    cpu.registers()[3] = 256U;
    cpu.registers()[4] = name;
    kernel.dispatch_mach_message(cpu, { });
    assert(cpu.registers()[0] == 0U && memory.read32(0x1014U) == 1234U);
    assert(state.message_queue(destination)->size() == 1U);
    assert(state.mach_port_objects.lookup(destination)->send_once_rights == 1U);
    assert(receive(256U, false) == 0U);
    assert(memory.read32(0x1014U) == clock_get_time + 100U);
    assert(state.mach_port_objects.lookup(destination)->send_once_rights == 0U);
    kernel.retire_waits();
    std::filesystem::remove_all(root);
}
