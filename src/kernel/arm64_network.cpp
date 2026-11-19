// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"

#include "bsd/support.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_network.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "kernel/virtual_udp_error.hpp"
#include "network/darwin_network_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "network/darwin_socket_abi.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <span>
#include <vector>

namespace ilemu {

struct Arm64DarwinKernel::NetworkSocket {
    std::uint32_t family { };
    std::uint32_t type { };
    std::uint32_t status { darwin::open_flag::read_write };
    std::shared_ptr<HostSocket> host;
    std::shared_ptr<bsd::VirtualUdpSocket> udp;
    std::shared_ptr<bsd::IsolatedStreamSocket> isolated_stream;
    SocketOptions options;
};

namespace {

    namespace error = darwin::error;
    namespace socket_abi = darwin::socket;
    constexpr std::uint32_t inappropriate_protocol = 41;
    constexpr std::uint32_t unsupported_socket_type = 44;
    constexpr std::uint32_t unsupported_address_family = 47;
    constexpr std::uint32_t connection_refused = 61;
    constexpr std::size_t unix_address_size = 106; // Darwin sockaddr_un.

    int descriptor(std::uint64_t value)
    {
        return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(value));
    }

    std::uint32_t host_error(const HostSocketResult& result)
    {
        if (result.status == HostSocketStatus::WouldBlock)
            return error::would_block;
        return result.darwin_error;
    }

} // namespace

