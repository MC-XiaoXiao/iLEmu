/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "kernel/kernel_control.hpp"

#include "foundation/darwin_errno.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace ilemu::bsd::kernel_control {
namespace {

    namespace net = darwin::network;
    namespace route = darwin::route;

    // XNU 1699 through 3248, bsd/net/netsrc.h. The reply ends in five
    // uint16_t fields (flags and two label/precedence pairs) plus padding.
    constexpr std::size_t request_size = 36;
    constexpr std::size_t reply_size = 40;
    constexpr std::uint32_t host_unreachable = 65;

    struct Policy {
        std::uint8_t label;
        std::uint8_t precedence;
    };

    bool zero(std::span<const std::byte> bytes)
    {
        return std::ranges::all_of(
            bytes, [](std::byte value) { return value == std::byte { }; });
    }

    Policy policy(std::span<const std::byte> address, bool rfc6724)
    {
        // addrsel_policy_init in bsd/netinet6/in6_src.c. IPv4 is looked
        // up in the mapped prefix without changing the sockaddr on the wire.
        const auto ipv4 = rfc6724 ? Policy { 4, 35 } : Policy { 3, 30 };
        if (address.size() == 4)
            return ipv4;
        const auto first = std::to_integer<unsigned>(address[0]);
        const auto second = std::to_integer<unsigned>(address[1]);
        if (zero(address.first(12))) {
            if (zero(address.first(15)) && address[15] == std::byte { 1 })
                return rfc6724 ? Policy { 0, 50 } : Policy { 0, 60 };
            return rfc6724 ? Policy { 3, 1 } : Policy { 10, 1 };
        }
        if (zero(address.first(10)) && address[10] == std::byte { 0xff } &&
            address[11] == std::byte { 0xff })
            return ipv4;
        if (first == 0x20 && second == 2)
            return rfc6724 ? Policy { 2, 30 } : Policy { 4, 20 };
        if (first == 0x20 && second == 1 && zero(address.subspan(2, 2)))
            return rfc6724 ? Policy { 5, 5 } : Policy { 5, 10 };
        if ((first & 0xfe) == 0xfc)
            return rfc6724 ? Policy { 13, 3 } : Policy { 1, 50 };
        if (first == 0xfe && (second & 0xc0) == 0xc0)
            return { 11, 1 };
        if (first == 0x3f && second == 0xfe)
            return { 12, 1 };
        return rfc6724 ? Policy { 1, 40 } : Policy { 2, 40 };
    }

} // namespace

std::uint32_t Endpoint::select_source(
    std::span<const std::byte> request, const KernelSharedState& state)
{
    const auto word = [&](std::size_t offset) {
        std::uint32_t value { };
        for (unsigned i = 0; i < 4; ++i)
            value |= std::to_integer<std::uint32_t>(request[offset + i])
                     << (8 * i);
        return value;
    };
    if (request.size() < request_size || word(0) != 1)
        return darwin::error::invalid_argument;
    const auto scope = word(4);
    const auto destination = request.subspan(8, 28);
    const auto family = std::to_integer<std::uint8_t>(destination[1]);
    const bool v4 = family == net::address_family_inet;
    const auto length = v4 ? 16U : 28U;
    const auto ip = [v4](std::span<const std::byte> address) {
        return v4 ? address.subspan(4, 4) : address.subspan(8, 16);
    };
    if ((!v4 && family != net::address_family_inet6) ||
        std::to_integer<unsigned>(destination[0]) < length ||
        zero(ip(destination)))
        return darwin::error::invalid_argument;
    if (scope > std::numeric_limits<std::uint16_t>::max())
        return host_unreachable;

    route::Entry query;
    query.family = family;
    query.destination.assign(destination.begin(), destination.begin() + length);
    query.interface_index = static_cast<std::uint16_t>(scope);
    query.flags = route::flag_interface_scope;
    const auto selected = state.route_table.lookup(query);
    if (!selected || !(selected->flags & route::flag_up))
        return host_unreachable;
    std::vector<std::byte> reply(reply_size);
    {
        std::lock_guard lock { state.network_mutex };
        const auto found =
            state.network_interfaces.find(selected->interface_name);
        if (found == state.network_interfaces.end())
            return host_unreachable;
        const auto& interface = found->second;
        if (!(interface.flags & net::interface_flag_up) ||
            !(v4 ? interface.has_ipv4 : interface.has_ipv6))
            return host_unreachable;
        // Return only the selected IP. Ports, flow info and scope do not
        // belong to the source selection result.
        reply[0] = static_cast<std::byte>(length);
        reply[1] = static_cast<std::byte>(family);
        if (v4)
            std::copy_n(
                interface.ipv4_address.begin() + 4, 4, reply.begin() + 4);
        else
            std::copy_n(
                interface.ipv6_address.begin() + 8, 16, reply.begin() + 8);
    }
    const bool rfc6724 = state.darwin_version >= DarwinGeneration::Ios8;
    const auto source = policy(ip(reply), rfc6724);
    const auto target = policy(ip(destination), rfc6724);
    // All policy values fit the low byte of the little-endian field.
    reply[30] = static_cast<std::byte>(source.label);
    reply[32] = static_cast<std::byte>(source.precedence);
    reply[34] = static_cast<std::byte>(target.label);
    reply[36] = static_cast<std::byte>(target.precedence);
    return enqueue(std::move(reply));
}

} // namespace ilemu::bsd::kernel_control
