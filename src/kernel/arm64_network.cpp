// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"

#include "arm64_network_socket.hpp"

#include "bsd/security/sandbox.hpp"
#include "bsd/support.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_kernel_control_abi.hpp"
#include "kernel/kernel_network.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "kernel/local_socket_receive.hpp"
#include "kernel/virtual_udp_error.hpp"
#include "network/darwin_network_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "network/darwin_socket_abi.hpp"
#include "network/wifi_state.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <deque>
#include <iterator>
#include <limits>
#include <span>
#include <vector>

namespace ilemu {

namespace {

    namespace error = darwin::error;
    namespace socket_abi = darwin::socket;
    namespace ctl = darwin::kernel_control;
    constexpr std::uint32_t not_socket = 38;
    constexpr std::uint32_t message_too_large = 40;
    constexpr std::uint32_t inappropriate_protocol = 41;
    constexpr std::uint32_t unsupported_socket_type = 44;
    constexpr std::uint32_t unsupported_address_family = 47;
    constexpr std::uint32_t no_buffer_space = 55;
    constexpr std::uint32_t already_connected = 56;
    constexpr std::uint32_t connection_refused = 61;
    constexpr std::size_t local_datagram_maximum = 2048;
    constexpr std::size_t local_datagram_receive_space = 4096;
    constexpr std::size_t socket_address_header_size = 2;
    constexpr std::uint32_t maximum_socket_address_size = 255; // Darwin SOCK_MAXADDRLEN.
    constexpr int maximum_listen_backlog = 128;  // Darwin SOMAXCONN.
    constexpr std::uint32_t readonly_filesystem = 30;
    constexpr std::uint32_t mount_read_only = 1;
    constexpr std::uint32_t interface_name_capacity = 16;
    // Darwin 13 user64_ifmediareq is packed to four bytes.
    constexpr std::uint32_t media_request_size = 44;
    constexpr std::uint32_t get_media64 = darwin::network::ioctl_get_interface_media |
        (media_request_size << 16U);
    // Stock N51 Apple80211BindToInterface uses user64_apple80211req.
    constexpr std::uint32_t get_apple80211_64 = 0xc02869c9U;
    constexpr std::uint32_t set_apple80211_64 = 0x802869c8U;
    constexpr std::uint32_t apple80211_request_size = 40;
    constexpr std::uint32_t apple80211_data_address_offset = 32;
    constexpr std::uint32_t apple80211_card_capabilities = 12;
    constexpr std::size_t n51_card_capability_size = 7;
    constexpr std::uint32_t apple80211_data_version = 1;
    constexpr std::uint32_t apple80211_power_changed = 1;
    constexpr std::uint32_t kernel_event_ieee80211_class = 6;
    constexpr std::uint32_t kernel_event_apple80211_subclass = 1;
    constexpr std::uint32_t get_event_id = 0x40046501U; // SIOCGKEVID
    constexpr std::uint32_t set_event_filter = 0x800c6502U; // SIOCSKEVFILT
    constexpr std::uint32_t get_event_filter = 0x400c6503U; // SIOCGKEVFILT
    constexpr std::array<std::byte, 16> unnamed_unix_peer {
        std::byte { 16 }, static_cast<std::byte>(socket_abi::local)
    };

    std::uint32_t connect_control_socket(
        Arm64SocketDescription& socket, std::vector<std::byte> address)
    {
        struct ControlAddress {
            std::uint8_t length;
            std::uint8_t family;
            std::uint16_t system;
            std::uint32_t identifier;
            std::uint32_t unit;
            std::array<std::uint32_t, ctl::socket_address_reserved_count>
                reserved;
        } peer;
        static_assert(sizeof(peer) == ctl::socket_address_size);
        if (address.size() != sizeof(peer))
            return error::invalid_argument;
        std::memcpy(&peer, address.data(), sizeof(peer));
        if (peer.length != sizeof(peer) ||
            peer.family != ctl::protocol_family_system ||
            peer.system != ctl::system_address_control ||
            std::ranges::any_of(
                peer.reserved, [](auto word) { return word != 0; }))
            return error::invalid_argument;
        if (!bsd::kernel_control::name_for_identifier(peer.identifier))
            return error::no_entry;
        const std::lock_guard lock { socket.control->mutex };
        if (socket.control->peer)
            return already_connected;
        socket.control->peer =
            bsd::kernel_control::Address { peer.identifier, peer.unit };
        socket.peer_address = std::move(address);
        return 0;
    }

    void post_apple80211_event_locked(KernelSharedState& shared,
        std::uint32_t code, std::optional<std::uint32_t> status = {})
    {
        constexpr auto name_size = darwin::network::interface_name_size;
        std::array<std::byte, name_size + sizeof(std::uint32_t)> payload {
            std::byte { 'e' }, std::byte { 'n' }, std::byte { '0' }
        };
        if (status)
            std::memcpy(payload.data() + name_size, &*status, sizeof(*status));
        kernel_network::post_kernel_event_locked(shared, kernel_event_ieee80211_class,
            kernel_event_apple80211_subclass, code, std::span { payload }.first(
                status ? payload.size() : name_size));
    }

    int descriptor(std::uint64_t value)
    {
        return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(value));
    }

    // Called under socket_mutex. Keep filtering at the event's publication
    // boundary, so changing the filter leaves already queued events readable.
    const KernelSharedState::KernelEvent* next_kernel_event(const KernelSharedState& shared,
        const Arm64SocketDescription::SystemEvents& subscription)
    {
        const auto& events = shared.kernel_events;
        if (events.empty())
            return nullptr;
        auto first = events.begin();
        const auto oldest = events.front().identifier;
        const auto newest = events.back().identifier;
        const auto next = subscription.next_identifier;
        // Publication orders the retained events by identifier except when
        // the 32-bit identifiers wrap inside the retained history.
        if (oldest < next && oldest <= newest) {
            if (newest < next)
                return nullptr;
            first = std::ranges::lower_bound(events, next,
                {}, &KernelSharedState::KernelEvent::identifier);
        }
        const auto matching = std::ranges::find_if(first, events.end(), [&](const auto& event) {
            if (event.identifier < next)
                return false;
            const auto limit = std::ranges::upper_bound(subscription.filters, event.identifier,
                {}, &Arm64SocketDescription::EventFilter::first_identifier);
            if (limit == subscription.filters.begin())
                return false;
            const auto [vendor, event_class, subclass] = std::prev(limit)->codes;
            constexpr auto any = darwin::network::kernel_event_any;
            return vendor == any || (vendor == event.vendor &&
                (event_class == any || (event_class == event.event_class &&
                    (subclass == any || subclass == event.event_subclass))));
        });
        return matching == events.end() ? nullptr : &*matching;
    }

    std::uint32_t host_error(const HostSocketResult& result)
    {
        if (result.status == HostSocketStatus::WouldBlock)
            return error::would_block;
        return result.darwin_error;
    }

    bool socket_path_access(const ProcessContext& process, std::uint32_t owner,
        std::uint32_t group, std::uint32_t mode, std::uint32_t requested)
    {
        if (process.effective_uid == 0)
            return true;
        if (process.effective_uid == owner)
            return ((mode >> 6U) & requested) == requested;
        for (std::uint32_t index = 0; index < process.groups.count(); ++index) {
            if (process.groups.at(index, process.effective_gid) == group)
                return ((mode >> 3U) & requested) == requested;
        }
        return (mode & requested) == requested;
    }

    class SocketPayload64 final : public SocketReceiveTarget {
    public:
        SocketPayload64(AddressSpace64& memory, std::uint64_t address)
            : memory_ { memory }, address_ { address } { }

        bool copy(std::span<const std::byte> bytes) override
        {
            fault = !memory_.copy_to_user(address_, bytes);
            return !fault;
        }

        bool fault { };

    private:
        AddressSpace64& memory_;
        std::uint64_t address_;
    };

} // namespace

