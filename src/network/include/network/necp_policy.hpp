/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "foundation/darwin_version.hpp"
#include "network/darwin_network_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "network/necp_client.hpp"

namespace ilemu::darwin::necp {

// XNU 3789 necp_interface_details uses IFXNAMSIZ for the external name.
// Six uint32_t fields precede the two IFNET_SIGNATURELEN signatures.
inline constexpr std::size_t external_name_size =
    network::interface_name_size + 8;
inline constexpr std::size_t interface_details_size =
    external_name_size + 6 * 4 + 2 * network::interface_signature_size;

struct Interface {
    network::InterfaceSnapshot address;
    std::uint32_t functional_type;
    std::uint32_t generation { };
    bool expensive { };
    network::InterfaceSignature ipv4_signature { };
    network::InterfaceSignature ipv6_signature { };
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
