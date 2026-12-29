// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Coordinate kernel socket readiness and virtual network event
// delivery.

#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "network/darwin_network_abi.hpp"
#include "kernel/kernel_shared_state.hpp"

namespace ilemu {
enum class HostNetworkPolicy : std::uint8_t;
class AddressSpace;
}

namespace ilemu::kernel_network {

// An isolated guest still has a local IP stack. Stream endpoints in this
// mode deliberately have no HostSocket: bind/listen state remains inside the
// simulator, while connect cannot escape to a host or external address.
inline constexpr std::string_view isolated_ipv4_stream_descriptor {
    "isolated-inet-stream"
};
inline constexpr std::string_view isolated_ipv6_stream_descriptor {
    "isolated-inet6-stream"
};

[[nodiscard]] constexpr bool is_isolated_stream_descriptor(
    std::string_view descriptor)
{
    return descriptor == isolated_ipv4_stream_descriptor ||
           descriptor == isolated_ipv6_stream_descriptor;
}

[[nodiscard]] darwin::network::InterfaceSnapshot make_interface_snapshot(
    std::string_view name,
    const KernelSharedState::NetworkInterface& interface);

[[nodiscard]] std::vector<darwin::network::InterfaceSnapshot>
snapshot_interfaces(const KernelSharedState& state);

[[nodiscard]] std::shared_ptr<WifiState> create_arm64_wifi_radio(HostNetworkPolicy);

// The caller holds socket_mutex when appending to the kernel event queue.
void post_kernel_event_locked(KernelSharedState&, std::uint32_t event_class,
    std::uint32_t event_subclass, std::uint32_t event_code,
    std::span<const std::byte> event_data);
[[nodiscard]] std::optional<std::uint64_t> next_arm64_wifi_scan_deadline(
    const KernelSharedState&);
void deliver_due_arm64_wifi_scan(KernelSharedState&, std::uint64_t now);
void cancel_arm64_wifi_requests_locked(KernelSharedState&);
// The caller holds socket_mutex while applying a radio state transition.
void sync_arm64_wifi_link_locked(KernelSharedState&, HostNetworkPolicy);
// Both SIOCGIFFUNCTIONALTYPE and NECP describe the same physical link.
[[nodiscard]] std::uint32_t functional_type(
    const KernelSharedState::NetworkInterface& interface);

// Called with network_mutex held. Operations that change addresses, routes
// or link state stay with the event dispatcher so it can publish changes
// after dropping the lock.
[[nodiscard]] std::optional<std::uint32_t> interface_ioctl(
    AddressSpace& memory, KernelSharedState::NetworkInterface& interface,
    std::uint32_t command, std::uint32_t request, bool ipv6, bool privileged);

} // namespace ilemu::kernel_network
