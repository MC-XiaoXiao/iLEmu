// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include <foundation/address_space.hpp>
#include <kernel/kernel_shared_state.hpp>
#include <mach/mach_port_mig_ids.hpp>

namespace ilemu::port_mig {
class Membership {
public:
    static bool handles(std::uint32_t identifier)
    {
        using namespace xnu::mig::mach_port;
        return identifier == id(Routine::mach_port_move_member) ||
               identifier == id(Routine::mach_port_insert_member) ||
               identifier == id(Routine::mach_port_extract_member);
    }
    static std::optional<std::uint32_t> dispatch_locked(
        KernelSharedState& state, std::uint32_t object,
        MachMessage& request);
private:
    static std::uint32_t evaluate_locked(KernelSharedState& state,
        std::uint32_t object, std::span<const std::byte> bytes);
};
} // namespace ilemu::port_mig