std::optional<std::int64_t> Arm64DarwinKernel::socket_kevent_ready(int fd, bool read) const
{
    const auto found = sockets_.find(fd);
    if (found == sockets_.end())
        return std::nullopt;
    const auto& socket = *found->second.socket;
    if (socket.host) {
        if (read && socket.host->readable())
            return static_cast<std::int64_t>(socket.host->pending_bytes().transferred);
        if (!read && socket.host->writable())
            return 0;
    } else if (socket.udp) {
        if (read && socket.udp->readable())
            return static_cast<std::int64_t>(socket.udp->pending_bytes());
        if (!read && socket.udp->writable())
            return 0;
    }
    return std::nullopt;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::socket_fcntl(
    const Arguments& args)
{
    namespace command = darwin::fcntl_command;
    auto& open = sockets_.at(descriptor(args[0]));
    auto& socket = *open.socket;
    switch (args[1]) {
    case command::get_descriptor_flags:
        return { .first = open.close_on_exec ? 1U : 0U };
    case command::set_descriptor_flags:
        open.close_on_exec = (args[2] & 1U) != 0;
        return { };
    case command::get_status_flags:
        return { .first = socket.status };
    case command::set_status_flags: {
        constexpr auto changeable =
            darwin::open_flag::non_block | darwin::open_flag::asynchronous;
        socket.status = (socket.status & ~changeable) |
                        (static_cast<std::uint32_t>(args[2]) & changeable);
        return { };
    }
    default:
        return ReturnValue::failure(error::invalid_argument);
    }
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::sysctl_route_interfaces(
    const Arguments& args)
{
    if (args[1] != 6)
        return ReturnValue::failure(error::invalid_argument);
    if (args[4] != 0 && args[5] != 0)
        return ReturnValue::failure(error::operation_not_permitted);
    const auto family = memory_.read32(args[0] + 12U);
    const auto operation = memory_.read32(args[0] + 16U);
    const auto index = memory_.read32(args[0] + 20U);
    if (!family || !operation || !index)
        return ReturnValue::failure(error::bad_address);
    if (*operation != darwin::route::sysctl_interface_list)
        return ReturnValue::failure(error::invalid_argument);

    const auto capacity = args[3] != 0
                            ? memory_.read64(args[3])
                            : std::optional<std::uint64_t> { 0 };
    if (!capacity)
        return ReturnValue::failure(error::bad_address);
    const auto records = darwin::network::make_route_interface_list(
        kernel_network::snapshot_interfaces(*shared_state_),
        static_cast<std::uint8_t>(*family), *index);
    const auto fits = args[2] == 0 || *capacity >= records.size();
    if (fits && args[2] != 0 && !memory_.copy_to_user(args[2], records))
        return ReturnValue::failure(error::bad_address);
    if (args[3] != 0 && !memory_.write64(args[3], fits ? records.size() : 0))
        return ReturnValue::failure(error::bad_address);
    return fits ? ReturnValue { } : ReturnValue::failure(error::no_memory);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::socket_call(
    std::uint32_t number, const Arguments& args)
{
    using namespace socket_abi;
    if (number == 97) {
        const auto family = static_cast<std::uint32_t>(args[0]);
        const auto type = static_cast<std::uint32_t>(args[1]);
        const auto protocol = static_cast<std::uint32_t>(args[2]);
        const bool ip = family == darwin::network::address_family_inet ||
                        family == darwin::network::address_family_inet6;
        if (!ip && family != local)
            return ReturnValue::failure(unsupported_address_family);
        if (type != stream && type != datagram &&
            !(family == local && type == sequenced_packet))
            return ReturnValue::failure(unsupported_socket_type);
        if (protocol != 0 && (!ip || protocol != (type == stream ? 6U : 17U)))
            return ReturnValue::failure(error::protocol_not_supported);
        const auto fd = available_descriptor();
        if (fd < 0)
            return ReturnValue::failure(error::too_many_open_files);

        auto socket = std::make_shared<NetworkSocket>();
        socket->family = family;
        socket->type = type;
        if (ip && network_policy_ != HostNetworkPolicy::Isolated) {
            const auto created =
                HostSocket::create(network_policy_, family, type, protocol);
            if (!created.socket)
                return ReturnValue::failure(created.darwin_error);
            socket->host = created.socket;
        } else if (ip && type == datagram) {
            socket->udp = shared_state_->virtual_udp_network->create(
                family, process_->effective_uid);
        } else if (ip) {
            socket->isolated_stream =
                shared_state_->isolated_stream_network->create(
                    family, process_->effective_uid);
        }
        sockets_.emplace(fd, OpenSocket { std::move(socket) });
        return { .first = static_cast<std::uint64_t>(fd) };
    }

    const auto fd = descriptor(args[0]);
    const auto found = sockets_.find(fd);
    if (found == sockets_.end()) {
        return ReturnValue::failure(
            files_.contains(fd) || console_fds_.contains(fd)
                ? 38U
                : error::bad_file_descriptor); // ENOTSOCK
    }
    auto& socket = *found->second.socket;

    switch (number) {
    case 98: // connect
    case 409: // connect_nocancel
    case 104: { // bind
        const bool binding = number == 104;
        if (args[2] < 2 || args[2] > 255)
            return ReturnValue::failure(error::invalid_argument);
        std::vector<std::byte> address(static_cast<std::size_t>(args[2]));
        if (!memory_.copy_out(args[1], address))
            return ReturnValue::failure(error::bad_address);
        if (socket.host)
            return ReturnValue::failure(
                host_error(binding ? socket.host->bind(address)
                                   : socket.host->connect(address)));
        if (socket.udp)
            return ReturnValue::failure(
                virtual_udp_error(binding ? socket.udp->bind(address)
                                          : socket.udp->connect(address)));
        if (socket.isolated_stream)
            return ReturnValue::failure(
                binding ? socket.isolated_stream->bind(address)
                        : socket.isolated_stream->connect_error());

        if (address[1] != static_cast<std::byte>(local))
            return ReturnValue::failure(unsupported_address_family);
        if (address.size() > unix_address_size)
            return ReturnValue::failure(error::invalid_argument);
        const auto* data = reinterpret_cast<const char*>(address.data() + 2);
        const auto* end = std::find(data, data + address.size() - 2, '\0');
        const std::string_view path(data, static_cast<std::size_t>(end - data));
        if (path.empty())
            return ReturnValue::failure(error::no_entry);
        const auto host = resolve_guest_path(path, !binding);
        if (host.empty())
            return ReturnValue::failure(error::permission_denied);
        if (!binding) {
            output_.write("[network] arm64 connect family=AF_UNIX " +
                          std::string(path) + "\n");
            std::lock_guard lock { shared_state_->socket_mutex };
            const auto key = host.generic_string();
            if (shared_state_->unix_socket_nodes.contains(key)) {
                const auto listener = shared_state_->unix_listeners.find(key);
                if (listener != shared_state_->unix_listeners.end() &&
                    !listener->second.expired() && socket.type != stream)
                    return ReturnValue::failure(inappropriate_protocol);
                return ReturnValue::failure(connection_refused);
            }
            std::error_code status_error;
            const auto status = std::filesystem::status(host, status_error);
            return ReturnValue::failure(
                std::filesystem::exists(status)
                    ? connection_refused
                    : bsd_support::darwin_filesystem_error(
                          status_error, error::no_entry));
        }
        return ReturnValue::failure(error::not_supported);
    }
    case 105: { // setsockopt
        const auto level = static_cast<std::uint32_t>(args[1]);
        const auto option = static_cast<std::uint32_t>(args[2]);
        const auto fixed = SocketOptions::input_size(level, option);
        if ((fixed && args[4] < *fixed) || args[4] > 1024)
            return ReturnValue::failure(error::invalid_argument);
        std::vector<std::byte> value(
            fixed.value_or(static_cast<std::size_t>(args[4])));
        if (!memory_.copy_out(args[3], value))
            return ReturnValue::failure(error::bad_address);
        return ReturnValue::failure(socket.options.update(
            level, option, std::move(value), [&](const auto& bytes) {
                if (socket.host)
                    return host_error(
                        socket.host->set_option(level, option, bytes));
                if (socket.udp && level != option_level)
                    return virtual_udp_error(
                        socket.udp->set_option(level, option, bytes));
                if (!fixed)
                    return error::no_protocol_option;
                if (socket.isolated_stream)
                    socket.isolated_stream->set_option(level, option, bytes);
                if (socket.udp && (option == option_reuse_address ||
                                      option == option_reuse_port ||
                                      option == option_reuse_share_uid))
                    return virtual_udp_error(
                        socket.udp->set_option(level, option, bytes));
                return 0U;
            }));
    }
    case 118: { // getsockopt
        const auto level = static_cast<std::uint32_t>(args[1]);
        const auto option = static_cast<std::uint32_t>(args[2]);
        const auto capacity = memory_.read32(args[4]);
        if (!capacity)
            return ReturnValue::failure(error::bad_address);
        auto value = socket.options.get(level, option);
        if (!value && level == option_level &&
            (option == option_type || option == option_error)) {
            const std::uint32_t scalar =
                option == option_type ? socket.type
                : socket.host         ? socket.host->socket_error().darwin_error
                                      : 0U;
            const auto bytes = std::as_bytes(std::span(&scalar, 1));
            value = std::vector<std::byte>(bytes.begin(), bytes.end());
        }
        if (!value)
            return ReturnValue::failure(error::no_protocol_option);
        const auto count = std::min<std::size_t>(*capacity, value->size());
        if (!memory_.copy_to_user(args[3], std::span(*value).first(count)) ||
            !memory_.write32(args[4], static_cast<std::uint32_t>(count)))
            return ReturnValue::failure(error::bad_address);
        return { };
    }
    case 31: // getpeername
    case 32: { // getsockname
        const bool peer = number == 31;
        std::vector<std::byte> address;
        if (socket.host) {
            auto result = peer ? socket.host->peer_address()
                               : socket.host->local_address();
            if (const auto error_code = host_error(result))
                return ReturnValue::failure(error_code);
            address = std::move(result.address);
        } else if (socket.udp) {
            address = peer ? socket.udp->peer_address().value_or(
                                 std::vector<std::byte> { })
                           : socket.udp->local_address();
        } else if (!peer && socket.isolated_stream) {
            address = socket.isolated_stream->local_address();
        } else if (!peer) {
            address = { std::byte { 2 },
                static_cast<std::byte>(socket.family) };
        }
        if (address.empty())
            return ReturnValue::failure(error::not_connected);
        const auto capacity = memory_.read32(args[2]);
        if (!capacity)
            return ReturnValue::failure(error::bad_address);
        const auto count = std::min<std::size_t>(*capacity, address.size());
        if (!memory_.copy_to_user(args[1], std::span(address).first(count)) ||
            !memory_.write32(args[2], static_cast<std::uint32_t>(count)))
            return ReturnValue::failure(error::bad_address);
        return { };
    }
    case 133: // sendto
    case 413: { // sendto_nocancel
        if (args[2] > bsd_support::maximum_io || args[5] > 255 ||
            (args[4] == 0 && args[5] != 0))
            return ReturnValue::failure(error::invalid_argument);
        std::vector<std::byte> bytes(static_cast<std::size_t>(args[2]));
        std::vector<std::byte> address(static_cast<std::size_t>(args[5]));
        if (!memory_.copy_out(args[1], bytes) ||
            (!address.empty() && !memory_.copy_out(args[4], address)))
            return ReturnValue::failure(error::bad_address);
        if (socket.host) {
            const auto result = socket.host->send(bytes, address);
            if (const auto error_code = host_error(result))
                return ReturnValue::failure(error_code);
            return { .first = result.transferred };
        }
        if (!socket.udp)
            return ReturnValue::failure(error::not_connected);
        if (const auto error_code = virtual_udp_error(
                address.empty() ? socket.udp->send(bytes)
                                : socket.udp->send(bytes, address)))
            return ReturnValue::failure(error_code);
        return { .first = bytes.size() };
    }
    case 134: // shutdown
        if (args[1] > shutdown_read_write)
            return ReturnValue::failure(error::invalid_argument);
        return ReturnValue::failure(
            socket.host ? host_error(socket.host->shutdown(
                              static_cast<std::uint32_t>(args[1])))
                        : error::not_connected);
    default:
        return ReturnValue::failure(error::not_supported);
    }
}

} // namespace ilemu