void kernel_network::sync_arm64_wifi_link_locked(
    KernelSharedState& shared, HostNetworkPolicy policy)
{
    namespace net = darwin::network;
    if (!uses_host_sockets(policy) || !shared.arm64_wifi_state)
        return;

    const auto radio = shared.arm64_wifi_state->snapshot();
    const auto linked = radio.associated_access_point.has_value() && radio.ipv4.has_value();
    net::InterfaceSnapshot event_interface;
    {
        const std::lock_guard lock { shared.network_mutex };
        const auto entry = shared.network_interfaces.find("en0");
        if (entry == shared.network_interfaces.end())
            return;
        auto& interface = entry->second;
        if (linked == interface.has_ipv4)
            return;

        constexpr auto link_flags = net::interface_flag_up | net::interface_flag_running |
                                    net::interface_flag_output_active;
        if (linked) {
            const auto sockaddr = [](const virtual_network::Ipv4Address& bytes) {
                std::array<std::byte, 16> result {
                    std::byte { 16 }, static_cast<std::byte>(net::address_family_inet)
                };
                std::ranges::copy(bytes, result.begin() + 4);
                return result;
            };
            interface.flags |= link_flags;
            interface.has_ipv4 = true;
            interface.ipv4_address = sockaddr(radio.ipv4->address);
            interface.ipv4_netmask = sockaddr(radio.ipv4->netmask);
            interface.ipv4_broadcast = sockaddr(radio.ipv4->broadcast);
            if (policy == HostNetworkPolicy::Host)
                interface.ipv4_gateway = sockaddr(radio.ipv4->gateway);
            event_interface = make_interface_snapshot(entry->first, interface);
        } else {
            event_interface = make_interface_snapshot(entry->first, interface);
            interface.flags &= static_cast<std::uint16_t>(~link_flags);
            interface.has_ipv4 = false;
            interface.ipv4_address = { };
            interface.ipv4_netmask = { };
            interface.ipv4_broadcast = { };
            interface.ipv4_gateway = { };
        }
    }
    const auto link_data = net::make_network_event_data(event_interface);
    post_kernel_event_locked(shared, net::kernel_event_network_class,
        net::kernel_event_data_link_subclass,
        linked ? net::kernel_event_link_on : net::kernel_event_link_off, link_data);
    post_kernel_event_locked(shared, net::kernel_event_network_class,
        net::kernel_event_data_link_subclass, net::kernel_event_interface_flags_changed,
        link_data);
    post_kernel_event_locked(shared, net::kernel_event_network_class,
        net::kernel_event_inet_subclass,
        linked ? net::kernel_event_inet_new_address : net::kernel_event_inet_address_deleted,
        net::make_ipv4_network_event_data(event_interface));
}

std::uint32_t Arm64DarwinKernel::check_socket_endpoint(const NetworkSocket& socket,
    std::string_view operation, bool peer) const
{
    const std::lock_guard lock { shared_state_->mach_mutex };
    return check_socket_endpoint_locked(socket, operation, peer);
}

std::uint32_t Arm64DarwinKernel::check_socket_endpoint_locked(const NetworkSocket& socket,
    std::string_view operation, bool peer) const
{
    if (socket.pipe)
        return 0;
    const auto& canonical = peer ? socket.peer_guest_path : socket.local_guest_path;
    const auto& address = peer ? socket.peer_address : socket.local_address;
    std::optional<std::string_view> path;
    if (canonical)
        path = *canonical;
    else if (socket.family != socket_abi::local || address.empty())
        path = std::string_view { };
    return bsd::sandbox::enforce_locked(
        *shared_state_, process_->pid, { .operation = operation, .guest_path = path });
}

