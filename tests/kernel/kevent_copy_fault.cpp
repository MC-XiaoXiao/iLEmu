// SPDX-License-Identifier: MPL-2.0
#include "kernel/kernel.hpp"
#include "kernel/kevent_wire.hpp"
#include "iokit/connect_method.hpp"
#include <cassert>
#include <dynarmic/interface/exclusive_monitor.h>
#include <sstream>

int main()
{
    using namespace ilemu;
    using namespace darwin::kqueue;
    const std::filesystem::path root { "build/validation/kevent-copy-rootfs" };
    std::filesystem::create_directories(root);
    AddressSpace memory;
    memory.set_parallel_access(true);
    assert(memory.map(0x1000U, 0x2000U,
        MemoryPermission::Read | MemoryPermission::Write));
    std::ostringstream trace;
    Output output { trace };
    CompatibilityKernel kernel { memory, output, root,
        DeviceModel::default_model(), true, {},
        resolve_darwin_configuration(root, "10A405") };
    auto& queue = kernel.files_.ensure<&KernelSharedState::KqueueBackend::queue>(5U);
    kernel.files_.ensure<&KernelSharedState::FileGlob::kind>(5U) = "kqueue";
    for (const auto format : { WireFormat::Legacy32, WireFormat::Extended64,
             WireFormat::QualityOfService }) {
        const KeventWireFormat wire { format };
        for (std::uint32_t ident = 1U; ident <= 3U; ++ident)
            assert(kernel.apply_kevent_change(5U,
                { ident, filter_user, event_add | event_clear | event_one_shot,
                    user_note_trigger, 7, ident }) == 0U);
        const auto address = 0x3000U - wire.size();
        assert(!kernel.collect_ready_kevents(0U, 5U, address, 3U, format));
        assert(!memory.owns_exclusive_access());
        assert(wire.read(memory, address)->ident == 1U);
        assert(queue.size() == 2U);
        std::vector<KeventValue> remaining;
        assert(kernel.collect_ready_kevents(0U, 5U, 0U, 3U, format,
            false, nullptr, nullptr, {}, &remaining) == 2U);
        assert(remaining[0].ident == 3U && remaining[1].ident == 2U);
        assert(queue.empty());
    }

    // A receipt fault stops the changelist after the current change. Later
    // registrations must not be created before a failed output is reported.
    const KeventWireFormat wire { WireFormat::Legacy32 };
    const std::array changes {
        KeventValue { 11U, filter_user, event_add | event_receipt, 0, 1, 0 },
        KeventValue { 12U, filter_user, event_add | event_receipt, 0, 2, 0 },
        KeventValue { 13U, filter_user, event_add | event_receipt, 0, 3, 0 },
    };
    assert(wire.write_array(memory, 0x1000U, changes));
    Dynarmic::ExclusiveMonitor monitor { 1U };
    Cpu cpu { 0U, memory, monitor };
    cpu.registers().fill(0U);
    cpu.registers()[0] = 5U;
    cpu.registers()[1] = 0x1000U;
    cpu.registers()[2] = 3U;
    cpu.registers()[3] = 0x3000U - wire.size();
    cpu.registers()[4] = 3U;
    kernel.dispatch_bsd_kqueue(cpu, 363U);
    assert((cpu.cpsr() & 0x20000000U) != 0U);
    assert(cpu.registers()[0] == darwin::error::bad_address);
    assert(queue.find({ 11U, filter_user, false, 0U }) != queue.end());
    assert(queue.find({ 12U, filter_user, false, 0U }) != queue.end());
    assert(queue.find({ 13U, filter_user, false, 0U }) == queue.end());
    assert(!memory.owns_exclusive_access());

    assert(wire.write(memory, 0x3000U - wire.size(),
        { 21U, filter_user, event_add, 0U, 0, 0U }));
    cpu.registers().fill(0U);
    cpu.registers()[0] = 5U;
    cpu.registers()[1] = 0x3000U - wire.size();
    cpu.registers()[2] = 3U;
    kernel.dispatch_bsd_kqueue(cpu, 363U);
    assert((cpu.cpsr() & 0x20000000U) != 0U);
    assert(cpu.registers()[0] == darwin::error::bad_address);
    assert(queue.find({ 21U, filter_user, false, 0U }) != queue.end());
    assert(!memory.owns_exclusive_access());

    using Codec = kernel_iokit::ConnectMethodCodec;
    const Codec::Result result { iokit_abi::success,
        { 0x1122334455667788ULL, 0x8877665544332211ULL },
        { std::byte { 1 }, std::byte { 2 }, std::byte { 3 } } };
    for (const bool wide : { false, true }) {
        for (const bool scalar_first : { false, true }) {
            const Codec::Profile profile { wide, scalar_first };
            assert(Codec::write_reply(memory, 0x1ff8U, 0x55U, 100U,
                1024U, result, profile, 0x123456789ULL) == 0U);
            const auto size = memory.read32(0x1ff8U + 4U).value();
            assert(memory.read32(0x1ff8U + 8U) == 0x55U);
            assert(memory.read32(0x1ff8U + 20U) == 200U);
            const auto scalar = 0x1ff8U + (scalar_first ? 40U : 48U);
            const auto inband = 0x1ff8U + (scalar_first ? 60U : 40U);
            assert(memory.read64(scalar) == result.scalar_output[0]);
            assert(memory.read64(scalar + 8U) == result.scalar_output[1]);
            assert(memory.read8(inband) == 1U);
            assert(memory.read8(inband + 2U) == 3U);
            assert(memory.read8(inband + 3U) == 0U);
            assert(memory.read32(0x1ff8U + size - (wide ? 8U : 4U)) == 0x23456789U);
            if (wide)
                assert(memory.read32(0x1ff8U + size - 4U) == 1U);
            assert(Codec::write_reply(memory, 0x2ff8U, 0x55U, 100U,
                1024U, result, profile, 0U) == darwin::mach_message::receive_invalid_data);
        }
    }
    assert(Codec::write_error(memory, 0x2ffcU, 1U, 2U, 36U, 4U) ==
        darwin::mach_message::receive_invalid_data);
    kernel.retire_waits();
    std::filesystem::remove_all(root);
}
