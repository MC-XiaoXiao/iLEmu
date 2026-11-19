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
#include "kernel/local_socket_receive.hpp"
#include "kernel/virtual_udp_error.hpp"
#include "network/darwin_network_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "network/darwin_socket_abi.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <deque>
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
    std::optional<SocketPairEndpoint> local_endpoint;
    std::weak_ptr<NetworkSocket> datagram_peer;
    std::deque<std::vector<std::byte>> local_datagrams;
    std::uint64_t datagram_generation { };
    SocketOptions options;
};

namespace {

    namespace error = darwin::error;
    namespace socket_abi = darwin::socket;
    constexpr std::uint32_t message_too_large = 40;
    constexpr std::uint32_t inappropriate_protocol = 41;
    constexpr std::uint32_t unsupported_socket_type = 44;
    constexpr std::uint32_t unsupported_address_family = 47;
    constexpr std::uint32_t no_buffer_space = 55;
    constexpr std::uint32_t already_connected = 56;
    constexpr std::uint32_t connection_refused = 61;
    constexpr std::size_t local_datagram_maximum = 2048;
    constexpr std::size_t local_datagram_receive_space = 4096;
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

std::optional<Arm64DarwinKernel::SocketReady>
Arm64DarwinKernel::socket_kevent_ready(int fd, bool read) const
{
    const auto found = sockets_.find(fd);
    if (found == sockets_.end())
        return std::nullopt;
    const auto& socket = *found->second.socket;
    if (socket.local_endpoint) {
        const auto& endpoint = *socket.local_endpoint;
        std::lock_guard lock { shared_state_->socket_mutex };
        if (!read)
            return SocketReady { };
        if (socket.type == socket_abi::datagram) {
            if (!socket.local_datagrams.empty())
                return SocketReady { static_cast<std::int64_t>(
                    socket.local_datagrams.front().size()), false,
                    socket.datagram_generation };
            if (!endpoint.local_read_open())
                return SocketReady { .eof = true };
            return std::nullopt;
        }
        const auto& queue = endpoint.receive_queue();
        const auto count = queue.bytes.size();
        const auto eof = !endpoint.local_read_open() || !endpoint.peer_write_open();
        if (count != 0 || eof) {
            const auto generation = (queue.read_offset + count) * 2U + eof;
            return SocketReady { static_cast<std::int64_t>(count), eof, generation };
        }
    } else if (socket.host) {
        if (read && socket.host->readable())
            return SocketReady { static_cast<std::int64_t>(
                socket.host->pending_bytes().transferred) };
        if (!read && socket.host->writable())
            return SocketReady { };
    } else if (socket.udp) {
        if (read && socket.udp->readable())
            return SocketReady { static_cast<std::int64_t>(
                socket.udp->pending_bytes()) };
        if (!read && socket.udp->writable())
            return SocketReady { };
    }
    return std::nullopt;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::socket_pair(
    const Arguments& args)
{
    const auto family = static_cast<std::uint32_t>(args[0]);
    const auto type = static_cast<std::uint32_t>(args[1]);
    if (family != socket_abi::local)
        return ReturnValue::failure(unsupported_address_family);
    if (static_cast<std::uint32_t>(args[2]) != 0 ||
        (type != socket_abi::stream && type != socket_abi::datagram))
        return ReturnValue::failure(error::protocol_not_supported);

    const auto first = available_descriptor();
    const auto second = first >= 0 ? available_descriptor(first + 1) : -1;
    if (second < 0)
        return ReturnValue::failure(error::too_many_open_files);

    std::uint32_t pair;
    {
        std::lock_guard lock { shared_state_->socket_mutex };
        pair = shared_state_->next_socket_pair++;
    }
    auto endpoints = make_socket_pair_endpoints(pair, type);
    auto make_socket = [&](SocketPairEndpoint endpoint) {
        endpoint.note_sender(process_->pid);
        if (type == socket_abi::stream) {
            endpoint.peer_credentials.emplace(
                process_->effective_uid, process_->effective_gid);
        }
        auto socket = std::make_shared<NetworkSocket>();
        socket->family = family;
        socket->type = type;
        socket->local_endpoint.emplace(std::move(endpoint));
        return socket;
    };
    auto left = make_socket(std::move(endpoints.first));
    auto right = make_socket(std::move(endpoints.second));
    if (type == socket_abi::datagram) {
        left->datagram_peer = right;
        right->datagram_peer = left;
    }
    const std::array descriptors { static_cast<std::uint32_t>(first),
        static_cast<std::uint32_t>(second) };
    if (!memory_.copy_to_user(args[3], std::as_bytes(std::span(descriptors))))
        return ReturnValue::failure(error::bad_address);

    sockets_.emplace(first, OpenSocket { std::move(left) });
    sockets_.emplace(second, OpenSocket { std::move(right) });
    output_.write("[network] arm64 socketpair pid=" + std::to_string(process_->pid) +
                  " pair=" + std::to_string(pair) + " type=" +
                  std::to_string(type) + " fds=" + std::to_string(first) + "," +
                  std::to_string(second) + "\n");
    return { };
}

std::optional<Arm64DarwinKernel::ReturnValue> Arm64DarwinKernel::receive_socket(
    NetworkSocket& socket, std::uint64_t address, std::size_t length)
{
    auto& endpoint = *socket.local_endpoint;
    std::lock_guard lock { shared_state_->socket_mutex };
    if (socket.type == socket_abi::datagram) {
        if (socket.local_datagrams.empty())
            return endpoint.local_read_open() ? std::nullopt
                                              : std::optional(ReturnValue { });
        const auto& packet = socket.local_datagrams.front();
        const auto count = std::min(length, packet.size());
        if (!memory_.copy_to_user(address, std::span(packet).first(count)))
            return ReturnValue::failure(error::bad_address);
        socket.local_datagrams.pop_front();
        return ReturnValue { .first = count };
    }

    auto& queue = endpoint.receive_queue();
    const auto result = LocalSocketReceive::read(queue.bytes, queue.ancillary,
        queue.read_offset, length,
        !endpoint.local_read_open() || !endpoint.peer_write_open(),
        [&](std::span<const std::byte> bytes, std::size_t offset) {
            return memory_.copy_to_user(address + offset, bytes);
        },
        [](const auto&) { return 0U; });
    if (!result.ready)
        return std::nullopt;
    if (result.error != 0)
        return ReturnValue::failure(result.error);
    return ReturnValue { .first = result.transferred };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::read_socket(int fd,
    std::uint64_t address, std::uint64_t length)
{
    const auto socket = sockets_.at(fd).socket;
    if (!socket->local_endpoint)
        return ReturnValue::failure(error::not_supported);
    if (length > bsd_support::maximum_io)
        return ReturnValue::failure(error::invalid_argument);
    if (length == 0)
        return { };
    if (!memory_.accessible(address, length, MemoryPermission::Write))
        return ReturnValue::failure(error::bad_address);

    if (const auto result = receive_socket(*socket, address, length))
        return *result;
    if ((socket->status & darwin::open_flag::non_block) != 0)
        return ReturnValue::failure(error::would_block);
    socket_read_waits_.emplace(current_thread_slot_,
        SocketReadWait { socket, address, static_cast<std::size_t>(length) });
    thread_blocked_ = true;
    return { };
}

void Arm64DarwinKernel::collect_ready_socket_reads(
    std::vector<Arm64ThreadWake>& ready)
{
    for (auto entry = socket_read_waits_.begin();
        entry != socket_read_waits_.end();) {
        const auto& [slot, wait] = *entry;
        const auto result = receive_socket(*wait.socket, wait.address, wait.length);
        if (!result) {
            ++entry;
            continue;
        }
        ready.push_back({ slot, result->error != 0 ? result->error : result->first,
            result->error != 0 });
        entry = socket_read_waits_.erase(entry);
    }
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::send_local_socket(
    NetworkSocket& socket, std::vector<std::byte> bytes)
{
    const auto count = bytes.size();
    const auto& endpoint = *socket.local_endpoint;
    std::lock_guard lock { shared_state_->socket_mutex };
    if (!endpoint.local_write_open())
        return ReturnValue::failure(error::broken_pipe);
    if (socket.type == socket_abi::datagram) {
        if (count > local_datagram_maximum)
            return ReturnValue::failure(message_too_large);
        const auto peer = socket.datagram_peer.lock();
        if (!peer || !endpoint.peer_read_open())
            return ReturnValue::failure(error::not_connected);
        std::size_t pending = 0;
        for (const auto& packet : peer->local_datagrams)
            pending += packet.size() + 2U; // AF_LOCAL source address.
        if (pending + count + 2U > local_datagram_receive_space)
            return ReturnValue::failure(no_buffer_space);
        peer->local_datagrams.push_back(std::move(bytes));
        ++peer->datagram_generation;
    } else {
        const auto queue = endpoint.send_queue();
        if (!queue)
            return ReturnValue::failure(error::broken_pipe);
        queue->bytes.insert(queue->bytes.end(), bytes.begin(), bytes.end());
    }
    endpoint.note_sender(process_->pid);
    shared_state_->note_io_event_transition();
    return { .first = count };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::write_socket(int fd,
    std::uint64_t address, std::uint64_t length)
{
    auto& socket = *sockets_.at(fd).socket;
    if (!socket.local_endpoint)
        return ReturnValue::failure(error::not_supported);
    if (length > bsd_support::maximum_io)
        return ReturnValue::failure(error::invalid_argument);
    if (length == 0 && socket.type == socket_abi::stream)
        return { };

    std::vector<std::byte> bytes(static_cast<std::size_t>(length));
    if (!memory_.copy_out(address, bytes))
        return ReturnValue::failure(error::bad_address);
    return send_local_socket(socket, std::move(bytes));
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::socket_fcntl(
    const Arguments& args)
{
    namespace command = darwin::fcntl_command;
    auto& open = sockets_.at(descriptor(args[0]));
    auto& socket = *open.socket;
    const auto operation = static_cast<std::uint32_t>(args[1]);
    switch (operation) {
    case command::duplicate_descriptor:
    case command::duplicate_descriptor_close_on_exec: {
        const auto minimum = descriptor(args[2]);
        if (minimum < 0 || minimum >= maximum_file_descriptors)
            return ReturnValue::failure(error::invalid_argument);
        const auto target = available_descriptor(minimum);
        if (target < 0)
            return ReturnValue::failure(error::too_many_open_files);
        sockets_.emplace(target, OpenSocket { open.socket,
            operation == command::duplicate_descriptor_close_on_exec });
        return { .first = static_cast<std::uint64_t>(target) };
    }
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
    if (number == darwin::syscall::socket_pair)
        return socket_pair(args);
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
        if (socket.local_endpoint)
            return ReturnValue::failure(
                binding ? error::invalid_argument : already_connected);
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
        } else if (socket.local_endpoint) {
            // XNU represents an unnamed Unix endpoint as struct sockaddr.
            address.resize(16);
            address[0] = static_cast<std::byte>(address.size());
            address[1] = static_cast<std::byte>(local);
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
        if (socket.local_endpoint) {
            if (!address.empty())
                return ReturnValue::failure(already_connected);
            return send_local_socket(socket, std::move(bytes));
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
        if (socket.local_endpoint) {
            std::lock_guard lock { shared_state_->socket_mutex };
            if (args[1] != shutdown_write) {
                socket.local_endpoint->shutdown_read();
                socket.local_datagrams.clear();
            }
            if (args[1] != shutdown_read)
                socket.local_endpoint->shutdown_write();
            shared_state_->note_io_event_transition();
            return { };
        }
        return ReturnValue::failure(
            socket.host ? host_error(socket.host->shutdown(
                              static_cast<std::uint32_t>(args[1])))
                        : error::not_connected);
    default:
        return ReturnValue::failure(error::not_supported);
    }
}

} // namespace ilemu