std::optional<Arm64DarwinKernel::SocketReady>
Arm64DarwinKernel::socket_kevent_ready(const NetworkSocket& socket, bool read) const
{
    if (const auto& control = socket.control) {
        const std::lock_guard lock { control->mutex };
        if (!read)
            return SocketReady { };
        if (!control->pending_bytes())
            return std::nullopt;
        return SocketReady { control->pending_bytes(), false,
            control->read_generation };
    }
    if (socket.system_events) {
        if (!read)
            return std::nullopt;
        const std::lock_guard lock { shared_state_->socket_mutex };
        const auto* event = next_kernel_event(*shared_state_, *socket.system_events);
        if (!event)
            return std::nullopt;
        return SocketReady { static_cast<std::int64_t>(event->bytes.size()), false,
            event->identifier };
    }
    if (const auto& listener = socket.unix_listener) {
        std::lock_guard lock { shared_state_->socket_mutex };
        if (socket.type == socket_abi::datagram) {
            if (!read)
                return SocketReady {};
            if (socket.local_datagrams.empty())
                return std::nullopt;
            return SocketReady { static_cast<std::int64_t>(socket.local_datagrams.front().size()),
                false, socket.datagram_generation };
        }
        if (listener->queue_limit != 0) {
            if (!read || listener->pending_endpoints.empty())
                return std::nullopt;
            return SocketReady {
                static_cast<std::int64_t>(listener->pending_endpoints.size()),
                false, listener->connection_generation
            };
        }
    }
    if (socket.local_endpoint) {
        const auto& endpoint = *socket.local_endpoint;
        // Write readiness inspects only immutable metadata and atomic flags.
        if (socket.pipe) {
            const bool readable = (socket.status & darwin::open_flag::access_mode) ==
                                  darwin::open_flag::read_only;
            if (read != readable)
                return std::nullopt;
            if (!read)
                return SocketReady { .eof = !endpoint.peer_read_open() };
        }
        if (!read)
            return SocketReady { };
        std::lock_guard lock { shared_state_->socket_mutex };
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
        const auto control_ready = !queue.ancillary.empty() &&
            queue.ancillary.front().byte_offset == queue.read_offset;
        if (count != 0 || eof || control_ready) {
            const auto generation = queue.read_generation(eof, control_ready);
            return SocketReady { static_cast<std::int64_t>(count), eof, generation };
        }
    } else if (socket.host) {
        if (socket.host_stream_events)
            HostSocketEvents::instance().commit();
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
    if (const auto denied = bsd::sandbox::enforce(
            *shared_state_, process_->pid, { .operation = "system-socket" }))
        return ReturnValue::failure(denied);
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
    auto endpoints = shared_state_->make_socket_pair_endpoints(pair, type);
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

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::pipe()
{
    const auto first = available_descriptor();
    const auto second = first >= 0 ? available_descriptor(first + 1) : -1;
    if (second < 0)
        return ReturnValue::failure(error::too_many_open_files);

    try {
        const std::lock_guard lock { shared_state_->socket_mutex };
        auto [read_end, write_end] =
            shared_state_->make_socket_pair_endpoints(shared_state_->next_socket_pair++);
        read_end.shutdown_write();
        write_end.shutdown_read();
        const auto endpoint = [](SocketPairEndpoint value, std::uint32_t access) {
            auto result = std::make_shared<NetworkSocket>();
            result->family = socket_abi::local;
            result->type = socket_abi::stream;
            result->pipe = true;
            result->status = access;
            result->local_endpoint.emplace(std::move(value));
            return result;
        };
        std::map<int, OpenSocket> pending;
        pending.emplace(first, OpenSocket {
            endpoint(std::move(read_end), darwin::open_flag::read_only) });
        pending.emplace(second, OpenSocket {
            endpoint(std::move(write_end), darwin::open_flag::write_only) });
        sockets_.merge(pending);
    } catch (const std::bad_alloc&) {
        return ReturnValue::failure(error::no_memory);
    }
    return { static_cast<std::uint64_t>(first), static_cast<std::uint64_t>(second) };
}

std::optional<Arm64DarwinKernel::ReturnValue> Arm64DarwinKernel::receive_socket_locked(
    const SocketReadWait& wait)
{
    auto& socket = *wait.socket;
    if (const auto denied = check_socket_endpoint_locked(socket, "network-inbound", false))
        return ReturnValue::failure(denied);
    if (socket.options->defunct() || (socket.udp && socket.udp->defunct()))
        return ReturnValue::failure(error::not_connected);
    const auto copy_source = [&](std::size_t transferred, std::span<const std::byte> source) {
        if (wait.source_address != 0 && wait.source_length != 0) {
            const auto length = wait.source_capacity > 0 ? source.size() : 0;
            const auto count = length == 0 ? 0 : std::min(
                length, static_cast<std::size_t>(wait.source_capacity));
            if ((count != 0 && !memory_.copy_to_user(
                    wait.source_address, source.first(count))) ||
                !memory_.write32(wait.source_length, static_cast<std::uint32_t>(length)))
                return ReturnValue::failure(error::bad_address);
        }
        return ReturnValue { .first = transferred };
    };
    if (const auto& control = socket.control) {
        const std::lock_guard lock { control->mutex };
        if (!control->peer)
            return ReturnValue::failure(error::not_connected);
        const auto bytes = control->next();
        if (bytes.empty())
            return std::nullopt;
        const auto count = std::min(wait.length, bytes.size());
        if (!memory_.copy_to_user(wait.address, bytes.first(count)))
            return ReturnValue::failure(error::bad_address);
        const auto result = copy_source(count, socket.peer_address);
        if (!result.error && !wait.peek)
            control->consume();
        return result;
    }
    if (socket.system_events) {
        const std::lock_guard lock { shared_state_->socket_mutex };
        auto& subscription = *socket.system_events;
        const auto* event = next_kernel_event(*shared_state_, subscription);
        if (!event)
            return std::nullopt;
        const auto count = std::min(wait.length, event->bytes.size());
        if (!memory_.copy_to_user(wait.address, std::span(event->bytes).first(count)))
            return ReturnValue::failure(error::bad_address);
        const auto result = copy_source(count, { });
        if (!result.error && !wait.peek)
            subscription.next_identifier = event->identifier + 1U;
        return result;
    }
    if (socket.host) {
        SocketPayload64 target { memory_, wait.address };
        const auto result = socket.host->receive(wait.length, &target, wait.peek);
        if (result.status == HostSocketStatus::WouldBlock)
            return std::nullopt;
        if (result.status == HostSocketStatus::Error)
            return ReturnValue::failure(result.darwin_error);
        return copy_source(result.transferred, result.address);
    }
    if (socket.udp) {
        SocketPayload64 target { memory_, wait.address };
        const auto datagram = socket.udp->receive(wait.length, &target, wait.peek);
        if (target.fault)
            return ReturnValue::failure(error::bad_address);
        if (!datagram)
            return std::nullopt;
        return copy_source(datagram->bytes.size(), datagram->source_address);
    }

    std::lock_guard lock { shared_state_->socket_mutex };
    if (socket.type == socket_abi::datagram) {
        if (socket.local_datagrams.empty())
            return !socket.local_endpoint || socket.local_endpoint->local_read_open() ? std::nullopt
                                              : std::optional(ReturnValue { });
        const auto& packet = socket.local_datagrams.front();
        const auto count = std::min(wait.length, packet.size());
        if (!memory_.copy_to_user(wait.address, std::span(packet).first(count)))
            return ReturnValue::failure(error::bad_address);
        if (!wait.peek) {
            socket.local_datagrams.pop_front();
            if (socket.local_endpoint)
                ++socket.local_endpoint->description->lifetime->readiness_generation;
            else if (socket.unix_listener)
                ++*socket.unix_listener->readiness_generation;
        }
        return copy_source(count, unnamed_unix_peer);
    }

    auto& endpoint = *socket.local_endpoint;
    auto& queue = endpoint.receive_queue();
    const bool eof = !endpoint.local_read_open() || !endpoint.peer_write_open();
    if (wait.peek) {
        const auto count = std::min(wait.length, queue.bytes.size());
        if (count == 0 && !eof)
            return std::nullopt;
        const std::vector payload(queue.bytes.begin(),
            queue.bytes.begin() + static_cast<std::ptrdiff_t>(count));
        if (!memory_.copy_to_user(wait.address, payload))
            return ReturnValue::failure(error::bad_address);
        return copy_source(count, { });
    }
    const auto result = LocalSocketReceive::read(queue.bytes, queue.ancillary,
        queue.read_offset, wait.length, eof,
        [&](std::span<const std::byte> bytes, std::size_t offset) {
            return memory_.copy_to_user(wait.address + offset, bytes);
        },
        [](const auto&) { return 0U; });
    if (!result.ready)
        return std::nullopt;
    ++endpoint.description->lifetime->readiness_generation;
    if (result.error != 0)
        return ReturnValue::failure(result.error);
    return copy_source(result.transferred, { });
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::read_socket(int fd,
    std::uint64_t address, std::uint64_t length)
{
    return read_socket(fd, Arguments { 0, address, length }, false);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::read_socket(
    int fd, const Arguments& args, bool from)
{
    const auto source = args[5] == 0 ? std::optional<std::uint32_t> { 0 }
                                     : memory_.read32(args[5]);
    if (!source)
        return ReturnValue::failure(error::bad_address);
    const auto found = sockets_.find(fd);
    if (found == sockets_.end())
        return ReturnValue::failure(valid_descriptor(fd) ? not_socket
                                                        : error::bad_file_descriptor);
    const auto socket = found->second.socket;
    if (from && socket->pipe)
        return ReturnValue::failure(not_socket);
    if (socket->pipe && (socket->status & darwin::open_flag::access_mode) ==
                            darwin::open_flag::write_only)
        return ReturnValue::failure(error::bad_file_descriptor);
    if (!socket->local_endpoint && !socket->udp && !socket->host &&
        !socket->system_events && !socket->control &&
        !(socket->unix_listener && socket->type == socket_abi::datagram))
        return ReturnValue::failure(error::not_connected);
    const auto flags = static_cast<std::uint32_t>(args[3]);
    if ((flags & ~(socket_abi::message_peek | socket_abi::message_dont_wait)) != 0)
        return ReturnValue::failure(error::not_supported);
    if (args[2] > bsd_support::maximum_io)
        return ReturnValue::failure(error::invalid_argument);
    if (args[2] == 0 && (!from || socket->type != socket_abi::datagram))
        return { };
    if (args[2] != 0 && !memory_.accessible(args[1], args[2], MemoryPermission::Write))
        return ReturnValue::failure(error::bad_address);

    const SocketReadWait wait { socket, args[1], static_cast<std::size_t>(args[2]),
        args[4], args[5], std::bit_cast<std::int32_t>(*source),
        (flags & socket_abi::message_peek) != 0 };
    const std::lock_guard lock { shared_state_->mach_mutex };
    if (const auto result = receive_socket_locked(wait))
        return *result;
    if ((flags & socket_abi::message_dont_wait) != 0 ||
        (socket->status & darwin::open_flag::non_block) != 0)
        return ReturnValue::failure(error::would_block);
    invalidate_wait_sources();
    socket_read_waits_.emplace(current_thread_slot_, wait);
    thread_blocked_ = true;
    return { };
}

void Arm64DarwinKernel::collect_ready_socket_reads(
    std::vector<Arm64ThreadWake>& ready)
{
    for (auto entry = socket_read_waits_.begin();
        entry != socket_read_waits_.end();) {
        const auto& [slot, wait] = *entry;
        const auto result = receive_socket_locked(wait);
        if (!result) {
            ++entry;
            continue;
        }
        ready.push_back({ slot, result->error != 0 ? result->error : result->first,
            result->error != 0 });
        invalidate_wait_sources();
        entry = socket_read_waits_.erase(entry);
    }
}

void Arm64DarwinKernel::collect_ready_socket_connects(
    std::vector<Arm64ThreadWake>& ready)
{
    if (socket_connect_waits_.empty())
        return;
    HostSocketEvents::instance().commit();
    for (auto entry = socket_connect_waits_.begin(); entry != socket_connect_waits_.end();) {
        const auto& [slot, wait] = *entry;
        const auto fd = sockets_.find(wait.descriptor);
        auto result = error::bad_file_descriptor;
        if (fd != sockets_.end() && fd->second.socket == wait.socket) {
            const auto& host = wait.socket->host;
            if (!host->writable()) {
                ++entry;
                continue;
            }
            const auto connected = host->finish_connect();
            if (connected.status == HostSocketStatus::WouldBlock) {
                ++entry;
                continue;
            }
            result = connected.darwin_error;
        }
        ready.push_back({ slot, result, result != 0 });
        invalidate_wait_sources();
        entry = socket_connect_waits_.erase(entry);
    }
}

bool Arm64DarwinKernel::has_pending_host_socket_io() const
{
    if (!socket_connect_waits_.empty() || std::ranges::any_of(socket_read_waits_,
            [](const auto& entry) { return entry.second.socket->host != nullptr; }))
        return true;
    return (!select_waits_.empty() || !kevent_waits_.empty()) &&
        std::ranges::any_of(sockets_, [](const auto& entry) {
            return entry.second.socket->host_stream_events != nullptr;
        });
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::send_local_socket(
    NetworkSocket& socket, std::vector<std::byte> bytes)
{
    if (const auto denied = check_socket_endpoint(socket, "network-outbound", true))
        return ReturnValue::failure(denied);
    const auto count = bytes.size();
    std::lock_guard lock { shared_state_->socket_mutex };
    if (socket.local_endpoint && !socket.local_endpoint->local_write_open())
        return ReturnValue::failure(error::broken_pipe);
    if (socket.type == socket_abi::datagram) {
        if (count > local_datagram_maximum)
            return ReturnValue::failure(message_too_large);
        const auto peer = socket.datagram_peer.lock();
        if (!peer || (socket.local_endpoint && !socket.local_endpoint->peer_read_open()))
            return ReturnValue::failure(error::not_connected);
        std::size_t pending = 0;
        for (const auto& packet : peer->local_datagrams)
            pending += packet.size() + 2U; // AF_LOCAL source address.
        if (pending + count + 2U > local_datagram_receive_space)
            return ReturnValue::failure(no_buffer_space);
        peer->local_datagrams.push_back(std::move(bytes));
        ++peer->datagram_generation;
        if (peer->unix_listener)
            ++*peer->unix_listener->readiness_generation;
    } else {
        const auto queue = socket.local_endpoint->send_queue();
        if (!queue)
            return ReturnValue::failure(error::broken_pipe);
        queue->bytes.insert(queue->bytes.end(), bytes.begin(), bytes.end());
    }
    if (socket.local_endpoint) {
        socket.local_endpoint->note_sender(process_->pid);
        ++socket.local_endpoint->description->lifetime->readiness_generation;
    }
    shared_state_->note_io_event_transition();
    return { .first = count };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::write_socket(
    int fd, std::vector<std::byte> bytes)
{
    auto& socket = *sockets_.at(fd).socket;
    if (socket.pipe && (socket.status & darwin::open_flag::access_mode) ==
                           darwin::open_flag::read_only)
        return ReturnValue::failure(error::bad_file_descriptor);
    if (socket.control) {
        if (const auto denied =
                check_socket_endpoint(socket, "network-outbound", true))
            return ReturnValue::failure(denied);
        if (const auto failure = socket.control->send(
                bytes, *shared_state_, process_->effective_uid == 0))
            return ReturnValue::failure(failure);
        return { .first = bytes.size() };
    }
    if (!socket.local_endpoint && socket.datagram_peer.expired())
        return ReturnValue::failure(socket.family == socket_abi::local
                                       ? error::not_connected
                                       : error::not_supported);
    if (bytes.empty() && socket.type == socket_abi::stream)
        return { };
    const auto result = send_local_socket(socket, std::move(bytes));
    if (socket.pipe && result.error == error::broken_pipe)
        post_process_signal(darwin::signal::broken_pipe, 0, current_thread_slot_);
    return result;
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

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::sysctl_link_interface(
    const Arguments& args)
{
    constexpr auto generic = 0U; // NETLINK_GENERIC
    constexpr auto interface_data = 2U; // IFMIB_IFDATA
    constexpr auto supplemental = 5U; // IFDATA_SUPPLEMENTAL
    if (args[1] == 2)
        return ReturnValue::failure(error::is_directory);
    const auto link = memory_.read32(args[0] + 8U);
    if (!link)
        return ReturnValue::failure(error::bad_address);
    if (*link != generic)
        return ReturnValue::failure(error::no_entry);
    if (args[1] == 3)
        return ReturnValue::failure(error::is_directory);
    const auto table = memory_.read32(args[0] + 12U);
    if (!table)
        return ReturnValue::failure(error::bad_address);
    if (*table != interface_data)
        return ReturnValue::failure(error::no_entry);
    if (args[4] != 0 && args[5] != 0)
        return ReturnValue::failure(error::operation_not_permitted);
    if (args[1] != 6)
        return ReturnValue::failure(error::invalid_argument);
    const auto index = memory_.read32(args[0] + 16U);
    const auto selector = memory_.read32(args[0] + 20U);
    if (!index || !selector)
        return ReturnValue::failure(error::bad_address);
    if (*selector != supplemental || *index == 0)
        return ReturnValue::failure(error::no_entry);
    const auto interfaces = kernel_network::snapshot_interfaces(*shared_state_);
    if (std::ranges::find(
            interfaces, *index, &darwin::network::InterfaceSnapshot::index) ==
        interfaces.end())
        return ReturnValue::failure(error::no_entry);

    // Darwin 13 ifmibdata_supplemental: traffic class, extended interface,
    // TCP/UDP packet errors and receive-polling statistics. The virtual
    // interfaces use socket transport without a packet or polling driver.
    constexpr std::array<std::byte, 640> statistics { };
    auto length = static_cast<std::uint64_t>(statistics.size());
    if (args[2] != 0) {
        const auto capacity = args[3] == 0
            ? std::optional<std::uint64_t> { 0 } : memory_.read64(args[3]);
        if (!capacity)
            return ReturnValue::failure(error::bad_address);
        length = std::min(length, *capacity);
        if (length != 0 && !memory_.copy_to_user(
                args[2], std::span { statistics }.first(static_cast<std::size_t>(length))))
            return ReturnValue::failure(error::bad_address);
    }
    return args[3] == 0 || memory_.write64(args[3], length)
        ? ReturnValue { } : ReturnValue::failure(error::bad_address);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::local_bind_or_connect(
    NetworkSocket& socket, int fd, bool binding, std::vector<std::byte> address)
{
    using namespace socket_abi;
    if (address[1] != static_cast<std::byte>(local))
        return ReturnValue::failure(unsupported_address_family);
    if (address.size() == socket_address_header_size)
        return ReturnValue::failure(error::invalid_argument);
    // XNU takes the pathname extent from the supplied sockaddr length.
    // A caller may pass a buffer larger than sizeof(sockaddr_un).
    const auto* data = reinterpret_cast<const char*>(
        address.data() + socket_address_header_size);
    const auto* end = std::find(data,
        data + address.size() - socket_address_header_size, '\0');
    const std::string_view path(data, static_cast<std::size_t>(end - data));
    if (path.empty())
        return ReturnValue::failure(binding ? error::invalid_argument : error::no_entry);
    address[0] = static_cast<std::byte>(address.size());

    const std::scoped_lock path_lock {
        shared_state_->filesystem_mutex, shared_state_->mach_mutex
    };
    const auto host = resolve_guest_path(path, !binding);
    if (host.empty())
        return ReturnValue::failure(error::permission_denied);
    auto canonical = ("/" / host.lexically_relative(rootfs_)).generic_string();
    const auto operation = binding ? "network-bind" : "network-outbound";
    if (const auto denied = bsd::sandbox::enforce_locked(*shared_state_,
            process_->pid, { .operation = operation, .guest_path = canonical }))
        return ReturnValue::failure(denied);
    const auto key = host.generic_string();

    if (binding) {
        if (socket.type != stream && socket.type != datagram)
            return ReturnValue::failure(error::not_supported);
        if (socket.unix_listener || socket.local_endpoint)
            return ReturnValue::failure(error::invalid_argument);
        const auto mount = std::ranges::find_if(shared_state_->mounts,
            [](const auto& entry) { return entry.path == "/private/var"; });
        if (mount == shared_state_->mounts.end() ||
            (mount->flags & mount_read_only) != 0 || !writable_guest_path(host))
            return ReturnValue::failure(readonly_filesystem);
        std::error_code ec;
        const auto parent = host.parent_path();
        const auto status = std::filesystem::status(parent, ec);
        if (ec)
            return ReturnValue::failure(bsd_support::darwin_filesystem_error(ec));
        if (!std::filesystem::is_directory(status))
            return ReturnValue::failure(error::not_directory);
        if (const auto metadata = hfs_metadata_.query(parent, true, false);
            metadata && !socket_path_access(*process_, metadata->owner,
                            metadata->group, metadata->mode, 3U)) {
            return ReturnValue::failure(error::permission_denied);
        }
        if (std::filesystem::exists(std::filesystem::symlink_status(host, ec)))
            return ReturnValue::failure(error::address_in_use);
        if (ec && ec != std::errc::no_such_file_or_directory)
            return ReturnValue::failure(bsd_support::darwin_filesystem_error(ec));

        auto listener = std::make_shared<KernelSharedState::UnixListener>();
        listener->owner_pid = process_->pid;
        listener->owner_fd = static_cast<std::uint32_t>(fd);
        listener->options = socket.options;
        listener->address = address;
        listener->queue_limit = 0;
        if (socket.type == datagram)
            listener->datagram_receiver = sockets_.at(fd).socket;
        std::lock_guard socket_lock { shared_state_->socket_mutex };
        const auto [node, inserted] = shared_state_->unix_socket_nodes.try_emplace(
            key, process_->effective_uid, process_->effective_gid,
            0777U & ~process_->file_creation_mask);
        if (!inserted)
            return ReturnValue::failure(error::address_in_use);
        // The weak registration belongs to this bind. Unlink removes it;
        // a later listen updates the socket without re-publishing the name.
        try {
            shared_state_->unix_listeners.insert_or_assign(key, listener);
        } catch (...) {
            shared_state_->unix_socket_nodes.erase(node);
            throw;
        }
        socket.local_address = std::move(address);
        socket.local_guest_path = std::move(canonical);
        socket.unix_listener = std::move(listener);
        shared_state_->note_io_event_transition();
        output_.write("[network] arm64 bind family=AF_UNIX " + std::string(path) + "\n");
        return { };
    }

    output_.write("[network] arm64 connect family=AF_UNIX " + std::string(path) + "\n");
    std::lock_guard socket_lock { shared_state_->socket_mutex };
    const auto node = shared_state_->unix_socket_nodes.find(key);
    if (node == shared_state_->unix_socket_nodes.end()) {
        std::error_code ec;
        const auto status = std::filesystem::status(host, ec);
        if (!std::filesystem::exists(status))
            return ReturnValue::failure(
                bsd_support::darwin_filesystem_error(ec, error::no_entry));
        // A host socket is never a guest listener.
        return ReturnValue::failure(std::filesystem::is_socket(status)
                                        ? connection_refused : not_socket);
    }
    if (!socket_path_access(*process_, node->second.owner(), node->second.group(),
            node->second.mode(), 2U))
        return ReturnValue::failure(error::permission_denied);

    const auto registration = shared_state_->unix_listeners.find(key);
    const auto listener = registration == shared_state_->unix_listeners.end()
                              ? nullptr : registration->second.lock();
    if (!listener)
        return ReturnValue::failure(connection_refused);
    if (const auto receiver = listener->datagram_receiver.lock()) {
        if (socket.type != datagram)
            return ReturnValue::failure(inappropriate_protocol);
        socket.datagram_peer = receiver;
        socket.peer_address = listener->address;
        socket.peer_guest_path = std::move(canonical);
        return {};
    }
    if (socket.type != stream)
        return ReturnValue::failure(inappropriate_protocol);
    if (listener->pending_endpoints.size() >= listener->queue_limit)
        return ReturnValue::failure(connection_refused);
    if (socket.unix_listener && socket.unix_listener->queue_limit != 0)
        return ReturnValue::failure(error::not_supported);

    auto endpoints = shared_state_->make_socket_pair_endpoints(
        shared_state_->next_socket_pair++);
    endpoints.first.note_sender(process_->pid);
    endpoints.second.note_sender(listener->owner_pid);
    endpoints.first.peer_credentials = listener->credentials;
    endpoints.second.peer_credentials.emplace(
        process_->effective_uid, process_->effective_gid);
    auto peer = listener->address.empty() ? std::move(address) : listener->address;
    listener->pending_endpoints.push_back({ std::move(endpoints.second),
        listener->options->accepted_snapshot(shared_state_->darwin_version),
        socket.local_address, socket.local_guest_path });
    ++listener->connection_generation;
    ++*listener->readiness_generation;
    socket.local_endpoint.emplace(std::move(endpoints.first));
    socket.peer_address = std::move(peer);
    socket.peer_guest_path = std::move(canonical);
    shared_state_->note_io_event_transition();
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::listen_local_socket(
    NetworkSocket& socket, int backlog)
{
    if (socket.family != socket_abi::local || socket.type != socket_abi::stream)
        return ReturnValue::failure(error::not_supported);
    const auto& listener = socket.unix_listener;
    if (!listener || socket.local_endpoint || socket.options->defunct())
        return ReturnValue::failure(error::invalid_argument);
    if (const auto denied = check_socket_endpoint(socket, "network-inbound", false))
        return ReturnValue::failure(denied);

    std::lock_guard lock { shared_state_->socket_mutex };
    listener->queue_limit = static_cast<std::size_t>(
        backlog <= 0 || backlog > maximum_listen_backlog
            ? maximum_listen_backlog : backlog);
    listener->owner_pid = process_->pid;
    ++*listener->readiness_generation;
    listener->credentials.emplace(process_->effective_uid, process_->effective_gid);
    shared_state_->note_io_event_transition();
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::accept_local_socket(
    int fd, const Arguments& args)
{
    const auto& socket = sockets_.at(fd).socket;
    const auto capacity = args[1] != 0 ? memory_.read32(args[2])
                                       : std::optional<std::uint32_t> { 0 };
    if (!capacity)
        return ReturnValue::failure(error::bad_address);
    SocketAcceptWait wait { socket, fd, args[1], args[2], *capacity };
    const std::lock_guard lock { shared_state_->mach_mutex };
    if (const auto result = complete_local_accept_locked(wait))
        return *result;
    if ((socket->status & darwin::open_flag::non_block) != 0)
        return ReturnValue::failure(error::would_block);
    invalidate_wait_sources();
    socket_accept_waits_.emplace(current_thread_slot_, std::move(wait));
    thread_blocked_ = true;
    return { };
}

std::optional<Arm64DarwinKernel::ReturnValue>
Arm64DarwinKernel::complete_local_accept_locked(const SocketAcceptWait& wait)
{
    const auto found = sockets_.find(wait.fd);
    const auto listen_socket = wait.socket.lock();
    if (!listen_socket || found == sockets_.end() ||
        found->second.socket != listen_socket)
        return ReturnValue::failure(error::bad_file_descriptor);
    if (listen_socket->family != socket_abi::local ||
        listen_socket->type != socket_abi::stream)
        return ReturnValue::failure(error::not_supported);
    if (const auto denied = check_socket_endpoint_locked(
            *listen_socket, "network-inbound", false))
        return ReturnValue::failure(denied);
    const auto& listener = listen_socket->unix_listener;
    std::lock_guard lock { shared_state_->socket_mutex };
    if (!listener || listener->queue_limit == 0)
        return ReturnValue::failure(error::invalid_argument);
    const auto queued = !listener->pending_endpoints.empty();
    const auto nonblocking = (listen_socket->status & darwin::open_flag::non_block) != 0;
    if (const auto code = listener->options->defunct_accept_error(nonblocking, queued))
        return ReturnValue::failure(*code);
    if (!queued)
        return std::nullopt;

    auto connection = std::move(listener->pending_endpoints.front());
    listener->pending_endpoints.pop_front();
    ++*listener->readiness_generation;
    shared_state_->note_io_event_transition();
    std::optional<std::string_view> peer_path;
    if (connection.peer_guest_path)
        peer_path = *connection.peer_guest_path;
    else if (connection.peer_address.empty())
        peer_path = std::string_view { };
    if (const auto denied = bsd::sandbox::enforce_locked(*shared_state_, process_->pid,
            { .operation = "network-inbound", .guest_path = peer_path }))
        return ReturnValue::failure(denied);
    const auto fd = available_descriptor();
    if (fd < 0)
        return ReturnValue::failure(error::too_many_open_files);
    if (wait.address != 0) {
        const auto peer = connection.peer_address.empty()
                              ? std::span<const std::byte>(unnamed_unix_peer)
                              : std::span<const std::byte>(connection.peer_address);
        const auto count = std::min<std::size_t>(peer.size(), wait.capacity);
        if (!memory_.copy_to_user(wait.address, peer.first(count)) ||
            !memory_.write32(wait.length, static_cast<std::uint32_t>(count)))
            return ReturnValue::failure(error::bad_address);
    }

    auto socket = std::make_shared<NetworkSocket>();
    socket->family = socket_abi::local;
    socket->type = socket_abi::stream;
    socket->status = static_cast<std::uint32_t>(listen_socket->status);
    socket->local_endpoint.emplace(std::move(connection.endpoint));
    socket->options = std::move(connection.options);
    socket->local_address = listener->address;
    socket->local_guest_path = listen_socket->local_guest_path;
    socket->peer_address = std::move(connection.peer_address);
    socket->peer_guest_path = std::move(connection.peer_guest_path);
    sockets_.emplace(fd, OpenSocket { std::move(socket) });
    return ReturnValue { .first = static_cast<std::uint64_t>(fd) };
}

void Arm64DarwinKernel::collect_ready_socket_accepts(
    std::vector<Arm64ThreadWake>& ready)
{
    for (auto entry = socket_accept_waits_.begin();
         entry != socket_accept_waits_.end();) {
        const auto& [slot, wait] = *entry;
        const auto result = complete_local_accept_locked(wait);
        if (!result) {
            ++entry;
            continue;
        }
        ready.push_back({ slot, result->error ? result->error : result->first,
            result->error != 0 });
        invalidate_wait_sources();
        entry = socket_accept_waits_.erase(entry);
    }
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::descriptor_ioctl(
    const Arguments& args)
{
    namespace net = darwin::network;
    const auto socket = sockets_.find(descriptor(args[0]));
    if (socket == sockets_.end())
        return disk_ioctl(args);
    if (socket->second.socket->system_events)
        return system_event_ioctl(*socket->second.socket, args);
    if (socket->second.socket->control)
        return control_socket_ioctl(*socket->second.socket, args);

    const auto& description = *socket->second.socket;
    const auto command = static_cast<std::uint32_t>(args[1]);
    if (description.pipe || (description.family != net::address_family_inet &&
            description.family != net::address_family_inet6))
        return ReturnValue::failure(error::inappropriate_ioctl);

    const auto address = args[2];
    constexpr std::uint32_t get_flags = 0xc0206911U; // SIOCGIFFLAGS
    constexpr std::uint32_t set_flags = 0x80206910U; // SIOCSIFFLAGS
    constexpr std::uint32_t add_ipv4 = 0x8040691aU; // SIOCAIFADDR
    constexpr std::uint32_t add_ipv6 = 0x8080691aU; // SIOCAIFADDR_IN6_64
    if (command == get_flags || command == set_flags || command == add_ipv4 || command == add_ipv6) {
        // Only mutate the virtual loopback interface. Radio state belongs
        // to the link backend, including when networking is isolated.
        if (command != get_flags && (process_->effective_uid != 0 ||
                check_socket_endpoint(description, "file-ioctl", false) != 0))
            return ReturnValue::failure(error::operation_not_permitted);
        std::array<std::byte, 128> request {};
        const auto length = (command >> 16U) & 0x1fffU;
        if (!memory_.copy_out(address, std::span { request }.first(length)))
            return ReturnValue::failure(error::bad_address);
        const auto* text = reinterpret_cast<const char*>(request.data());
        const std::string name { text, strnlen(text, interface_name_capacity) };
        std::unique_lock lock { shared_state_->network_mutex };
        const auto entry = shared_state_->network_interfaces.find(name);
        if (entry == shared_state_->network_interfaces.end())
            return ReturnValue::failure(error::no_such_device_or_address);
        auto& interface = entry->second;
        if (command == get_flags) {
            const auto flags = interface.flags;
            lock.unlock();
            return memory_.write16(address + 16, flags)
                ? ReturnValue {} : ReturnValue::failure(error::bad_address);
        }
        if (interface.type != net::interface_type_loopback)
            return ReturnValue::failure(error::not_supported);
        if (command == set_flags) {
            std::uint16_t requested;
            std::memcpy(&requested, request.data() + 16, sizeof(requested));
            constexpr auto immutable = net::interface_flags_kernel_managed | net::interface_flag_loopback;
            interface.flags = static_cast<std::uint16_t>(
                (interface.flags & immutable) | (requested & ~immutable));
            return {};
        }
        const bool ipv6 = command == add_ipv6;
        const auto family = ipv6 ? net::address_family_inet6 : net::address_family_inet;
        if (description.family != family || std::to_integer<unsigned>(request[17]) != family ||
            std::to_integer<unsigned>(request[16]) != (ipv6 ? 28U : 16U))
            return ReturnValue::failure(error::invalid_argument);
        const auto copy_field = [&](auto& destination, std::size_t offset) {
            std::copy_n(request.data() + offset, destination.size(), destination.begin());
        };
        if (ipv6) {
            copy_field(interface.ipv6_address, 16);
            copy_field(interface.ipv6_netmask, 72);
            interface.has_ipv6 = true;
        } else {
            copy_field(interface.ipv4_address, 16);
            copy_field(interface.ipv4_broadcast, 32);
            copy_field(interface.ipv4_netmask, 48);
            interface.has_ipv4 = true;
        }
        return {};
    }
    if (command != get_media64 && command != get_apple80211_64 && command != set_apple80211_64)
        return ReturnValue::failure(error::inappropriate_ioctl);
    const auto size = command == get_media64 ? media_request_size : apple80211_request_size;
    const auto access = command == set_apple80211_64
        ? MemoryPermission::Read : MemoryPermission::Read | MemoryPermission::Write;
    if (!memory_.accessible(address, size, access))
        return ReturnValue::failure(error::bad_address);
    const auto name = memory_.read_c_string(address, interface_name_capacity);
    if (!name || name->empty())
        return ReturnValue::failure(error::no_such_device_or_address);

    std::uint32_t media;
    std::uint16_t flags;
    {
        const std::lock_guard lock { shared_state_->network_mutex };
        const auto interface = shared_state_->network_interfaces.find(*name);
        if (interface == shared_state_->network_interfaces.end())
            return ReturnValue::failure(error::no_such_device_or_address);
        media = interface->second.media_type;
        flags = interface->second.flags;
    }
    if (!shared_state_->arm64_wifi_state || media != net::media_type_ieee80211)
        return ReturnValue::failure(error::not_supported);

    if (command != get_media64) {
        if (*name != "en0")
            return ReturnValue::failure(error::no_such_device_or_address);
        return apple80211_ioctl(command, address);
    }

    const auto count = memory_.read32(address + net::interface_media_count_offset);
    const auto list = memory_.read64(address + net::interface_media_list_offset);
    if (!count || !list)
        return ReturnValue::failure(error::bad_address);
    if (std::bit_cast<std::int32_t>(*count) < 0)
        return ReturnValue::failure(error::invalid_argument);
    const auto selected = media | net::media_subtype_auto;
    if (*list && *count && !memory_.write32(*list, selected))
        return ReturnValue::failure(error::bad_address);
    constexpr auto active = net::interface_flag_up | net::interface_flag_running;
    const auto status = net::media_status_valid |
        ((flags & active) == active ? net::media_status_active : 0U);
    if (!memory_.write32(address + net::interface_media_current_offset, selected) ||
        !memory_.write32(address + net::interface_media_mask_offset, 0) ||
        !memory_.write32(address + net::interface_media_status_offset, status) ||
        !memory_.write32(address + net::interface_media_active_offset, selected) ||
        !memory_.write32(address + net::interface_media_count_offset, 1))
        return ReturnValue::failure(error::bad_address);
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::apple80211_ioctl(
    std::uint32_t command, std::uint64_t address)
{
    namespace wifi = darwin::network::apple80211_driver;
    const auto selector = memory_.read32(address + wifi::command_offset);
    const auto length = memory_.read32(address + wifi::data_length_offset);
    const auto data = memory_.read64(address + apple80211_data_address_offset);
    if (!selector || !length || !data)
        return ReturnValue::failure(error::bad_address);
    const bool setting = command == set_apple80211_64;
    std::uint32_t size;
    switch (*selector) {
    case apple80211_card_capabilities:
        if (setting)
            return ReturnValue::failure(error::not_supported);
        size = n51_card_capability_size;
        break;
    case wifi::command_power:
        size = wifi::power_state_size;
        break;
    default:
        return apple80211_link_ioctl(*selector, setting, address, *length, *data);
    }

    if (setting && current_posix_identity().effective_uid != 0)
        return ReturnValue::failure(error::operation_not_permitted);
    if (*length < size)
        return ReturnValue::failure(error::invalid_argument);
    const auto access = setting ? MemoryPermission::Read : MemoryPermission::Write;
    if (!*data || !memory_.accessible(*data, size, access))
        return ReturnValue::failure(error::bad_address);

    if (*selector == apple80211_card_capabilities) {
        // Stock bind accepts seven bytes with no optional radio features.
        constexpr std::array<std::byte, n51_card_capability_size> capabilities {};
        if (!memory_.copy_to_user(*data, capabilities) ||
            !memory_.write32(address + wifi::data_length_offset, size))
            return ReturnValue::failure(error::bad_address);
        return { };
    }

    const std::lock_guard lock { shared_state_->socket_mutex };
    const auto& radio = shared_state_->arm64_wifi_state;
    if (!radio)
        return ReturnValue::failure(error::no_such_device_or_address);

    if (setting) {
        std::array<std::uint32_t, wifi::power_state_size / sizeof(std::uint32_t)> power;
        if (!memory_.copy_out(*data, std::as_writable_bytes(std::span { power })))
            return ReturnValue::failure(error::bad_address);
        if (power[0] != apple80211_data_version || power[1] != 1 || power[2] > 1)
            return ReturnValue::failure(error::invalid_argument);
        const bool enabled = power[2] != 0;
        if (!radio->set_power(enabled))
            return { };
        post_apple80211_event_locked(*shared_state_, apple80211_power_changed);
        kernel_network::sync_arm64_wifi_link_locked(*shared_state_, network_policy_);
        if (!enabled)
            kernel_network::cancel_arm64_wifi_requests_locked(*shared_state_);
        return { };
    }

    const bool powered = radio->snapshot().powered;
    // N51 Apple80211GetPower interprets -1 in a radio slot as off.
    const std::array<std::uint32_t, wifi::power_state_size / sizeof(std::uint32_t)> power {
        apple80211_data_version, 1, powered ? 1U : UINT32_MAX
    };
    if (!memory_.copy_to_user(*data, std::as_bytes(std::span { power })) ||
        !memory_.write32(address + wifi::data_length_offset, size))
        return ReturnValue::failure(error::bad_address);
    return { };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::control_socket_ioctl(
    NetworkSocket& socket, const Arguments& args)
{
    const auto address = args[2];
    switch (static_cast<std::uint32_t>(args[1])) {
    case ctl::ioctl_get_info: {
        std::array<char, ctl::maximum_name_size> name;
        if (!memory_.copy_out(address + ctl::control_info_name_offset,
                std::as_writable_bytes(std::span { name })))
            return ReturnValue::failure(error::bad_address);
        const auto end = std::ranges::find(name, '\0');
        if (end == name.begin() || end == name.end())
            return ReturnValue::failure(error::invalid_argument);
        const auto identifier = bsd::kernel_control::identifier_for_name(
            std::string_view { name.begin(), end });
        if (!identifier)
            return ReturnValue::failure(error::no_entry);
        if (memory_.write32(
                address + ctl::control_info_identifier_offset, *identifier))
            return { };
        break;
    }
    case socket_abi::ioctl_pending_bytes: {
        const std::lock_guard lock { socket.control->mutex };
        if (memory_.write32(address, socket.control->pending_bytes()))
            return { };
        break;
    }
    case socket_abi::ioctl_non_block:
        if (const auto enabled = memory_.read32(address)) {
            socket.status = (socket.status & ~darwin::open_flag::non_block) |
                            (*enabled ? darwin::open_flag::non_block : 0U);
            return { };
        }
        break;
    default:
        return ReturnValue::failure(error::inappropriate_ioctl);
    }
    return ReturnValue::failure(error::bad_address);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::system_event_ioctl(
    NetworkSocket& socket, const Arguments& args)
{
    const auto address = args[2];
    const std::lock_guard lock { shared_state_->socket_mutex };
    auto& subscription = *socket.system_events;
    switch (static_cast<std::uint32_t>(args[1])) {
    case set_event_filter: {
        std::array<std::uint32_t, 3> codes {};
        if (!memory_.copy_out(address, std::as_writable_bytes(std::span { codes })))
            return ReturnValue::failure(error::bad_address);
        const auto next = shared_state_->next_kernel_event_identifier;
        const auto& events = shared_state_->kernel_events;
        const auto first_retained = events.empty() ? next : events.front().identifier;
        auto& filters = subscription.filters;
        while (filters.size() > 1 &&
            filters[1].first_identifier <= std::max(subscription.next_identifier, first_retained))
            filters.pop_front();
        if (filters.back().first_identifier == next)
            filters.back().codes = codes;
        else
            filters.push_back({ next, codes });
        return { };
    }
    case get_event_filter:
        if (memory_.copy_to_user(address, std::as_bytes(
                std::span { subscription.filters.back().codes })))
            return { };
        break;
    case get_event_id:
        if (memory_.write32(address, shared_state_->next_kernel_event_identifier - 1U))
            return { };
        break;
    case socket_abi::ioctl_non_block:
        if (const auto enabled = memory_.read32(address)) {
            socket.status = (socket.status & ~darwin::open_flag::non_block) |
                (*enabled ? darwin::open_flag::non_block : 0U);
            return { };
        }
        break;
    default:
        return ReturnValue::failure(error::inappropriate_ioctl);
    }
    return ReturnValue::failure(error::bad_address);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::socket_call(
    std::uint32_t number, const Arguments& args)
{
    using namespace socket_abi;
    if (number == darwin::syscall::socket_pair)
        return socket_pair(args);
    if (number == darwin::syscall::receive_from || number == 403)
        return read_socket(descriptor(args[0]), args, true);
    if (number == 97) {
        if (const auto denied = bsd::sandbox::enforce(
                *shared_state_, process_->pid, { .operation = "system-socket" }))
            return ReturnValue::failure(denied);
        const auto family = static_cast<std::uint32_t>(args[0]);
        const auto type = static_cast<std::uint32_t>(args[1]);
        const auto protocol = static_cast<std::uint32_t>(args[2]);
        const bool system = family == ctl::protocol_family_system;
        const bool control = system && protocol == ctl::protocol_control;
        const bool ip = family == darwin::network::address_family_inet ||
                        family == darwin::network::address_family_inet6;
        if (system) {
            if (type != (control ? datagram : raw))
                return ReturnValue::failure(unsupported_socket_type);
            if (!control && protocol != ctl::protocol_event)
                return ReturnValue::failure(error::protocol_not_supported);
        } else {
            if (!ip && family != local)
                return ReturnValue::failure(unsupported_address_family);
            if (type != stream && type != datagram &&
                !(family == local && type == sequenced_packet))
                return ReturnValue::failure(unsupported_socket_type);
            if (protocol != 0 && (!ip || protocol != (type == stream ? 6U : 17U)))
                return ReturnValue::failure(error::protocol_not_supported);
        }
        const auto fd = available_descriptor();
        if (fd < 0)
            return ReturnValue::failure(error::too_many_open_files);

        auto socket = std::make_shared<NetworkSocket>();
        socket->family = family;
        socket->type = type;
        if (control) {
            socket->control =
                std::make_unique<bsd::kernel_control::Endpoint>(type);
        } else if (system) {
            const std::lock_guard lock { shared_state_->socket_mutex };
            const auto next = shared_state_->next_kernel_event_identifier;
            socket->system_events.emplace(Arm64SocketDescription::SystemEvents {});
            socket->system_events->next_identifier = next;
            socket->system_events->filters.push_back({ next, { } });
        } else if (ip && uses_host_sockets(network_policy_)) {
            const auto created = HostSocket::create(network_policy_, family, type, protocol,
                network_policy_ == HostNetworkPolicy::Host
                    ? shared_state_->arm64_wifi_state
                    : nullptr);
            if (!created.socket)
                return ReturnValue::failure(created.darwin_error);
            socket->host = created.socket;
            if (type == stream)
                socket->host_stream_events = socket->host->observe(SocketReadable | SocketWritable);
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
            files_.contains(fd) || console_fds_.contains(fd) || kqueues_.contains(fd)
                ? not_socket : error::bad_file_descriptor);
    }
    auto& socket = *found->second.socket;
    if (socket.pipe)
        return ReturnValue::failure(not_socket);

    switch (number) {
    case 98: // connect
    case 409: // connect_nocancel
    case 104: { // bind
        const bool binding = number == 104;
        if (socket.local_endpoint)
            return ReturnValue::failure(
                binding ? error::invalid_argument : already_connected);
        const auto length = static_cast<std::uint32_t>(args[2]);
        if (length < socket_address_header_size)
            return ReturnValue::failure(error::invalid_argument);
        if (length > maximum_socket_address_size)
            return ReturnValue::failure(error::name_too_long);
        std::vector<std::byte> address(length);
        if (!memory_.copy_out(args[1], address))
            return ReturnValue::failure(error::bad_address);
        if (socket.family == local)
            return local_bind_or_connect(socket, fd, binding, std::move(address));
        const auto operation = binding ? "network-bind" : "network-outbound";
        if (const auto denied = check_socket_endpoint(socket, operation, false))
            return ReturnValue::failure(denied);
        if (socket.control)
            return ReturnValue::failure(
                binding ? error::operation_not_supported
                        : connect_control_socket(socket, std::move(address)));
        if (socket.host) {
            if (!binding) {
                const auto connected = socket.host->connect(address);
                if (socket.type == stream && connected.status == HostSocketStatus::WouldBlock &&
                    connected.darwin_error == error::operation_in_progress &&
                    (socket.status & darwin::open_flag::non_block) == 0) {
                    invalidate_wait_sources();
                    socket_connect_waits_.emplace(current_thread_slot_,
                        SocketConnectWait { fd, found->second.socket });
                    thread_blocked_ = true;
                    return { };
                }
                return ReturnValue::failure(socket.type == stream
                    ? connected.darwin_error : host_error(connected));
            }
            bool virtual_loopback_address = false;
            if (socket.family == darwin::network::address_family_inet &&
                socket.host->policy() == HostNetworkPolicy::Loopback) {
                const std::lock_guard lock { shared_state_->network_mutex };
                const auto interface = shared_state_->network_interfaces.find("en0");
                virtual_loopback_address = interface != shared_state_->network_interfaces.end() &&
                    interface->second.has_ipv4;
            }
            return ReturnValue::failure(
                host_error(socket.host->bind(address, virtual_loopback_address)));
        }
        if (socket.udp)
            return ReturnValue::failure(
                virtual_udp_error(binding ? socket.udp->bind(address)
                                          : socket.udp->connect(address)));
        if (socket.isolated_stream)
            return ReturnValue::failure(
                binding ? socket.isolated_stream->bind(address)
                        : socket.isolated_stream->connect_error());

        return ReturnValue::failure(error::not_supported);
    }
    case darwin::syscall::listen:
        return listen_local_socket(socket, descriptor(args[1]));
    case darwin::syscall::accept:
    case 404: // accept_nocancel
        return accept_local_socket(fd, args);
    case 105: { // setsockopt
        const auto level = static_cast<std::uint32_t>(args[1]);
        const auto option = static_cast<std::uint32_t>(args[2]);
        if (level == option_level &&
            (option == option_accept_connection || option == option_type ||
                option == option_error))
            return ReturnValue::failure(error::no_protocol_option);
        const auto fixed = SocketOptions::input_size(level, option);
        if ((fixed && args[4] < *fixed) || args[4] > 1024)
            return ReturnValue::failure(error::invalid_argument);
        std::vector<std::byte> value(
            fixed.value_or(static_cast<std::size_t>(args[4])));
        if (!memory_.copy_out(args[3], value))
            return ReturnValue::failure(error::bad_address);
        return ReturnValue::failure(socket.options->update(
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
        const auto scalar_option = [](std::uint32_t scalar) {
            const auto bytes = std::as_bytes(std::span(&scalar, 1));
            return std::vector<std::byte>(bytes.begin(), bytes.end());
        };
        auto value = socket.options->get(level, option);
        if (level == local_option_level && socket.family == local) {
            if (option == local_peer_credentials) {
                if (!socket.local_endpoint || !socket.local_endpoint->peer_credentials) {
                    return ReturnValue::failure(socket.type == datagram
                                                   ? error::invalid_argument
                                                   : error::not_connected);
                }
                const auto credentials = socket.local_endpoint->peer_credentials->encode();
                value.emplace(credentials.begin(), credentials.end());
            } else if (option == local_peer_pid || option == local_peer_effective_pid) {
                const auto pid = socket.local_endpoint ? socket.local_endpoint->peer_pid()
                                                       : std::nullopt;
                if (!pid)
                    return ReturnValue::failure(error::not_connected);
                value = scalar_option(*pid);
            }
        } else if (level == option_level) {
            if (option == option_type) {
                value = scalar_option(socket.type);
            } else if (option == option_error) {
                value = scalar_option(socket.host
                        ? socket.host->socket_error().darwin_error : 0U);
            } else if (option == option_accept_connection && socket.family == local) {
                std::lock_guard lock { shared_state_->socket_mutex };
                value = scalar_option(
                    socket.unix_listener && socket.unix_listener->queue_limit != 0);
            }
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
        if (socket.control) {
            if (!peer)
                return ReturnValue::failure(error::operation_not_supported);
            const std::lock_guard lock { socket.control->mutex };
            address = socket.peer_address;
        } else if (socket.host) {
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
        } else if (socket.family == local && (!peer || socket.local_endpoint)) {
            address = peer ? socket.peer_address : socket.local_address;
            if (address.empty())
                address.assign(unnamed_unix_peer.begin(), unnamed_unix_peer.end());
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
        if (socket.control)
            return address.empty() ? write_socket(fd, std::move(bytes))
                                   : ReturnValue::failure(already_connected);
        if (socket.family != local) {
            if (const auto denied = check_socket_endpoint(socket, "network-outbound", true))
                return ReturnValue::failure(denied);
        }
        if (socket.host) {
            const auto result = socket.host->send(bytes, address);
            if (const auto error_code = host_error(result))
                return ReturnValue::failure(error_code);
            return { .first = result.transferred };
        }
        if (socket.local_endpoint || (socket.family == local && socket.type == datagram)) {
            if (!address.empty() && !socket.local_endpoint && socket.datagram_peer.expired()) {
                // sendto resolves a destination for this datagram only.
                NetworkSocket sender;
                sender.family = local;
                sender.type = datagram;
                if (address.size() < socket_address_header_size)
                    return ReturnValue::failure(error::invalid_argument);
                const auto result = local_bind_or_connect(sender, fd, false, std::move(address));
                return result.error ? result : send_local_socket(sender, std::move(bytes));
            }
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
