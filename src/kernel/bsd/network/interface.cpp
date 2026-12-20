// SPDX-License-Identifier: MPL-2.0
// Darwin ARM32 interface queries. See bsd/sys/sockio.h, bsd/net/if.h,
// bsd/net/if.c and bsd/netinet/in.c in xnu-792.24.17 to xnu-3248.60.10.
#include "kernel/kernel_network.hpp"

#include "foundation/address_space.hpp"
#include "foundation/darwin_errno.hpp"

#include <algorithm>
#include <array>
#include <initializer_list>

namespace ilemu::kernel_network {
namespace {
    namespace net = darwin::network;
    namespace error = darwin::error;
    using Interface = KernelSharedState::NetworkInterface;

    constexpr std::uint32_t minimum_mtu = 68;
    constexpr std::uint32_t maximum_mtu = 65'535;
    constexpr std::uint64_t flag_autoconfiguring = 0x1;
    constexpr std::uint64_t flag_arp_link_local = 0x800;
    constexpr std::uint64_t flag_expensive = 0x4000;

    bool is_wifi(const Interface& interface)
    {
        return interface.media_type == net::media_type_ieee80211;
    }

    std::uint32_t network_signature(AddressSpace& memory, Interface& interface,
        std::uint32_t request, bool set)
    {
        // if_nsreq has IFNAMSIZ, one byte each for family and length,
        // two reserved flag bytes and IFNET_SIGNATURELEN opaque bytes.
        std::array<std::byte, 40> record;
        if (!memory.copy_out(request, record))
            return error::bad_address;
        const auto family = std::to_integer<std::uint8_t>(record[16]);
        if (family != net::address_family_inet &&
            family != net::address_family_inet6)
            return error::invalid_argument;
        auto& signature = family == net::address_family_inet
                              ? interface.ipv4_signature
                              : interface.ipv6_signature;
        if (set) {
            const auto length = std::to_integer<std::uint8_t>(record[17]);
            if (length > signature.data.size())
                return error::invalid_argument;
            signature = { };
            signature.length = length;
            std::copy_n(record.begin() + 20, length, signature.data.begin());
            return 0;
        }
        if (!signature.length)
            return error::no_entry;
        record[17] = static_cast<std::byte>(signature.length);
        record[18] = record[19] = std::byte { 0 };
        std::copy_n(
            signature.data.begin(), signature.length, record.begin() + 20);
        return memory.copy_to_user(request, record) ? 0U : error::bad_address;
    }

