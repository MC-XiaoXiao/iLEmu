// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/kernel.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace ilemu {

void CompatibilityKernel::install_commpage(bool reuse_resident)
{
    // ARM cpu_capabilities.h: capabilities at +0x20, configured CPU count
    // at +0x22, and active/physical/logical counts at +0x34/35/36.
    // Keep the older user ABI address available for legacy library clients.
    std::array<std::byte, AddressSpace::page_size> page { };
    constexpr std::string_view signature { "commpage 32-bit" };
    for (std::size_t index = 0; index < signature.size(); ++index)
        page[index] = static_cast<std::byte>(signature[index]);
    page[0x1e] = std::byte { 1 };
    const auto count = std::clamp(virtual_processor_count_, 1U, 255U);
    // kUP is bit 15; kNumCPUs occupies bits 16..23. Do not advertise CPU
    // features or user-accessible timers that the kernel does not implement.
    // Native admission also serializes all guest threads on a UP model.
    if (count == 1U)
        page[0x21] = std::byte { 0x80 };
    page[0x22] = static_cast<std::byte>(count);
    page[0x34] = static_cast<std::byte>(count);
    page[0x35] = static_cast<std::byte>(count);
    page[0x36] = static_cast<std::byte>(count);
    const auto cpu_family =
        darwin_cpu_family_for_model(device_model_.processor.model);
    for (std::size_t index = 0; index < sizeof(cpu_family); ++index)
        page[0x80 + index] = static_cast<std::byte>(cpu_family >> (index * 8U));
    if (shared_state_->darwin_version >= DarwinGeneration::Ios7) {
        // ARM's high data commpage publishes user and kernel VM page shifts.
        // libsystem derives vm_page_size from the kernel shift during mach_init.
        static_assert(std::has_single_bit(AddressSpace::page_size));
        constexpr auto page_shift = static_cast<std::byte>(
            std::countr_zero(AddressSpace::page_size));
        page[0x24] = page_shift;
        page[0x37] = page_shift;
    }
    const auto install = [&](std::uint32_t address) {
        // Rewriting an unchanged fork page detaches the entire cloned page
        // map. Verify the bytes, since a guest can replace its mapping.
        if (reuse_resident) {
            const TaskVmEvents::Scope inspection { nullptr };
            if (memory_.matches_private_resident_bytes(address, page))
                return;
            // A replacement may be shared with the parent or have an
            // instruction overlay. Install a fresh private page in the child.
            if (memory_.mapped(address))
                static_cast<void>(memory_.unmap(address, AddressSpace::page_size));
        }
        if (!memory_.mapped(address))
            static_cast<void>(memory_.map(
                address, AddressSpace::page_size, MemoryPermission::Read));
        static_cast<void>(memory_.copy_in(address, page));
    };
    install(0x40000000U);
    if ((shared_state_->darwin_version >= DarwinGeneration::Ios5 &&
            shared_state_->darwin_version < DarwinGeneration::Ios7))
        install(0xffff1000U);
    if (shared_state_->darwin_version >= DarwinGeneration::Ios7)
        install(0xffff4000U);
}

} // namespace ilemu
