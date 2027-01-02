// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_commpage.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/darwin_version.hpp"
#include "foundation/device_model.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace ilemu {

void initialize_arm64_commpage(
    AddressSpace64& memory, const DeviceModel& device, DarwinVersion version)
{
    // The LP64 commpage moved with Darwin 16's kernel address layout.
    // dyld reads the VM page shifts here before loading libSystem.
    const auto address = version >= DarwinGeneration::Ios10
                             ? 0xffff'fff0'001f'c000ULL
                             : 0xffff'ff80'001f'c000ULL;
    constexpr auto size = AddressSpace64::user_page_size;
    constexpr auto arm64_page_shift = static_cast<std::uint8_t>(std::countr_zero(size));
    constexpr auto kernel_page_shift = static_cast<std::uint8_t>(
        std::countr_zero(AddressSpace64::page_size));
    std::array<std::byte, 0x98> data { };
    const auto put = [&]<typename T>(std::size_t offset, T value) {
        for (std::size_t byte = 0; byte < sizeof(T); ++byte)
            data[offset + byte] = static_cast<std::byte>(value >> (8U * byte));
    };

    const auto& topology = device.processor.topology;
    const auto logical = std::clamp(topology.logical_cpu_count, 1U, 255U);
    const auto physical = std::clamp(topology.physical_core_count, 1U, logical);
    constexpr std::uint16_t cache_line_size = 64;
    constexpr std::uint32_t kCache64 = 0x20;
    constexpr std::uint32_t kFastThreadLocalStorage = 0x80;
    constexpr std::uint32_t kHasNeon = 0x100;
    constexpr std::uint32_t kHasVfp = 0x400;
    constexpr std::uint32_t kUP = 0x8000;
    const std::uint32_t capabilities = kCache64 | kFastThreadLocalStorage |
        kHasNeon | kHasVfp | (logical == 1U ? kUP : 0U) | (logical << 16U);

    put(0x1e, std::uint16_t { 1 }); // Commpage format version.
    put(0x20, capabilities); // The configured CPU count occupies byte 0x22.
    put(0x24, std::uint8_t { 12 }); // 32-bit user VM page shift.
    put(0x25, arm64_page_shift);
    put(0x26, cache_line_size);
    put(0x2c, std::uint32_t { 1 }); // Mutex spin count.
    put(0x34, static_cast<std::uint8_t>(logical)); // Active CPUs.
    put(0x35, static_cast<std::uint8_t>(physical));
    put(0x36, static_cast<std::uint8_t>(logical));
    put(0x37, kernel_page_shift);
    put(0x38, device.memory.ram_bytes);
    put(0x80, darwin_cpu_family_for_model(device.processor.model));
    // Zero timestamps and user-timebase flag select the guest's syscall paths.

    constexpr VmMappingAttributes attributes {
        .maximum_permissions = MemoryPermission::Read,
        .inheritance = VmInheritance::Share,
    };
    if (!memory.map(address, size, MemoryPermission::Read,
            AddressSpace64::MappingMode::Exclusive, attributes)) {
        throw std::runtime_error("Unable to map the arm64 commpage");
    }
    if (!memory.copy_in(address, data)) {
        static_cast<void>(memory.unmap(address, size));
        throw std::runtime_error("Unable to populate the arm64 commpage");
    }
}

} // namespace ilemu
