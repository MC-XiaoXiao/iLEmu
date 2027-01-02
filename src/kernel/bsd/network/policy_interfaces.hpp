// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "kernel/kernel_network.hpp"
#include "network/necp_policy.hpp"

namespace ilemu::kernel_network {
inline std::vector<darwin::necp::Interface> policy_interfaces(KernelSharedState& state)
{
    std::lock_guard lock { state.network_mutex };
    std::vector<darwin::necp::Interface> result;
    result.reserve(state.network_interfaces.size());
    for (const auto& [name, interface] : state.network_interfaces) {
        result.push_back(
            { kernel_network::make_interface_snapshot(name, interface),
                kernel_network::functional_type(interface),
                interface.generation, interface.is_expensive(),
                interface.ipv4_signature.data, interface.ipv6_signature.data });
    }
    return result;
}

} // namespace ilemu::kernel_network
