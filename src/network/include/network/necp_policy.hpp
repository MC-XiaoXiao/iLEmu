/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "foundation/darwin_version.hpp"
#include "network/darwin_network_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "network/necp_client.hpp"

namespace ilemu::darwin::necp {

struct Interface {
    network::InterfaceSnapshot address;
    std::uint32_t functional_type;
};

// Syscall 460 returns a fixed necp_aggregate_result, unlike NECP clients.
[[nodiscard]] Bytes match_policy(DarwinVersion version,
    std::span<const std::byte> parameters,
    std::span<const Interface> interfaces, const route::Table& routes);

// XNU3789 client results use packed type:u8,length:u32,value TLVs. Route
// selection reuses the guest route table, including its longest-prefix match.
[[nodiscard]] Bytes evaluate(const ClientId& id,
    std::span<const std::byte> parameters, std::span<const Interface> interfaces,
    const route::Table& routes);
[[nodiscard]] Bytes interface_details(std::uint32_t index,
    std::span<const Interface> interfaces);

} // namespace ilemu::darwin::necp