    std::uint32_t media_info(
        AddressSpace& memory, const Interface& interface, std::uint32_t request)
    {
        constexpr auto size = net::interface_media_list_offset + 4;
        if (!memory.accessible(request, size,
                MemoryPermission::Read | MemoryPermission::Write))
            return error::bad_address;
        const auto capacity =
            memory.read32(request + net::interface_media_count_offset);
        const auto list =
            memory.read32(request + net::interface_media_list_offset);
        if (!capacity || !list)
            return error::bad_address;
        const auto type = interface.media_type;
        const auto automatic = type | net::media_subtype_auto;
        const auto current = type == net::media_type_ethernet
                                 ? type | net::media_subtype_100_tx |
                                       net::media_option_full_duplex
                                 : automatic;
        const std::array modes { automatic, current };
        const auto count = !type ? 0U : current == automatic ? 1U : 2U;
        if (*list && count && *capacity) {
            const auto copied = std::min(*capacity, count);
            if (!memory.accessible(*list, copied * 4, MemoryPermission::Write))
                return error::bad_address;
            for (std::uint32_t index = 0; index < copied; ++index) {
                if (!memory.write32(*list + index * 4, modes[index]))
                    return error::bad_address;
            }
        }
        constexpr auto running =
            net::interface_flag_up | net::interface_flag_running;
        const bool active = (interface.flags & running) == running;
        const auto status = type ? net::media_status_valid |
                                       (active ? net::media_status_active : 0U)
                                 : 0U;
        if (!memory.write32(
                request + net::interface_media_current_offset, current) ||
            !memory.write32(request + net::interface_media_mask_offset, 0) ||
            !memory.write32(
                request + net::interface_media_status_offset, status) ||
            !memory.write32(
                request + net::interface_media_active_offset, current) ||
            !memory.write32(request + net::interface_media_count_offset, count))
            return error::bad_address;
        return 0;
    }
} // namespace

std::uint32_t functional_type(const Interface& interface)
{
    if (interface.family == net::interface_family_loopback)
        return 1; // IFRTYPE_FUNCTIONAL_LOOPBACK
    if (is_wifi(interface))
        return 3; // IFRTYPE_FUNCTIONAL_WIFI_INFRA
    return interface.type == net::interface_type_ethernet ? 2U : 0U;
}

std::optional<std::uint32_t> interface_ioctl(AddressSpace& memory,
    Interface& interface, std::uint32_t command, std::uint32_t request,
    bool ipv6, bool privileged)
{
    const auto identity = net::ioctl_identity(command);
    const auto request_size = (command >> 16) & 0x1fffU;
    if (identity == net::ioctl_get_interface_media && request_size == 40)
        return media_info(memory, interface, request);
    constexpr auto set_signature = 0xc02869aeU; // SIOCSIFNETSIGNATURE
    constexpr auto get_signature = 0xc02869afU; // SIOCGIFNETSIGNATURE
    if (command == set_signature || command == get_signature)
        return network_signature(
            memory, interface, request, command == set_signature);

    // A 32-bit ifreq carries a 16-byte name followed by a 16-byte union.
    // SIOCGIFAGENTIDS32 has only a count and a pointer after the name.
    constexpr auto get_agent_ids = 0xc01869a7U;
    constexpr auto ifreq_size = 32U;
    if (command != get_agent_ids && request_size != ifreq_size)
        return std::nullopt;
    const auto size = command == get_agent_ids ? 24U : ifreq_size;
    if (!memory.accessible(request, size, MemoryPermission::Read))
        return error::bad_address;
    const auto value = request + net::interface_request_value_offset;
    const auto write = [&](std::initializer_list<std::uint32_t> words) {
        if (!memory.accessible(
                value, words.size() * 4, MemoryPermission::Write))
            return error::bad_address;
        auto location = value;
        for (const auto word : words) {
            if (!memory.write32(location, word))
                return error::bad_address;
            location += 4;
        }
        return 0U;
    };
    const auto set_flag = [&](std::uint64_t flag) {
        if (!privileged)
            return error::operation_not_permitted;
        const auto enable = memory.read32(value);
        if (!enable)
            return error::bad_address;
        if (*enable)
            interface.extended_flags |= flag;
        else
            interface.extended_flags &= ~flag;
        return 0U;
    };

    switch (command) {
    case 0xc020699fU: // SIOCGIFTYPE: framing, family and subfamily
        return write({ interface.type, interface.family,
            is_wifi(interface) ? 3U : 0U }); // IFRTYPE_SUBFAMILY_WIFI
    case 0xc02069adU: // SIOCGIFFUNCTIONALTYPE
        return write({ functional_type(interface) });
    case 0xc020698aU: { // SIOCGIFLINKQUALITYMETRIC
        // IFNET_LQM_THRESH_GOOD, UNKNOWN (powered but idle), or OFF.
        const auto quality = interface.flags & net::interface_flag_running ? 100
                             : interface.flags & net::interface_flag_up    ? -1
                                                                           : -2;
        return write({ static_cast<std::uint32_t>(quality) });
    }
    case 0xc020699eU: { // SIOCGIFLLADDR, sockaddr with AF_LINK and raw MAC
        if (!interface.link_address_length)
            return error::address_not_available;
        std::array<std::byte, 16> address { std::byte {
                                                interface.link_address_length },
            std::byte { net::address_family_link } };
        std::ranges::copy(interface.link_address, address.begin() + 2);
        return memory.copy_to_user(value, address) ? 0U : error::bad_address;
    }
    case 0xc0206988U: // SIOCGIFWAKEFLAGS: no wake-on-LAN support
    case 0xc020699dU: // SIOCGIFDELEGATE: no delegated interface
    case get_agent_ids: // SIOCGIFAGENTIDS32: no network agents
        return write({ 0 });
    case 0xc020695bU: // SIOCGIFCAP: supported and enabled offloads
        return write({ 0, 0 });
    case 0xc020698eU: // SIOCGIFEFLAGS
        return memory.write64(value, interface.extended_flags)
                   ? 0U
                   : error::bad_address;
    case 0xc02069a0U: // SIOCGIFEXPENSIVE
        return write({ (interface.extended_flags & flag_expensive) ? 1U : 0U });
    case 0xc02069a1U: // SIOCSIFEXPENSIVE
        return set_flag(flag_expensive);
    case 0xc0206944U: // SIOCGIFDEVMTU
        return write({ interface.mtu, minimum_mtu, maximum_mtu });
    }
    switch (identity) {
    case net::ioctl_get_interface_mtu:
        return write({ interface.mtu });
    case net::ioctl_set_interface_mtu: {
        const auto mtu = memory.read32(value);
        if (!mtu)
            return error::bad_address;
        if (*mtu < minimum_mtu || *mtu > maximum_mtu)
            return error::invalid_argument;
        interface.mtu = *mtu;
        return 0;
    }
    case net::ioctl_set_interface_media: {
        const auto media = memory.read32(value);
        if (!media)
            return error::bad_address;
        if (!interface.media_type ||
            (*media & net::media_type_mask) != interface.media_type)
            return error::invalid_argument;
        return 0;
    }
    }
    if (ipv6)
        return std::nullopt;
    switch (command) {
    case 0xc0206926U: // SIOCAUTOADDR
        return set_flag(flag_autoconfiguring);
    case 0xc0206928U: // SIOCARPIPLL
        return set_flag(flag_arp_link_local);
    case 0xc0206950U: // SIOCPROTOATTACH: the virtual stack already owns IPv4
        return privileged ? error::file_exists : error::operation_not_permitted;
    case 0xc0206921U: // SIOCGIFADDR
    case 0xc0206923U: // SIOCGIFBRDADDR
    case 0xc0206925U: { // SIOCGIFNETMASK
        if (!interface.has_ipv4)
            return error::address_not_available;
        if (command == 0xc0206923U &&
            !(interface.flags & net::interface_flag_broadcast))
            return error::invalid_argument;
        const auto& address = command == 0xc0206921U ? interface.ipv4_address
                              : command == 0xc0206923U
                                  ? interface.ipv4_broadcast
                                  : interface.ipv4_netmask;
        return memory.copy_to_user(value, address) ? 0U : error::bad_address;
    }
    default:
        return std::nullopt;
    }
}
} // namespace ilemu::kernel_network
