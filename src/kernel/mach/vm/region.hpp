// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "foundation/address_space.hpp"
#include "foundation/darwin_version.hpp"
#include "mach/vm_map_mig_ids.hpp"
#include <optional>
#include <span>

namespace ilemu::vm_mig {
class Region {
public:
    static constexpr std::uint32_t mach_vm_region_identifier = 4816U;

    static constexpr bool handles(std::uint32_t identifier)
    {
        using namespace xnu::mig::vm_map;
        return identifier == id(Routine::vm_region) || identifier == id(Routine::vm_region_64) ||
            identifier == mach_vm_region_identifier;
    }

    // Caller has validated the self task, in-place buffer and reply port.
    static std::optional<std::uint32_t> try_synchronous_locked(AddressSpace& memory,
        DarwinVersion version, std::span<const std::uint32_t> registers,
        std::span<const std::byte> request);
};
} // namespace ilemu::vm_mig
