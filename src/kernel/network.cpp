// SPDX-License-Identifier: GPL-3.0-or-later
//
// Coordinate kernel network readiness, event queues and packet
// delivery.

#include "kernel/kernel.hpp"
#include "workqueue_qos_probe.hpp"
#include <kernel/guest_socket_receive_target.hpp>
#include <kernel/socket_rights_control.hpp>
#include <kernel/local_socket_receive.hpp>
#include "kernel/kevent_wire.hpp"

#include "kernel/baseband_device.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "network/darwin_network_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "kernel/kernel_network.hpp"
#include "kernel/kernel_control.hpp"
#include "kernel/offline_serial_device.hpp"
#include "kernel/null_device.hpp"
#include "mach/mig_wire_abi.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "bsd/support.hpp"

namespace ilemu {
namespace {

    constexpr std::uint32_t ebadf = 9;
    constexpr std::uint32_t efault = 14;
    constexpr std::uint32_t einval = 22;
    constexpr std::uint32_t enotconn = 57;

    bool device_requires_host_poll(
        std::string_view kind, bool indexed)
    {
        // Offline serial replies are queued synchronously by write(), which
        // publishes I/O readiness. Compass samples and delayed baseband
        // replies can become readable without another guest write.
        return kind == bsd::baseband_device::descriptor_kind ||
            kind == CompassDevice::descriptor_kind ||
            (kind == bsd::offline_serial_device::descriptor_kind &&
                !indexed);
    }

    // A validated hit identifies a pipe or local socket under the task lock.
    // A miss says nothing about the fd: another lookup may have displaced it.
    bool cached_pair(const auto& endpoints, const auto& lookups, std::uint32_t fd)
    {
        const auto offset = lookups[fd % lookups.size()].pair;
        return offset < endpoints.size() && endpoints.nth(offset)->first == fd;
    }

    template <typename Predicate>
    bool any_descriptor_knote(const std::vector<KeventRegistration>& registrations,
        Predicate&& predicate)
    {
        return std::any_of(registrations.begin(), registrations.end(),
            [&](const auto& registration) {
                return registration.enabled &&
                    (registration.filter == darwin::kqueue::filter_read ||
                        registration.filter == darwin::kqueue::filter_write) &&
                    predicate(static_cast<std::uint32_t>(registration.ident));
            });
    }

    KernelSharedState::KernelEvent make_kernel_event_locked(
        KernelSharedState& state, std::uint32_t event_class,
        std::uint32_t event_subclass, std::uint32_t event_code,
        std::span<const std::byte> event_data)
    {
        const auto identifier = state.next_kernel_event_identifier++;
        return {
            identifier,
            darwin::network::kernel_event_vendor_apple,
            event_class,
            event_subclass,
            event_code,
            darwin::network::make_kernel_event(identifier,
                darwin::network::kernel_event_vendor_apple, event_class,
                event_subclass, event_code, event_data),
        };
    }

} // namespace

namespace kernel_network {
    void post_kernel_event_locked(KernelSharedState& state,
        std::uint32_t event_class, std::uint32_t event_subclass,
        std::uint32_t event_code, std::span<const std::byte> event_data)
    {
        const auto event =
            std::make_shared<const KernelSharedState::KernelEvent>(
                make_kernel_event_locked(state, event_class, event_subclass,
                    event_code, event_data));
        state.kernel_events.push_back(*event);
        if (state.kernel_events.size() > darwin::network::maximum_retained_kernel_events)
            state.kernel_events.pop_front();
        std::erase_if(state.system_event_listeners, [&](const auto& entry) {
            const auto socket = entry.lock();
            if (socket)
                socket->enqueue(event);
            return !socket;
        });
        state.note_io_event_transition();
    }

    darwin::network::InterfaceSnapshot make_interface_snapshot(
        std::string_view name,
        const KernelSharedState::NetworkInterface& interface)
    {
        darwin::network::InterfaceSnapshot result;
        result.name = name;
        result.index = interface.index;
        result.flags = interface.flags;
        result.family = interface.family;
        result.unit = interface.unit;
        result.mtu = interface.mtu;
        result.type = interface.type;
        result.link_address = interface.link_address;
        result.link_address_length = interface.link_address_length;
        if (interface.has_ipv4) {
            result.ipv4_address = interface.ipv4_address;
            result.ipv4_netmask = interface.ipv4_netmask;
            if (std::to_integer<std::uint8_t>(interface.ipv4_broadcast[0]) !=
                0) {
                result.ipv4_broadcast = interface.ipv4_broadcast;
            }
        }
        if (interface.has_ipv6) {
            result.ipv6_address = interface.ipv6_address;
            result.ipv6_netmask = interface.ipv6_netmask;
        }
        return result;
    }
    std::vector<darwin::network::InterfaceSnapshot> snapshot_interfaces(
        const KernelSharedState& state)
    {
        std::lock_guard lock { state.network_mutex };
        std::vector<darwin::network::InterfaceSnapshot> interfaces;
        interfaces.reserve(state.network_interfaces.size());
        for (const auto& [name, interface] : state.network_interfaces)
            interfaces.push_back(make_interface_snapshot(name, interface));
        std::ranges::sort(interfaces, {},
            &darwin::network::InterfaceSnapshot::index);
        return interfaces;
    }
} // namespace kernel_network

void CompatibilityKernel::initialize_wifi(
    std::vector<std::string> preferred_networks, bool powered)
{
    {
        std::lock_guard network_lock { shared_state_->network_mutex };
        shared_state_->network_interfaces.try_emplace(
            "en0",
            KernelSharedState::NetworkInterface {
                darwin::network::interface_flag_broadcast |
                    darwin::network::interface_flag_simplex |
                    darwin::network::interface_flag_multicast,
                2, darwin::network::interface_family_ethernet, 0,
                darwin::network::default_ethernet_mtu,
                darwin::network::interface_type_ethernet,
                darwin::network::media_type_ieee80211,
                virtual_network::interface_mac_address, 6 });
    }
    // Publish the shared radio once at boot. Each task has a host socket
    // policy, but neither fork nor a policy change should power-cycle en0.
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        if (shared_state_->wifi_service_available)
            return;
        shared_state_->wifi_service_available = true;
    }
    wifi_state_->set_preferred_networks(std::move(preferred_networks));
    const auto before = wifi_state_->snapshot();
    if (wifi_state_->set_power(powered))
        apply_wifi_transition(before, wifi_state_->snapshot());
}

void CompatibilityKernel::disable_wifi_network()
{
    wifi_state_->clear_access_points();
    initialize_wifi({}, false);
}

std::optional<darwin::network::InterfaceSnapshot>
CompatibilityKernel::network_interface_snapshot(std::string_view name) const
{
    std::lock_guard network_lock { shared_state_->network_mutex };
    const auto found =
        shared_state_->network_interfaces.find(std::string { name });
    if (found == shared_state_->network_interfaces.end())
        return std::nullopt;
    return kernel_network::make_interface_snapshot(found->first, found->second);
}

std::vector<darwin::route::Entry> CompatibilityKernel::route_snapshot() const
{
    return shared_state_->route_table.snapshot();
}

bool CompatibilityKernel::socket_defunct(std::uint32_t fd) const
{
    const auto options = find_descriptor(socket_options_, fd);
    return options != socket_options_.end() && options->second->defunct();
}

std::optional<std::uint32_t> CompatibilityKernel::defunct_socket_send_error(
    std::uint32_t fd, std::uint32_t flags) const
{
    if (!socket_defunct(fd))
        return std::nullopt;
    // sosend validates OOB/EOR before sosendcheck rejects SOF_DEFUNCT.
    const auto stream = socket_type(fd) == darwin::socket::stream;
    if (!stream && (flags & 0x1U)) // MSG_OOB
        return 45; // EOPNOTSUPP
    if (stream && (flags & 0x8U)) // MSG_EOR
        return 22; // EINVAL
    return darwin::error::broken_pipe;
}

bool CompatibilityKernel::receive_socket_message(
    Cpu& cpu, std::uint32_t fd, GuestReceiveMessage& message)
{
    // Pending receives complete outside the BSD syscall dispatcher.
    const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
    if (socket_defunct(fd)) {
        bsd_error(cpu, bsd_support::not_connected);
        return true;
    }
    using namespace darwin::socket;
    const auto& iovecs = message.vectors();
    const auto receive_capacity = message.capacity();
    const auto control_address = message.control_address();
    const auto control_capacity = message.control_capacity();

    GuestSocketReceiveTarget target {memory_, 0, 0, iovecs};

    const auto receive_record = [&](auto& queue) {
        const auto packet = queue.next();
        if (packet.empty())
            return false;
        const auto count = std::min(packet.size(), receive_capacity);
        if (!target.copy(packet.first(count)) ||
            !message.copy_name(memory_, {}) ||
            !message.finish(memory_, 0, count < packet.size() ? 0x10U : 0U)) {
            bsd_error(cpu, efault);
        } else {
            if ((message.flags() & 0x2U) == 0) // MSG_PEEK
                queue.consume();
            bsd_success(cpu, static_cast<std::uint32_t>(count));
        }
        return true;
    };
    if (const auto socket = system_event_sockets_.find(fd);
        socket != system_event_sockets_.end()) {
        std::lock_guard lock { shared_state_->socket_mutex };
        return receive_record(*socket->second);
    }
    if (const auto control = kernel_control_endpoints_.find(fd);
        control != kernel_control_endpoints_.end()) {
        std::lock_guard lock { control->second->mutex };
        return receive_record(*control->second);
    }

    if (const auto udp = virtual_udp_sockets_.find(fd);
        udp != virtual_udp_sockets_.end()) {
        const auto received = udp->second->receive(receive_capacity, &target);
        if (!received) {
            if (!target.failed()) return false;
            bsd_error(cpu, efault);
            return true;
        }

        if (!message.copy_name(memory_, received->source_address)) {
            bsd_error(cpu, efault);
            return true;
        }

        const auto option_enabled = [&](std::uint32_t level,
                                        std::uint32_t option) {
            if (control_address == 0)
                return false; // recvit does not request ancillary output
            const auto descriptor = socket_options_.find(fd);
            if (descriptor == socket_options_.end())
                return false;
            return descriptor->second->enabled(level, option);
        };
        const auto family = udp->second->family();
        bsd::VirtualUdpAncillaryOptions options;
        if (family == darwin::network::address_family_inet) {
            options.receive_destination_address =
                option_enabled(darwin::network::protocol_ip,
                    darwin::network::ip_receive_destination_address);
            options.receive_interface =
                option_enabled(darwin::network::protocol_ip,
                    darwin::network::ip_receive_interface);
            options.receive_hop_limit = option_enabled(
                darwin::network::protocol_ip, darwin::network::ip_receive_ttl);
        } else {
            options.receive_destination_address =
                option_enabled(darwin::network::protocol_ipv6,
                    darwin::network::ipv6_packet_info);
            options.receive_hop_limit =
                option_enabled(darwin::network::protocol_ipv6,
                    darwin::network::ipv6_hop_limit);
        }
        const auto control =
            bsd::make_virtual_udp_ancillary(family, *received, options);
        const auto copied_control =
            std::min<std::size_t>(control_capacity, control.size());
        std::uint32_t message_flags = 0;
        if (copied_control < control.size())
            message_flags |= message_control_truncated;
        if (copied_control != 0 &&
            (control_address == 0 ||
                !GuestSocketReceiveTarget {memory_, control_address,
                    static_cast<std::uint32_t>(copied_control)}.copy(
                    std::span<const std::byte> { control }.first(
                        copied_control)))) {
            bsd_error(cpu, efault);
            return true;
        }
        if (!message.finish(memory_, static_cast<std::uint32_t>(copied_control),
                message_flags)) {
            bsd_error(cpu, efault);
            return true;
        }
        bsd_success(cpu, static_cast<std::uint32_t>(received->bytes.size()));
        output_.write("[network] recvmsg virtual UDP fd=" + std::to_string(fd) +
                      " bytes=" + std::to_string(received->bytes.size()) +
                      " control=" + std::to_string(copied_control) + "\n");
        return true;
    }

    if (const auto host = host_sockets_.find(fd); host != host_sockets_.end()) {
        const auto received = host->second->receive(receive_capacity, &target);
        if (received.status == HostSocketStatus::WouldBlock)
            return false;
        if (received.status == HostSocketStatus::Error) {
            bsd_error(cpu, received.darwin_error);
            return true;
        }

        if (!message.copy_name(memory_, received.address)) {
            bsd_error(cpu, efault);
            return true;
        }

        const auto option_enabled = [&](std::uint32_t level,
                                        std::uint32_t option) {
            if (control_address == 0)
                return false; // recvit does not request ancillary output
            const auto descriptor = socket_options_.find(fd);
            if (descriptor == socket_options_.end())
                return false;
            return !received.metadata_consumed &&
                   descriptor->second->enabled(
                       level, option, sizeof(std::uint32_t));
        };
        std::vector<std::byte> guest_control;
        const auto append_u32 = [](std::vector<std::byte>& bytes,
                                    std::uint32_t value) {
            for (std::size_t byte = 0; byte < sizeof(value); ++byte) {
                bytes.push_back(static_cast<std::byte>(value >> (byte * 8U)));
            }
        };
        const auto append_control = [&](std::uint32_t level, std::uint32_t type,
                                        std::span<const std::byte> payload) {
            const auto length = darwin::network::arm32_control_header_size +
                                static_cast<std::uint32_t>(payload.size());
            append_u32(guest_control, length);
            append_u32(guest_control, level);
            append_u32(guest_control, type);
            guest_control.insert(
                guest_control.end(), payload.begin(), payload.end());
            while ((guest_control.size() & 3U) != 0) {
                guest_control.push_back(std::byte { 0 });
            }
        };
        const auto received_interface_index = received.interface_index.value_or(
            host_network_policy_ == HostNetworkPolicy::Loopback ? 1U : 2U);
        const auto interface_name = received_interface_index == 1U
                                        ? std::string { "lo0" }
                                        : std::string { "en0" };
        darwin::network::InterfaceSnapshot receive_interface;
        if (const auto snapshot = network_interface_snapshot(interface_name)) {
            receive_interface = *snapshot;
        } else {
            receive_interface.name = interface_name;
            receive_interface.index = interface_name == "lo0" ? 1U : 2U;
            receive_interface.type =
                interface_name == "lo0"
                    ? darwin::network::interface_type_loopback
                    : darwin::network::interface_type_ethernet;
        }
        if (host->second->darwin_family() ==
            darwin::network::address_family_inet) {
            if (option_enabled(darwin::network::protocol_ip,
                    darwin::network::ip_receive_destination_address)) {
                std::array<std::byte, 4> destination { };
                std::copy_n(received.destination_address.begin(),
                    std::min(destination.size(),
                        received.destination_address.size()),
                    destination.begin());
                append_control(darwin::network::protocol_ip,
                    darwin::network::ip_receive_destination_address,
                    destination);
            }
            if (option_enabled(darwin::network::protocol_ip,
                    darwin::network::ip_receive_interface)) {
                std::array<std::byte, darwin::network::arm32_sockaddr_dl_size>
                    link { };
                link[0] = static_cast<std::byte>(link.size());
                link[1] = static_cast<std::byte>(
                    darwin::network::address_family_link);
                link[2] = static_cast<std::byte>(receive_interface.index);
                link[3] = static_cast<std::byte>(receive_interface.index >> 8U);
                link[4] = static_cast<std::byte>(receive_interface.type);
                const auto name_length =
                    std::min<std::size_t>(receive_interface.name.size(), 12U);
                link[5] = static_cast<std::byte>(name_length);
                link[6] = static_cast<std::byte>(std::min<std::size_t>(
                    receive_interface.link_address_length, 12U - name_length));
                for (std::size_t index = 0; index < name_length; ++index) {
                    link[8U + index] =
                        static_cast<std::byte>(receive_interface.name[index]);
                }
                for (std::size_t index = 0;
                    index < std::to_integer<std::uint8_t>(link[6]); ++index) {
                    link[8U + name_length + index] =
                        receive_interface.link_address[index];
                }
                append_control(darwin::network::protocol_ip,
                    darwin::network::ip_receive_interface, link);
            }
            if (option_enabled(darwin::network::protocol_ip,
                    darwin::network::ip_receive_ttl) &&
                received.hop_limit) {
                const std::array ttl { static_cast<std::byte>(
                    *received.hop_limit) };
                append_control(darwin::network::protocol_ip,
                    darwin::network::ip_receive_ttl, ttl);
            }
        } else if (host->second->darwin_family() ==
                   darwin::network::address_family_inet6) {
            if (option_enabled(darwin::network::protocol_ipv6,
                    darwin::network::ipv6_packet_info)) {
                std::array<std::byte, 20> packet_info { };
                std::copy_n(received.destination_address.begin(),
                    std::min<std::size_t>(
                        16, received.destination_address.size()),
                    packet_info.begin());
                for (std::size_t byte = 0; byte < sizeof(std::uint32_t);
                    ++byte) {
                    packet_info[16U + byte] = static_cast<std::byte>(
                        received_interface_index >> (byte * 8U));
                }
                append_control(darwin::network::protocol_ipv6,
                    darwin::network::ipv6_packet_info, packet_info);
            }
            if (option_enabled(darwin::network::protocol_ipv6,
                    darwin::network::ipv6_hop_limit) &&
                received.hop_limit) {
                std::array<std::byte, 4> hop_limit { };
                for (std::size_t byte = 0; byte < hop_limit.size(); ++byte) {
                    hop_limit[byte] = static_cast<std::byte>(
                        *received.hop_limit >> (byte * 8U));
                }
                append_control(darwin::network::protocol_ipv6,
                    darwin::network::ipv6_hop_limit, hop_limit);
            }
        }
        const auto copied_control =
            std::min<std::size_t>(control_capacity, guest_control.size());
        std::uint32_t message_flags = 0;
        if (copied_control < guest_control.size()) {
            message_flags |= message_control_truncated;
        }
        if (copied_control != 0 &&
            (control_address == 0 ||
                !GuestSocketReceiveTarget {memory_, control_address,
                    static_cast<std::uint32_t>(copied_control)}.copy(
                    std::span<const std::byte> { guest_control }.first(
                        copied_control)))) {
            bsd_error(cpu, efault);
            return true;
        }
        if (!message.finish(memory_, static_cast<std::uint32_t>(copied_control),
                message_flags)) {
            bsd_error(cpu, efault);
            return true;
        }
        bsd_success(cpu, static_cast<std::uint32_t>(received.transferred));
        output_.write("[network] recvmsg host fd=" + std::to_string(fd) +
                      " bytes=" + std::to_string(received.transferred) +
                      " iov=" + std::to_string(iovecs.size()) + "\n");
        return true;
    }

    const auto endpoint = socket_pair_endpoints_.find(fd);
    if (endpoint == socket_pair_endpoints_.end()) {
        bsd_error(cpu, virtual_descriptors_.contains(fd) ? enotconn : ebadf);
        return true;
    }
    std::lock_guard socket_lock { shared_state_->socket_mutex };
    if (!endpoint->second.description) {
        bsd_error(cpu, ebadf);
        return true;
    }
    // Importing SCM_RIGHTS can move entries in socket_pair_endpoints_.
    const auto description = endpoint->second.description;
    auto& queue = endpoint->second.receive_queue();
    const auto before = std::pair { queue.read_offset, queue.ancillary.size() };
    const bool end_of_stream = !endpoint->second.local_read_open() ||
                               !endpoint->second.peer_write_open();
    SocketRightsControl control;
    const auto received = LocalSocketReceive::read(
        queue.bytes, queue.ancillary, queue.read_offset, receive_capacity,
        end_of_stream,
        [&](std::span<const std::byte> bytes, std::size_t offset) {
            return target.copy_at(bytes, offset);
        },
        [&](const auto& transfers) {
            return control.externalize(
                transfers, shared_state_->darwin_version, control_address != 0,
                file_descriptor_limit(),
                [&](std::uint32_t candidate) {
                    return !file_descriptors_.contains(candidate) &&
                           !virtual_descriptors_.contains(candidate) &&
                           !duplicated_descriptors_.contains(candidate);
                },
                [&](const auto& transfer) {
                    return import_descriptor(transfer);
                });
        });
    if (before != std::pair { queue.read_offset, queue.ancillary.size() }) {
        ++description->lifetime->readiness_generation;
        if (poll_gate_.attached())
            shared_state_->note_io_object_transition(description->lifetime->io_object_id);
    }
    if (!received.ready)
        return false;
    if (received.error != 0) {
        bsd_error(cpu, received.error);
        return true;
    }

    if (!message.copy_name(memory_, {})) {
        bsd_error(cpu, efault);
        return true;
    }
    const auto copied_control = control.prefix(control_capacity);
    const auto actual_control = static_cast<std::uint32_t>(copied_control.size());
    const auto message_flags = control.flags(control_capacity);
    if (!copied_control.empty() &&
        !GuestSocketReceiveTarget {memory_, control_address, actual_control}.copy(copied_control)) {
        bsd_error(cpu, efault);
        return true;
    }
    if (!message.finish(memory_, actual_control, message_flags)) {
        bsd_error(cpu, efault);
        return true;
    }
    bsd_success(cpu, static_cast<std::uint32_t>(received.transferred));
    output_.write("[network] recvmsg fd=" + std::to_string(fd) +
                  " bytes=" + std::to_string(received.transferred) +
                  " rights=" + std::to_string(control.imported()) + "\n");
    return true;
}

bool CompatibilityKernel::receive_socket_bytes(Cpu& cpu, std::uint32_t fd,
    std::uint32_t address, std::uint32_t size,
    const GuestSocketAddressOutput& source,
    std::span<const GuestReadVector> vectors, bool peek)
{
    if (socket_defunct(fd)) {
        bsd_error(cpu, bsd_support::not_connected);
        return true;
    }
    if (size == 0) {
        bsd_success(cpu, 0);
        return true;
    }
    if (bpf_descriptors_.contains(fd)) {
        return receive_bpf_bytes(cpu, fd, address, size, vectors);
    }
    const auto receive_record = [&](auto& queue) {
        const auto packet = queue.next();
        if (packet.empty())
            return false;
        const auto count = std::min<std::size_t>(packet.size(), size);
        if (!GuestReadBuffer {address, vectors}.copy(memory_, packet.first(count)) ||
            !source.copy_received(memory_, {})) {
            bsd_error(cpu, efault);
        } else {
            if (!peek)
                queue.consume();
            bsd_success(cpu, static_cast<std::uint32_t>(count));
        }
        return true;
    };
    if (const auto socket = system_event_sockets_.find(fd);
        socket != system_event_sockets_.end()) {
        std::lock_guard lock { shared_state_->socket_mutex };
        return receive_record(*socket->second);
    }
    if (const auto control = kernel_control_endpoints_.find(fd);
        control != kernel_control_endpoints_.end()) {
        std::lock_guard lock { control->second->mutex };
        return receive_record(*control->second);
    }
    if (const auto event_stream = wifi_driver_event_streams_.find(fd);
        event_stream != wifi_driver_event_streams_.end() &&
        event_stream->second) {
        // A fork or dup can share the stream. Keep the prepared span valid
        // through copyout and consume only after a successful copy.
        std::lock_guard lock { shared_state_->socket_mutex };
        if (!event_stream->second->readable())
            return false;
        const auto previous_format = event_stream->second->format();
        const auto bytes = event_stream->second->prepare_read(size);
        if (!GuestReadBuffer {address, vectors}.copy(memory_, bytes)) {
            bsd_error(cpu, darwin::error::bad_address);
        } else {
            if (previous_format == darwin::network::apple80211_driver::
                                        EventStreamFormat::Undetected) {
                output_.write(
                    "[wifi-driver] event-stream pid=" +
                    std::to_string(process_.pid) + " fd=" + std::to_string(fd) +
                    " profile=" +
                    std::string { event_stream->second->format_name() } +
                    " read-capacity=" + std::to_string(size) + "\n");
            }
            event_stream->second->consume(bytes.size());
            bsd_success(cpu, static_cast<std::uint32_t>(bytes.size()));
        }
        return true;
    }
    if (const auto descriptor = virtual_descriptors_.find(fd);
        descriptor != virtual_descriptors_.end() &&
        descriptor->second == bsd::offline_serial_device::descriptor_kind) {
        const auto bytes = shared_state_->offline_serial->read(size);
        if (bytes.empty())
            return false;
        if (!GuestReadBuffer {address, vectors}.copy(memory_, bytes)) {
            bsd_error(cpu, darwin::error::bad_address);
        } else {
            bsd_success(cpu, static_cast<std::uint32_t>(bytes.size()));
        }
        return true;
    }
    GuestSocketReceiveTarget target {memory_, address, size, vectors};
    if (const auto descriptor = virtual_descriptors_.find(fd);
        descriptor != virtual_descriptors_.end() &&
        descriptor->second == CompassDevice::descriptor_kind && shared_state_->sensors) {
        const auto bytes = shared_state_->compass.read(*shared_state_->sensors,
            shared_state_->clock.now(), size);
        if (bytes.empty() && size != 0) return false;
        if (!GuestReadBuffer {address, vectors}.copy(memory_, bytes))
            bsd_error(cpu, darwin::error::bad_address);
        else bsd_success(cpu, static_cast<std::uint32_t>(bytes.size()));
        return true;
    }
    if (const auto host = host_sockets_.find(fd); host != host_sockets_.end()) {
        const auto received = host->second->receive(size, &target);
        if (received.status == HostSocketStatus::WouldBlock)
            return false;
        if (received.status == HostSocketStatus::Error) {
            bsd_error(cpu, received.darwin_error);
            return true;
        }
        if (!source.copy_received(memory_, received.address)) {
            bsd_error(cpu, darwin::error::bad_address);
        } else {
            bsd_success(cpu, static_cast<std::uint32_t>(received.transferred));
        }
        return true;
    }
    if (const auto udp = virtual_udp_sockets_.find(fd);
        udp != virtual_udp_sockets_.end()) {
        const auto received = udp->second->receive(size, &target);
        if (!received) {
            if (!target.failed()) return false;
            bsd_error(cpu, efault);
            return true;
        }
        if (!source.copy_received(memory_, received->source_address)) {
            bsd_error(cpu, darwin::error::bad_address);
        } else {
            bsd_success(
                cpu, static_cast<std::uint32_t>(received->bytes.size()));
            output_.write(
                "[network] virtual UDP receive fd=" + std::to_string(fd) +
                " bytes=" + std::to_string(received->bytes.size()) + "\n");
        }
        return true;
    }
    if (const auto descriptor = virtual_descriptors_.find(fd);
        descriptor != virtual_descriptors_.end() &&
        descriptor->second == bsd::baseband_device::descriptor_kind) {
        const auto endpoint = baseband_open_description(fd);
        auto bytes =
            endpoint ? endpoint->receive(size) : std::vector<std::byte> { };
        if (bytes.empty()) {
            if (endpoint && endpoint->receive_eof()) {
                bsd_success(cpu, 0);
                return true;
            }
            return false;
        }
        if (!GuestReadBuffer {address, vectors}.copy(memory_, bytes)) {
            bsd_error(cpu, darwin::error::bad_address);
        } else {
            bsd_success(cpu, static_cast<std::uint32_t>(bytes.size()));
            output_.write(
                "[baseband] read pid=" + std::to_string(process_.pid) + " fd=" +
                std::to_string(fd) + " bytes=" + std::to_string(bytes.size()) +
                " hex=" + bsd_support::format_payload_prefix(bytes) + "\n");
        }
        return true;
    }
    if (const auto descriptor = virtual_descriptors_.find(fd);
        descriptor != virtual_descriptors_.end() &&
        descriptor->second == "route-socket") {
        const auto message = consume_route_message(fd);
        if (!message)
            return false;
        const auto copied_size =
            std::min<std::size_t>(size, message->bytes.size());
        if (!GuestReadBuffer {address, vectors}.copy(
                memory_, std::span<const std::byte> { message->bytes }.first(
                             copied_size))) {
            bsd_error(cpu, darwin::error::bad_address);
        } else {
            bsd_success(cpu, static_cast<std::uint32_t>(copied_size));
        }
        return true;
    }
    const auto endpoint = socket_pair_endpoints_.find(fd);
    if (endpoint == socket_pair_endpoints_.end())
        return false;
    LocalSocketReceive::Result received;
    {
        std::lock_guard socket_lock { shared_state_->socket_mutex };
        if (!endpoint->second.description)
            return false;
        // Importing SCM_RIGHTS can move entries in socket_pair_endpoints_.
        const auto description = endpoint->second.description;
        auto& queue = endpoint->second.receive_queue();
        const auto before = std::pair { queue.read_offset, queue.ancillary.size() };
        const bool end_of_stream = !endpoint->second.local_read_open() ||
                                   !endpoint->second.peer_write_open();
        SocketRightsControl control;
        received = LocalSocketReceive::read(
            queue.bytes, queue.ancillary, queue.read_offset, size,
            end_of_stream,
            [&](std::span<const std::byte> bytes, std::size_t offset) {
                return target.copy_at(bytes, offset);
            },
            [&](const auto& transfers) {
                return control.externalize(
                    transfers, shared_state_->darwin_version, false,
                    file_descriptor_limit(),
                    [&](std::uint32_t candidate) {
                        return !file_descriptors_.contains(candidate) &&
                               !virtual_descriptors_.contains(candidate) &&
                               !duplicated_descriptors_.contains(candidate);
                    },
                    [&](const auto& transfer) {
                        return import_descriptor(transfer);
                    });
            });
        if (before != std::pair { queue.read_offset, queue.ancillary.size() }) {
            ++description->lifetime->readiness_generation;
            if (poll_gate_.attached())
                shared_state_->note_io_object_transition(description->lifetime->io_object_id);
        }
    }
    if (!received.ready)
        return false;
    if (received.error != 0) {
        bsd_error(cpu, received.error);
        return true;
    }
    if (!source.copy_received(memory_, {})) {
        bsd_error(cpu, efault);
        return true;
    }
    bsd_success(cpu, static_cast<std::uint32_t>(received.transferred));
    output_.write("[network] read fd=" + std::to_string(fd) +
                  " bytes=" + std::to_string(received.transferred) + "\n");
    return true;
}

std::optional<std::uint32_t> CompatibilityKernel::socket_type(
    std::uint32_t descriptor) const
{
    const auto found = virtual_descriptors_.find(descriptor);
    if (found == virtual_descriptors_.end())
        return std::nullopt;
    const auto& kind = found->second;
    using namespace darwin::socket;
    if (kind == "unix-stream" || kernel_network::is_isolated_stream_descriptor(kind))
        return stream;
    if (kind == "unix-dgram" || kind == "inet-dgram" || kind == "inet6-dgram")
        return datagram;
    if (kind == "unix-seqpacket")
        return sequenced_packet;
    if (kind == "route-socket" || kind == "system-event-socket")
        return raw;
    if (kind == "socketpair") {
        const auto endpoint = socket_pair_endpoints_.find(descriptor);
        if (endpoint != socket_pair_endpoints_.end() && endpoint->second.description &&
            endpoint->second.description->lifetime)
            return endpoint->second.description->lifetime->socket_type;
        return std::nullopt;
    }
    if (kind == bsd::kernel_control::descriptor_kind) {
        const auto endpoint = kernel_control_endpoints_.find(descriptor);
        if (endpoint != kernel_control_endpoints_.end() && endpoint->second)
            return endpoint->second->socket_type;
        return std::nullopt;
    }
    if (const auto host = host_sockets_.find(descriptor); host != host_sockets_.end())
        return host->second->darwin_type();
    return std::nullopt;
}

bool CompatibilityKernel::copy_socket_address(std::uint32_t address,
    std::uint32_t length_address, std::span<const std::byte> socket_address)
{
    const auto output = GuestSocketAddressOutput::capture(memory_, address, length_address);
    return output && output->copy(memory_, socket_address);
}

bool CompatibilityKernel::complete_host_accept(Cpu& cpu,
    std::uint32_t listener_fd, const GuestSocketAddressOutput& output)
{
    const auto host = host_sockets_.find(listener_fd);
    if (host == host_sockets_.end()) {
        bsd_error(cpu, ebadf);
        return true;
    }
    const auto& options = socket_options_.at(listener_fd);
    if (options->defunct()) {
        const bool nonblocking = (file_status_flags_[listener_fd] &
            darwin::open_flag::non_block) != 0;
        if (const auto error = options->defunct_accept_error(
                nonblocking, host->second->preserved_accept_count() != 0)) {
            bsd_error(cpu, *error);
            return true;
        }
    }
    auto accepted = host->second->accept();
    if (accepted.status == HostSocketStatus::WouldBlock)
        return false;
    if (accepted.status == HostSocketStatus::Error) {
        bsd_error(cpu, accepted.darwin_error);
        return true;
    }
    const auto fd = install_host_socket(accepted.accepted_socket);
    if (!fd) {
        if (shared_state_->darwin_version < DarwinGeneration::Ios6) {
            host->second->restore_accept(std::move(accepted));
            shared_state_->note_io_event_transition();
        }
        bsd_error(cpu, 24); // EMFILE
        return true;
    }
    file_status_flags_[*fd] =
        static_cast<std::uint32_t>(file_status_flags_[listener_fd]);
    if (!output.copy_optional(memory_, accepted.address)) {
        host_sockets_.erase(*fd);
        ++host_sockets_generation_;
        virtual_descriptors_.erase(*fd);
        file_status_flags_.erase(*fd);
        descriptor_flags_.erase(*fd);
        socket_options_.erase(*fd);
        bsd_error(cpu, efault);
        return true;
    }
    bsd_success(cpu, *fd);
    return true;
}

bool CompatibilityKernel::complete_unix_accept(Cpu& cpu,
    std::uint32_t listener_fd, const GuestSocketAddressOutput& output)
{
    if (!virtual_descriptors_.contains(listener_fd)) {
        bsd_error(cpu, ebadf);
        return true;
    }
    if (!socket_listening(listener_fd)) {
        bsd_error(cpu, einval);
        return true;
    }
    const auto listener = unix_listener_states_.find(listener_fd);
    if (listener == unix_listener_states_.end()) {
        const auto descriptor = virtual_descriptors_.find(listener_fd);
        if (descriptor != virtual_descriptors_.end() &&
            kernel_network::is_isolated_stream_descriptor(descriptor->second)) {
            const auto nonblocking = (file_status_flags_[listener_fd] &
                darwin::open_flag::non_block) != 0;
            if (const auto error = socket_options_.at(listener_fd)->
                    defunct_accept_error(nonblocking, false)) {
                bsd_error(cpu, *error);
                return true;
            }
            // No route can produce a peer while isolated. A blocking accept
            // therefore remains asleep, just as it would on an empty local
            // listener, instead of failing merely because no HostSocket exists.
            return false;
        }
        bsd_error(cpu, einval);
        return true;
    }

    std::lock_guard socket_lock { shared_state_->socket_mutex };
    const auto queued = !listener->second->pending_endpoints.empty();
    const auto nonblocking = (file_status_flags_[listener_fd] &
        darwin::open_flag::non_block) != 0;
    if (const auto error = listener->second->options->
            defunct_accept_error(nonblocking, queued)) {
        bsd_error(cpu, *error);
        return true;
    }
    if (!queued)
        return false;
    const auto accepted_fd = allocate_file_descriptor();
    if (!accepted_fd) {
        if (shared_state_->darwin_version >= DarwinGeneration::Ios6) {
            listener->second->pending_endpoints.pop_front();
            ++*listener->second->readiness_generation;
            shared_state_->note_io_object_transition(listener->second->options->unix_io_object_id);
        }
        bsd_error(cpu, 24); // EMFILE
        return true;
    }
    auto accepted =
        std::move(listener->second->pending_endpoints.front());
    listener->second->pending_endpoints.pop_front();
    ++*listener->second->readiness_generation;
    if (poll_gate_.attached()) {
        shared_state_->note_io_object_transition(listener->second->options->unix_io_object_id);
        shared_state_->note_io_object_transition(accepted.endpoint.io_object_id());
    }
    const auto pair = accepted.endpoint.pair;
    virtual_descriptors_[*accepted_fd] = "unix-stream";
    socket_pair_endpoints_[*accepted_fd] = std::move(accepted.endpoint);
    file_status_flags_[*accepted_fd] =
        static_cast<std::uint32_t>(file_status_flags_[listener_fd]);
    descriptor_flags_[*accepted_fd] = 0;

    constexpr std::array<std::byte, 2> unnamed_peer { std::byte { 2 },
        static_cast<std::byte>(darwin::socket::local) };
    if (!output.copy_optional(memory_, unnamed_peer)) {
        virtual_descriptors_.erase(*accepted_fd);
        socket_pair_endpoints_.erase(*accepted_fd);
        file_status_flags_.erase(*accepted_fd);
        descriptor_flags_.erase(*accepted_fd);
        bsd_error(cpu, efault);
        return true;
    }
    output_.write("[network] accept pid=" + std::to_string(process_.pid) +
                  " listener-fd=" + std::to_string(listener_fd) +
                  " fd=" + std::to_string(*accepted_fd) +
                  " pair=" + std::to_string(pair) + "\n");
    socket_options_[*accepted_fd] = std::move(accepted.options);
    bsd_success(cpu, *accepted_fd);
    return true;
}

std::optional<std::uint32_t> CompatibilityKernel::install_host_socket(
    std::shared_ptr<HostSocket> socket)
{
    if (!socket)
        return std::nullopt;
    const auto fd = allocate_file_descriptor();
    if (!fd)
        return std::nullopt;
    const auto ipv6 =
        socket->darwin_family() == darwin::network::address_family_inet6;
    const auto stream = socket->darwin_type() == 1;
    virtual_descriptors_[*fd] = ipv6 ? (stream ? "inet6-stream" : "inet6-dgram")
                                     : (stream ? "inet-stream" : "inet-dgram");
    host_sockets_[*fd] = std::move(socket);
    ++host_sockets_generation_;
    socket_options_[*fd] = std::make_shared<SocketOptions>();
    file_status_flags_[*fd] = darwin::open_flag::read_write;
    descriptor_flags_[*fd] = 0;
    return fd;
}

void CompatibilityKernel::apply_wifi_transition(
    const WifiSnapshot& before, const WifiSnapshot& after)
{
    constexpr std::string_view name { "en0" };
    bool flags_changed = false;
    bool address_added = false;
    bool address_deleted = false;
    std::optional<darwin::network::InterfaceSnapshot> deleted_address_snapshot;
    {
        std::lock_guard network_lock { shared_state_->network_mutex };
        const auto found =
            shared_state_->network_interfaces.find(std::string { name });
        if (found == shared_state_->network_interfaces.end())
            return;
        auto& interface = found->second;
        const auto previous_flags = interface.flags;
        const auto previous_ipv4 = interface.has_ipv4;
        if (previous_ipv4 && !after.ipv4) {
            deleted_address_snapshot =
                kernel_network::make_interface_snapshot(name, interface);
        }

        // IFF_OACTIVE describes an in-progress transmission, not association.
        constexpr auto link_flags =
            darwin::network::interface_flag_up |
            darwin::network::interface_flag_running |
            darwin::network::interface_flag_output_active;
        interface.flags &= static_cast<std::uint16_t>(~link_flags);
        if (after.powered)
            interface.flags |= darwin::network::interface_flag_up;
        if (after.associated_access_point)
            interface.flags |= darwin::network::interface_flag_running;
        else {
            interface.ipv4_signature = { };
            interface.ipv6_signature = { };
        }

        interface.has_ipv4 = after.ipv4.has_value();
        interface.ipv4_address = { };
        interface.ipv4_netmask = { };
        interface.ipv4_broadcast = { };
        interface.ipv4_gateway = { };
        if (after.ipv4) {
            const auto make_sockaddr =
                [](const std::array<std::byte, 4>& value) {
                    std::array<std::byte, 16> result { };
                    result[0] = std::byte { 16 };
                    result[1] = static_cast<std::byte>(
                        darwin::network::address_family_inet);
                    std::copy(value.begin(), value.end(), result.begin() + 4);
                    return result;
                };
            interface.ipv4_address = make_sockaddr(after.ipv4->address);
            interface.ipv4_netmask = make_sockaddr(after.ipv4->netmask);
            interface.ipv4_broadcast = make_sockaddr(after.ipv4->broadcast);
            interface.ipv4_gateway = make_sockaddr(after.ipv4->gateway);
        }
        flags_changed = previous_flags != interface.flags;
        address_added = !previous_ipv4 && interface.has_ipv4;
        address_deleted = previous_ipv4 && !interface.has_ipv4;
    }

    synchronize_interface_routes(name, darwin::network::address_family_inet);

    const auto was_linked = before.associated_access_point.has_value();
    const auto is_linked = after.associated_access_point.has_value();
    if (was_linked != is_linked) {
        post_data_link_event(
            name, is_linked ? darwin::network::kernel_event_link_on
                            : darwin::network::kernel_event_link_off);
    }
    if (flags_changed) {
        post_data_link_event(
            name, darwin::network::kernel_event_interface_flags_changed);
    }
    if (address_added) {
        post_network_event(name, darwin::network::kernel_event_inet_subclass,
            darwin::network::kernel_event_inet_new_address);
    } else if (address_deleted) {
        post_network_event(name, darwin::network::kernel_event_inet_subclass,
            darwin::network::kernel_event_inet_address_deleted,
            std::move(deleted_address_snapshot));
    }
    namespace driver = darwin::network::apple80211_driver;
    const bool association_changed =
        was_linked != is_linked ||
        (was_linked && is_linked &&
            before.associated_access_point->bssid !=
                after.associated_access_point->bssid);
    if (before.powered != after.powered)
        inject_wifi_driver_event(driver::event_power_changed);
    if (association_changed) {
        inject_wifi_driver_event(driver::event_ssid_changed);
        inject_wifi_driver_event(driver::event_bssid_changed);
    }
    if (before.powered != after.powered || association_changed)
        inject_wifi_driver_event(driver::event_link_changed);
}

void CompatibilityKernel::inject_wifi_driver_event(std::uint32_t code)
{
    namespace driver = darwin::network::apple80211_driver;
    const auto event = code == driver::event_link_changed
                           ? driver::link_event(wifi_state_->snapshot())
                           : driver::Event { code, { } };
    std::lock_guard lock { shared_state_->socket_mutex };
    // The ioctl issuer, the scan requester and the listeners need not
    // belong to the same process. Each open stream receives one copy.
    std::erase_if(shared_state_->wifi_event_listeners, [&](const auto& entry) {
        const auto listener = entry.lock();
        if (listener)
            listener->enqueue(event);
        return !listener;
    });
    kernel_network::post_kernel_event_locked(*shared_state_, driver::event_class,
        driver::event_subclass, code, event.kernel_data("en0"));
}

void CompatibilityKernel::post_network_event(std::string_view interface_name,
    std::uint32_t event_subclass, std::uint32_t event_code,
    std::optional<darwin::network::InterfaceSnapshot> address_snapshot)
{
    darwin::network::InterfaceSnapshot snapshot;
    {
        std::lock_guard network_lock { shared_state_->network_mutex };
        const auto interface = shared_state_->network_interfaces.find(
            std::string { interface_name });
        if (interface == shared_state_->network_interfaces.end())
            return;
        // XNU's dlil_post_complete_msg advances if_generation for link,
        // flag and address events. NECP uses it to invalidate cached details
        // even when the route still selects the same interface index.
        ++interface->second.generation;
        snapshot = address_snapshot ? std::move(*address_snapshot)
                                    : kernel_network::make_interface_snapshot(
                                          interface->first, interface->second);
    }
    const auto event_data =
        event_subclass == darwin::network::kernel_event_inet_subclass
            ? darwin::network::make_ipv4_network_event_data(snapshot)
            : (event_subclass == darwin::network::kernel_event_inet6_subclass
                      ? darwin::network::make_ipv6_network_event_data(snapshot)
                      : darwin::network::make_network_event_data(snapshot));

    {
        std::lock_guard socket_lock { shared_state_->socket_mutex };
        kernel_network::post_kernel_event_locked(*shared_state_,
            darwin::network::kernel_event_network_class, event_subclass,
            event_code, event_data);
    }
    refresh_network_policy_clients();
}

void CompatibilityKernel::post_data_link_event(
    std::string_view interface_name, std::uint32_t event_code)
{
    post_network_event(interface_name,
        darwin::network::kernel_event_data_link_subclass, event_code);
}

void CompatibilityKernel::set_system_event_filter(
    SystemEventSocket& socket, const std::array<std::uint32_t, 3>& filter)
{
    namespace driver = darwin::network::apple80211_driver;
    std::lock_guard lock { shared_state_->socket_mutex };
    if (socket.filter == filter)
        return;
    socket.filter = filter;
    if (filter != std::array { darwin::network::kernel_event_vendor_apple,
                      driver::event_class, driver::event_subclass })
        return;

    // The radio may already be linked when a new monitor attaches. A
    // snapshot belongs to this socket only, never to existing subscribers.
    const auto event = driver::link_event(wifi_state_->snapshot());
    socket.enqueue(std::make_shared<const KernelSharedState::KernelEvent>(
        make_kernel_event_locked(*shared_state_, driver::event_class,
            driver::event_subclass, event.code, event.kernel_data("en0"))));
    shared_state_->note_io_event_transition();
}

void KernelSharedState::SystemEventSocket::enqueue(
    const std::shared_ptr<const KernelEvent>& event)
{
    // XNU's wildcard at either outer level covers its children too.
    constexpr auto any = darwin::network::kernel_event_any;
    const auto [vendor, event_class, subclass] = filter;
    if (vendor != any) {
        if (vendor != event->vendor)
            return;
        if (event_class != any &&
            (event_class != event->event_class ||
                (subclass != any && subclass != event->event_subclass)))
            return;
    }
    if (pending.size() >= darwin::network::maximum_retained_kernel_events)
        return;
    if (pending.empty())
        ++read_generation;
    pending_bytes += static_cast<std::uint32_t>(event->bytes.size());
    pending.push_back(event);
}

std::span<const std::byte> KernelSharedState::SystemEventSocket::next() const
{
    if (pending.empty())
        return { };
    return pending.front()->bytes;
}

void KernelSharedState::SystemEventSocket::consume()
{
    pending_bytes -= static_cast<std::uint32_t>(pending.front()->bytes.size());
    pending.pop_front();
}

bool CompatibilityKernel::route_message_available(std::uint32_t fd) const
{
    const auto socket = route_socket_states_.find(fd);
    if (socket == route_socket_states_.end() || !socket->second)
        return false;
    const auto& state = *socket->second;
    std::lock_guard route_lock { shared_state_->route_socket_mutex };
    const auto& messages = shared_state_->route_socket_messages;
    // Retained messages predate most probes. Fall back to the full scan
    // across a 32-bit identifier wrap, when the tail is no longer maximal.
    if (messages.empty() || (messages.front().identifier <= messages.back().identifier &&
            messages.back().identifier < state.next_message_identifier))
        return false;
    return std::any_of(messages.begin(), messages.end(), [&](const auto& message) {
        if (message.identifier < state.next_message_identifier)
            return false;
        if (message.receiver_socket)
            return *message.receiver_socket == state.identifier;
        return state.protocol == 0 || state.protocol == message.family;
    });
}

std::optional<KernelSharedState::RouteSocketMessage>
CompatibilityKernel::consume_route_message(std::uint32_t fd)
{
    const auto socket = route_socket_states_.find(fd);
    if (socket == route_socket_states_.end() || !socket->second) {
        return std::nullopt;
    }
    auto& state = *socket->second;
    std::lock_guard route_lock { shared_state_->route_socket_mutex };
    const auto message = std::find_if(
        shared_state_->route_socket_messages.begin(),
        shared_state_->route_socket_messages.end(), [&](const auto& candidate) {
            const auto receiver_matches =
                !candidate.receiver_socket ||
                *candidate.receiver_socket == state.identifier;
            const auto family_matches = candidate.receiver_socket ||
                                        state.protocol == 0 ||
                                        state.protocol == candidate.family;
            return candidate.identifier >= state.next_message_identifier &&
                   receiver_matches && family_matches;
        });
    if (message == shared_state_->route_socket_messages.end())
        return std::nullopt;
    state.next_message_identifier = message->identifier + 1U;
    return *message;
}

void CompatibilityKernel::post_route_message(std::vector<std::byte> bytes,
    std::uint8_t family, std::optional<std::uint64_t> receiver_socket)
{
    if (!receiver_socket)
        refresh_network_policy_clients();
    std::lock_guard route_lock { shared_state_->route_socket_mutex };
    KernelSharedState::RouteSocketMessage message;
    message.identifier = shared_state_->next_route_message_identifier++;
    message.bytes = std::move(bytes);
    message.family = family;
    message.receiver_socket = receiver_socket;
    shared_state_->route_socket_messages.push_back(std::move(message));
    while (shared_state_->route_socket_messages.size() >
           darwin::route::maximum_retained_messages) {
        shared_state_->route_socket_messages.pop_front();
    }
    shared_state_->note_io_event_transition();
}

void CompatibilityKernel::synchronize_interface_routes(
    std::string_view interface_name, std::uint8_t family)
{
    KernelSharedState::NetworkInterface interface;
    {
        std::lock_guard network_lock { shared_state_->network_mutex };
        const auto found = shared_state_->network_interfaces.find(
            std::string { interface_name });
        if (found == shared_state_->network_interfaces.end())
            return;
        interface = found->second;
    }

    if (family == darwin::network::address_family_inet)
        shared_state_->virtual_udp_network->update_interface(
            kernel_network::make_interface_snapshot(interface_name, interface));

    std::vector<darwin::route::Entry> replacements;
    if (family == darwin::network::address_family_inet && interface.has_ipv4) {
        const auto loopback =
            (interface.flags & darwin::network::interface_flag_loopback) != 0;
        const auto flags =
            darwin::route::flag_up | (loopback ? darwin::route::flag_host : 0U);
        const auto mask =
            loopback ? std::span<const std::byte> { }
                     : std::span<const std::byte> { interface.ipv4_netmask };
        if (auto route = darwin::route::make_interface_route(
                std::string { interface_name }, interface.index,
                interface.ipv4_address, mask, flags)) {
            replacements.push_back(std::move(*route));
        }
        if (!loopback) {
            if (auto route = darwin::route::make_default_gateway_route(
                    std::string { interface_name }, interface.index,
                    interface.ipv4_gateway)) {
                replacements.push_back(std::move(*route));
            }
        }
    } else if (family == darwin::network::address_family_inet6 &&
               interface.has_ipv6) {
        const auto mask_is_host =
            std::all_of(interface.ipv6_netmask.begin() + 8,
                interface.ipv6_netmask.begin() + 24,
                [](std::byte byte) { return byte == std::byte { 0xff }; });
        if (!mask_is_host) {
            if (auto prefix = darwin::route::make_interface_route(
                    std::string { interface_name }, interface.index,
                    interface.ipv6_address, interface.ipv6_netmask,
                    darwin::route::flag_up | darwin::route::flag_cloning)) {
                replacements.push_back(std::move(*prefix));
            }
        }
        if (auto local = darwin::route::make_interface_route(
                std::string { interface_name }, interface.index,
                interface.ipv6_address, { },
                darwin::route::flag_up | darwin::route::flag_host |
                    darwin::route::flag_local)) {
            replacements.push_back(std::move(*local));
        }
    }

    darwin::route::InterfaceRouteUpdate update;
    const auto address_configured =
        (family == darwin::network::address_family_inet &&
            interface.has_ipv4) ||
        (family == darwin::network::address_family_inet6 && interface.has_ipv6);
    if (address_configured) {
        update = shared_state_->route_table.replace_interface_routes(
            interface_name, family, replacements);
    } else {
        update.removed = shared_state_->route_table.remove_interface_routes(
            interface_name, interface.index, family);
    }
    for (const auto& removed : update.removed) {
        post_route_message(darwin::route::make_entry_message(removed, 0, 0,
                               false, nullptr, darwin::route::message_delete),
            removed.family);
    }
    for (const auto& added : update.added) {
        post_route_message(darwin::route::make_entry_message(added, 0, 0, false,
                               nullptr, darwin::route::message_add),
            added.family);
    }
    if (!update.removed.empty() || !update.added.empty()) {
        output_.write(
            "[network] interface routes if=" + std::string { interface_name } +
            " family=" + std::to_string(family) +
            " removed=" + std::to_string(update.removed.size()) +
            " added=" + std::to_string(update.added.size()) + "\n");
    }
}

bool CompatibilityKernel::descriptor_readable(std::uint32_t fd,
    std::uint64_t* read_generation) const
{
    if (const auto stream = find_descriptor(fsevent_descriptors_, fd);
        stream != fsevent_descriptors_.end())
        return stream->second->state().pending != 0;
    if (const auto policy = find_descriptor(network_policy_descriptors_, fd);
        policy != network_policy_descriptors_.end())
        return policy->second->readable();
    return descriptor_backend_readable(fd, read_generation,
        !unix_listener_states_.empty() && socket_listening(fd), nullptr);
}

const SocketPairEndpoint::ReadObservation& CompatibilityKernel::observe_pair_read(
    const SocketPairEndpoint& endpoint, bool defunct,
    const KernelSharedState::UnixListener* listener) const
{
    auto& observation = endpoint.observed_read;
    const auto& description = *endpoint.description;
    const auto& lifetime = *description.lifetime;
    // Backlog and SOF_DEFUNCT have independent producers. Sample backlog
    // and receive state under the same lock, without caching either.
    std::uint64_t generation = 0;
    if (!listener && !defunct) {
        generation = lifetime.readiness_generation.load(std::memory_order_acquire);
        if (generation == observation.pair_generation)
            return observation;
    }
    std::lock_guard lock { shared_state_->socket_mutex };
    const auto& queue = *description.receive_queue;
    const bool eof = defunct || !lifetime.read_open[endpoint.side].load(std::memory_order_acquire) ||
        !lifetime.write_open[1U - endpoint.side].load(std::memory_order_acquire);
    // Cache the pre-probe stamp. A final close can race the socket lock.
    // The stamp invalidates both directions, but EV_CLEAR observes only
    // this receive tail and EOF, including after a same-size drain/refill.
    observation = { generation, queue.read_generation(eof), static_cast<std::uint32_t>(queue.bytes.size()),
        eof || !queue.bytes.empty() || (listener && !listener->pending_endpoints.empty()) };
    return observation;
}

bool CompatibilityKernel::descriptor_backend_readable(std::uint32_t fd,
    std::uint64_t* read_generation, bool listening, std::uint32_t* available,
    const HostSocket** host_socket, const KqueueReadPath* path) const
{
    // Only kevent requests a byte count. It already sampled listener
    // shutdown and handled terminal accept backlogs before reaching here.
    auto& lookup = socket_lookups_[fd % socket_lookups_.size()];
    const auto defunct = [&] {
        if (listening && available)
            return false;
        const auto options = find_socket_entry(socket_options_, fd, lookup.options);
        return options != socket_options_.end() && options->second->defunct();
    };
    if (const auto pair = find_socket_entry(socket_pair_endpoints_, fd, lookup.pair);
        pair != socket_pair_endpoints_.end()) {
        const auto listener = listening ? find_descriptor(unix_listener_states_, fd)
                                        : unix_listener_states_.end();
        const bool terminal = defunct();
        if (terminal && !read_generation && !available)
            return true;
        const auto& observation = observe_pair_read(pair->second, terminal,
            listener == unix_listener_states_.end() ? nullptr : listener->second.get());
        if (read_generation)
            *read_generation = observation.receive_generation;
        if (available)
            *available = observation.bytes;
        return observation.readable;
    }
    // Internet sockets own their receive state. Resolve them before the
    // unrelated device tables and retain the socket for kevent copyout.
    if (const auto host = find_descriptor(host_sockets_, fd); host != host_sockets_.end()) {
        if (host_socket)
            *host_socket = host->second.get();
        return host->second->readable() || defunct();
    }
    if (const auto udp = find_descriptor(virtual_udp_sockets_, fd);
        udp != virtual_udp_sockets_.end())
        return udp->second->readable(read_generation) || defunct();
    if (!file_descriptors_.empty() && file_descriptors_.contains(fd))
        return true;
    if (const auto control = find_descriptor(kernel_control_endpoints_, fd);
        control != kernel_control_endpoints_.end()) {
        std::lock_guard lock { control->second->mutex };
        if (read_generation)
            *read_generation = control->second->read_generation;
        return control->second->pending_bytes() != 0;
    }
    const auto queue_readable = [&] {
        auto& kernel = *const_cast<CompatibilityKernel*>(this);
        const auto queue = find_descriptor(kernel.kqueues_, fd);
        if (queue == kernel.kqueues_.end() || queue->second.empty())
            return false;
        // A sole timer's next expiry identifies its readable edge. A delayed
        // parent probe may miss the quiet interval between two expirations.
        if (read_generation && queue->second.size() == 1U && queue->second.front().timer)
            *read_generation = queue->second.front().timer->deadline().value_or(0U);
        // The zero-capacity probe shares kevent's filter and EV_CLEAR rules. It
        // updates readiness observations without copying out or consuming events.
        // Skip back edges only. A sibling may still observe a distinct ready
        // knote on a shared child. The active path borrows the callers' frames.
        for (auto* active = path; active; active = active->parent)
            if (active->fd == fd)
                return false;
        return kernel.collect_ready_kevents(0, queue, 0, 0, darwin::kqueue::WireFormat::Legacy32,
            false, nullptr, nullptr, std::nullopt, nullptr, path) == 1U;
    };
    const auto descriptor = find_descriptor(virtual_descriptors_, fd);
    // Ordinary queues have a virtual descriptor. The private workqueue
    // and aliases without a device kind still reach the fallback below.
    if (descriptor != virtual_descriptors_.end() && descriptor->second == "kqueue")
        return queue_readable();
    if (descriptor != virtual_descriptors_.end() &&
        descriptor->second == CompassDevice::descriptor_kind) {
        return shared_state_->sensors && shared_state_->compass.pending_bytes(
            *shared_state_->sensors, shared_state_->clock.now()) != 0;
    }
    if (descriptor != virtual_descriptors_.end() &&
        descriptor->second == bsd::null_device::descriptor_kind)
        return false;
    if (!bpf_descriptors_.empty()) {
        if (bpf_descriptor_readable(fd, read_generation))
            return true;
        if (descriptor != virtual_descriptors_.end() && descriptor->second == darwin::bpf::descriptor_kind)
            return false;
    }
    if (descriptor != virtual_descriptors_.end() &&
        descriptor->second == "random") {
        // Entropy character devices always have bytes available. OpenSSL's
        // RAND_poll probes them with select(2) before issuing read(2).
        return true;
    }
    if (const auto event_stream = find_descriptor(wifi_driver_event_streams_, fd);
        event_stream != wifi_driver_event_streams_.end() &&
        event_stream->second) {
        std::lock_guard lock { shared_state_->socket_mutex };
        if (!event_stream->second->readable())
            return false;
        if (read_generation)
            *read_generation = event_stream->second->read_generation();
        return true;
    }
    if (descriptor != virtual_descriptors_.end() &&
        descriptor->second == bsd::baseband_device::descriptor_kind) {
        if (const auto endpoint = baseband_open_description(fd);
            endpoint && (endpoint->pending_receive_bytes() != 0 ||
                            endpoint->receive_eof())) {
            return true;
        }
    }
    if (descriptor != virtual_descriptors_.end() &&
        descriptor->second == bsd::offline_serial_device::descriptor_kind &&
        shared_state_->offline_serial->pending_bytes() != 0) {
        return true;
    }
    // Receive shutdown/error remains readable even after SO_ERROR is cleared.
    if (defunct())
        return true;
    if (listening && !unix_listener_states_.empty()) {
        if (const auto listener = unix_listener_states_.find(fd);
            listener != unix_listener_states_.end()) {
            std::lock_guard socket_lock { shared_state_->socket_mutex };
            if (!listener->second->pending_endpoints.empty()) {
                if (available)
                    *available = static_cast<std::uint32_t>(listener->second->pending_endpoints.size());
                return true;
            }
        }
    }
    if (const auto socket = find_descriptor(system_event_sockets_, fd);
        socket != system_event_sockets_.end()) {
        std::lock_guard lock { shared_state_->socket_mutex };
        if (socket->second->pending.empty())
            return false;
        if (read_generation)
            *read_generation = socket->second->read_generation;
        return true;
    }
    if (!route_socket_states_.empty() && route_message_available(fd))
        return true;
    return queue_readable();
}

bool CompatibilityKernel::descriptor_writable(std::uint32_t fd,
    const SocketPairEndpoint** pair, const HostSocket** host_socket) const
{
    if (!network_policy_descriptors_.empty() && network_policy_descriptors_.contains(fd))
        return false;
    if (const auto endpoint = find_socket_entry(socket_pair_endpoints_, fd,
            socket_lookups_[fd % socket_lookups_.size()].pair);
        endpoint != socket_pair_endpoints_.end()) {
        if (pair)
            *pair = &endpoint->second;
        return true;
    }
    const bool standard_output = fd == 1 || fd == 2;
    if (const auto host = find_descriptor(host_sockets_, fd); host != host_sockets_.end()) {
        if (host_socket)
            *host_socket = host->second.get();
        return standard_output || host->second->writable();
    }
    if (standard_output || (!file_descriptors_.empty() && file_descriptors_.contains(fd)))
        return true;
    if (const auto udp = find_descriptor(virtual_udp_sockets_, fd);
        udp != virtual_udp_sockets_.end()) {
        return udp->second->writable();
    }
    if (const auto control = find_descriptor(kernel_control_endpoints_, fd);
        control != kernel_control_endpoints_.end()) {
        std::lock_guard lock { control->second->mutex };
        return control->second->peer.has_value();
    }
    const auto descriptor = find_descriptor(virtual_descriptors_, fd);
    if (descriptor == virtual_descriptors_.end())
        return false;
    const auto& kind = descriptor->second;
    if (kind == bsd::baseband_device::descriptor_kind) {
        const auto endpoint = baseband_open_description(fd);
        return endpoint && endpoint->writable();
    }
    return kind == "route-socket" || kind == darwin::bpf::descriptor_kind ||
        kind == bsd::offline_serial_device::descriptor_kind;
}

std::chrono::steady_clock::time_point
CompatibilityKernel::descriptor_host_probe_deadline_locked(
    std::uint32_t fd, bool want_read, bool want_write) const
{
    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::time_point::max();
    if ((!want_read && !want_write) || (virtual_descriptors_.empty() && duplicated_descriptors_.empty()))
        return deadline;
    const bool indexed = poll_gate_.attached();
    bool periodic_scheduled = false;
    const auto periodic = [&] {
        if (!periodic_scheduled) {
            deadline = std::min(deadline, Clock::now() + std::chrono::milliseconds { 1 });
            periodic_scheduled = true;
        }
    };
    const auto probe_leaf = [&](std::uint32_t current, bool read) {
        const auto kind = find_descriptor(virtual_descriptors_, current);
        if (kind == virtual_descriptors_.end())
            return;
        if (read && kind->second == bsd::baseband_device::descriptor_kind) {
            // Alias traversal has already resolved the open description's fd.
            if (const auto endpoint = find_descriptor(baseband_open_descriptions_, current);
                endpoint != baseband_open_descriptions_.end() && endpoint->second)
                deadline = std::min(deadline, endpoint->second->next_receive_deadline());
        } else if (read && kind->second == CompassDevice::descriptor_kind) {
            const auto now = Clock::now();
            const auto delay = shared_state_->compass.next_sample_delay_ns(
                shared_state_->clock.now(), shared_state_->sensors.get());
            if (delay) {
                const auto ns = shared_state_->sensors ? *delay : 16'000'000U;
                deadline = std::min(deadline, now + std::chrono::nanoseconds { ns });
            }
        } else if (!indexed && kind->second == bsd::offline_serial_device::descriptor_kind) {
            periodic();
        }
    };

    // Walk each queue backwards once, keeping a cursor only for suspended
    // parents. Flat queues need neither cycle tracking nor a stack of leaves.
    struct Frame {
        std::uint32_t fd;
        bool read;
        std::span<const KeventRegistration> remaining;
    };
    struct Traversal {
        DescriptorPollVisited reads, writes;
        boost::container::small_vector<Frame, 8> parents;
    };
    std::optional<Traversal> traversal;
    Frame frame { fd, want_read, {} };
    auto duplicate = find_descriptor(duplicated_descriptors_, fd);
    if (duplicate == duplicated_descriptors_.end()) {
        // Only unindexed serial writes need a deadline. Follow aliases
        // first, since even write-only cycles retain a periodic wakeup.
        if ((!want_read && indexed) || cached_pair(socket_pair_endpoints_, socket_lookups_, fd))
            return deadline;
        const auto root = fd == darwin::kqueue::workqueue_descriptor
            ? workqueue_entry_locked() : find_descriptor(kqueues_, fd);
        if (root == kqueues_.end()) {
            probe_leaf(fd, want_read);
            return deadline;
        }
        if (!want_read)
            return deadline;
        frame.remaining = root->second;
    }
    for (;;) {
        std::uint32_t child;
        bool read;
        if (duplicate != duplicated_descriptors_.end()) {
            child = duplicate->second;
            read = frame.read;
            duplicate = duplicated_descriptors_.end();
        } else if (!frame.remaining.empty()) {
            const auto& event = frame.remaining.back();
            frame.remaining = frame.remaining.first(frame.remaining.size() - 1U);
            read = event.filter == darwin::kqueue::filter_read;
            if (!event.enabled || (!read && event.filter != darwin::kqueue::filter_write))
                continue;
            child = static_cast<std::uint32_t>(event.ident);
        } else {
            if (!traversal || traversal->parents.empty())
                return deadline;
            auto& visited = frame.read ? traversal->reads : traversal->writes;
            visited.find(frame.fd)->second = false;
            frame = traversal->parents.back();
            traversal->parents.pop_back();
            continue;
        }
        const auto alias = find_descriptor(duplicated_descriptors_, child);
        auto queue = kqueues_.end();
        if (alias == duplicated_descriptors_.end()) {
            if ((!read && indexed) || cached_pair(socket_pair_endpoints_, socket_lookups_, child))
                continue;
            queue = find_descriptor(kqueues_, child);
            if (queue == kqueues_.end()) {
                probe_leaf(child, read);
                continue;
            }
            if (!read)
                continue;
        }
        // Only active back edges require periodic polling. Completed nodes
        // already contributed their deadlines, separately for reads/writes.
        if (!traversal) {
            traversal.emplace();
            (want_read ? traversal->reads : traversal->writes).try_emplace(fd, true);
        }
        auto& visited = read ? traversal->reads : traversal->writes;
        const auto [entry, inserted] = visited.try_emplace(child, true);
        if (!inserted) {
            if (entry->second)
                periodic();
            continue;
        }
        traversal->parents.push_back(frame);
        frame = { child, read, {} };
        if (alias != duplicated_descriptors_.end())
            duplicate = alias;
        else
            frame.remaining = queue->second;
    }
}

bool CompatibilityKernel::descriptor_requires_host_poll(std::uint32_t fd) const
{
    // Most pending waits refer to leaf descriptors. Avoid allocating a cycle
    // guard for those immutable terminal cases; recursive traversal handles
    // dup chains and kqueues with active read/write knotes.
    if (duplicated_descriptors_.empty() || !duplicated_descriptors_.contains(fd)) {
        // In-memory UDP, BPF and Wi-Fi events publish the shared I/O
        // generation. Delayed Wi-Fi completions use the guest timer queue.
        if (const auto kind = find_descriptor(virtual_descriptors_, fd);
            kind != virtual_descriptors_.end() &&
            device_requires_host_poll(kind->second, poll_gate_.attached())) {
            return true;
        }
        const auto queue = find_descriptor(kqueues_, fd);
        if (queue == kqueues_.end())
            return false;
        DescriptorPollVisited visited;
        return any_descriptor_knote(queue->second,
            [&](std::uint32_t descriptor) {
                // Mark the root only when its first active descriptor is
                // reached, avoiding a separate scan of the same knote prefix.
                if (visited.empty())
                    visited.try_emplace(fd, true);
                return descriptor_requires_host_poll(descriptor, visited);
            });
    }
    DescriptorPollVisited visited;
    return descriptor_requires_host_poll(fd, visited);
}

bool CompatibilityKernel::descriptor_requires_host_poll(std::uint32_t fd,
    DescriptorPollVisited& visited) const
{
    const auto duplicate = find_descriptor(duplicated_descriptors_, fd);
    const auto queue = duplicate == duplicated_descriptors_.end()
        ? find_descriptor(kqueues_, fd) : kqueues_.end();
    if (duplicate == duplicated_descriptors_.end()) {
        if (const auto kind = find_descriptor(virtual_descriptors_, fd);
            kind != virtual_descriptors_.end() &&
            device_requires_host_poll(kind->second, poll_gate_.attached())) {
            return true;
        }
        if (queue == kqueues_.end())
            return false;
    }
    // An unfinished node is a cycle and conservatively needs host polling.
    // Memoize completed negative results so converging knotes are not cycles.
    const auto [entry, inserted] = visited.try_emplace(fd, true);
    if (!inserted)
        return entry->second;
    if (duplicate != duplicated_descriptors_.end()) {
        const auto requires_poll =
            descriptor_requires_host_poll(duplicate->second, visited);
        visited.find(fd)->second = requires_poll;
        return requires_poll;
    }
    if (any_descriptor_knote(queue->second,
            [&](std::uint32_t descriptor) {
                return descriptor_requires_host_poll(descriptor, visited);
            }))
        return true;
    visited.find(fd)->second = false;
    return false;
}

bool CompatibilityKernel::descriptor_valid(std::uint32_t fd) const
{
    return fd <= 2 || file_descriptors_.contains(fd) ||
           virtual_descriptors_.contains(fd) ||
           duplicated_descriptors_.contains(fd) ||
           descriptor_flags_.contains(fd) || bpf_descriptors_.contains(fd) ||
           virtual_udp_sockets_.contains(fd) ||
           kernel_control_endpoints_.contains(fd) ||
           socket_pair_endpoints_.contains(fd);
}

std::uint16_t CompatibilityKernel::descriptor_poll_revents(
    std::int32_t fd, std::uint16_t events) const
{
    // A negative pollfd is an explicitly ignored entry. It does not produce
    // POLLNVAL, matching Darwin's poll(2) ABI.
    if (fd < 0)
        return 0;
    const auto descriptor = static_cast<std::uint32_t>(fd);
    if (!descriptor_valid(descriptor))
        return darwin::poll::invalid;

    std::uint16_t revents = 0;
    if (const auto socket = find_descriptor(host_sockets_, descriptor); socket != host_sockets_.end()) {
        const auto ready = socket->second->readiness();
        if ((ready & SocketDisconnected) ||
            ((ready & SocketReadClosed) &&
                (events & (darwin::poll::in | darwin::poll::read_normal |
                    darwin::poll::read_band | darwin::poll::hangup))))
            revents |= darwin::poll::hangup;
        if (ready & SocketError) revents |= darwin::poll::error;
    }
    constexpr auto readable_events = static_cast<std::uint16_t>(
        darwin::poll::in | darwin::poll::read_normal | darwin::poll::read_band);
    constexpr auto writable_events = static_cast<std::uint16_t>(
        darwin::poll::out | darwin::poll::write_normal |
        darwin::poll::write_band);
    if ((events & readable_events) != 0 && descriptor_readable(descriptor))
        revents |= events & readable_events;
    if ((events & writable_events) != 0 && descriptor_writable(descriptor))
        revents |= events & writable_events;
    if (const auto kind = find_descriptor(virtual_descriptors_, descriptor);
        kind != virtual_descriptors_.end() &&
        kind->second == bsd::baseband_device::descriptor_kind) {
        if (const auto endpoint = baseband_open_description(descriptor)) {
            if (endpoint->receive_eof())
                revents |= darwin::poll::hangup;
            if (endpoint->transmit_sink_failed())
                revents |= darwin::poll::error;
        }
    }
    return revents;
}

bool CompatibilityKernel::kevent_mach_poll_required(std::uint32_t queue_fd,
    MachPollDependencies* dependencies) const
{
    // Flat JIT queues never need a cycle guard. Seed the root only when
    // traversal actually reaches another queue or an alias.
    std::optional<DescriptorPollVisited> visited;
    if (!poll_gate_.attached())
        visited.emplace();
    std::unique_lock mach_lock { shared_state_->mach_mutex, std::defer_lock };
    MachKeventSnapshot snapshot {};
    const auto required = [&](auto&& self, std::uint32_t fd, bool untracked) -> bool {
        const auto queue = find_descriptor(kqueues_, fd);
        const auto duplicate = queue == kqueues_.end()
            ? find_descriptor(duplicated_descriptors_, fd) : duplicated_descriptors_.end();
        if (queue == kqueues_.end()) {
            // Missing roots need a real delivery (EBADF). Ordinary child
            // descriptors have no Mach dependency unless they are aliases.
            if (fd == queue_fd && !poll_gate_.attached())
                return true;
            if (duplicate == duplicated_descriptors_.end())
                return fd == queue_fd;
        }
        // Retain conservative polling for cycles, while reusing completed
        // negative results when several descriptor paths reach the same queue.
        if (visited || fd != queue_fd || queue == kqueues_.end()) {
            if (!visited) {
                visited.emplace();
                if (fd != queue_fd)
                    visited->try_emplace(queue_fd, true);
            }
            const auto [entry, inserted] = visited->try_emplace(fd, true);
            if (!inserted)
                return entry->second;
        }
        if (queue == kqueues_.end()) {
            const auto result = self(self, duplicate->second, true);
            visited->find(fd)->second = result;
            return result;
        }
        for (const auto& registration : queue->second) {
            if (!registration.enabled)
                continue;
            // pending_io_deadline_locked covers timers below readable
            // queues. Keep the conservative probe on all other paths.
            if (untracked && registration.timer)
                return true;
            if (registration.filter == darwin::kqueue::filter_mach_port) {
                // A nested probe can short-circuit before these knotes.
                // Resolve consecutive misses under one IPC lock and borrow
                // the task's name table only for that batch.
                const bool current = mach_lock.owns_lock()
                    ? mach_kevent_observation_current_with_topology(registration, snapshot.topology)
                    : mach_kevent_observation_current(registration);
                if (!current) {
                    if (!poll_gate_.attached())
                        return true;
                    if (!mach_lock.owns_lock()) {
                        mach_lock.lock();
                        snapshot = mach_kevent_snapshot_locked();
                    }
                    if (probe_mach_kevent_locked(registration, nullptr, snapshot) ||
                        !registration.empty_mach_queue_generation)
                        return true;
                }
                if (dependencies)
                    dependencies->push_back({ registration.empty_mach_queue_object,
                        registration.empty_mach_queue_generation });
                continue;
            }
            if (registration.filter != darwin::kqueue::filter_read &&
                registration.filter != darwin::kqueue::filter_write)
                continue;
            const auto child = static_cast<std::uint32_t>(registration.ident);
            if (child != queue_fd && kqueues_.size() == 1 && duplicated_descriptors_.empty())
                continue;
            if (mach_lock.owns_lock())
                mach_lock.unlock();
            if (child == queue_fd || self(self, child,
                    untracked || registration.filter != darwin::kqueue::filter_read ||
                        registration.deferred_delete ||
                        (registration.flags & darwin::kqueue::event_clear) != 0U))
                return true;
        }
        if (visited)
            visited->find(fd)->second = false;
        return false;
    };
    // Leaf descriptors retain their I/O-generation and host-probe wakeups;
    // only actual Mach dependencies need a walk for unrelated IPC activity.
    return required(required, queue_fd, false);
}

std::optional<std::uint32_t> CompatibilityKernel::ready_mach_kevent_name(
    const KeventRegistration& registration, MachMessageQos* message_qos) const
{
    // Check the previously resolved object before taking the IPC lock. Rights
    // and port-set topology changes invalidate the corresponding observation.
    if (mach_kevent_observation_current(registration))
        return std::nullopt;

    std::lock_guard mach_lock { shared_state_->mach_mutex };
    return probe_mach_kevent_locked(registration, message_qos, mach_kevent_snapshot_locked());
}

namespace {
    // Probes need only the object and rights. Keep the larger NameEntry (and
    // its user-reference array) out of the queue and port-set lookup path.
    bool resolve_mach_binding(const KeventRegistration& registration, std::uint32_t pid,
        const xnu::ipc::MachNamespaceTable::TaskLookup& names)
    {
        const auto generation = names.generation();
        if (registration.resolved_mach_pid != pid ||
            registration.resolved_mach_space_generation != generation) {
            const auto* entry = names.lookup_ptr(static_cast<std::uint32_t>(registration.ident));
            registration.resolved_mach_pid = pid;
            registration.resolved_mach_space_generation = generation;
            registration.resolved_mach_object = entry ? entry->object : 0;
            registration.resolved_mach_type = entry ? entry->type : 0;
        }
        return registration.resolved_mach_object != 0;
    }
} // namespace

std::optional<xnu::ipc::NameEntry> CompatibilityKernel::resolve_mach_kevent_locked(
    const KeventRegistration& registration, const MachKeventSnapshot& snapshot) const
{
    if (!resolve_mach_binding(registration, process_.pid, snapshot.names))
        return std::nullopt;
    return xnu::ipc::NameEntry { registration.resolved_mach_object, registration.resolved_mach_type };
}

std::optional<std::uint32_t> CompatibilityKernel::probe_mach_kevent_locked(
    const KeventRegistration& registration, MachMessageQos* message_qos,
    const MachKeventSnapshot& snapshot) const
{
    using xnu::ipc::Right;
    registration.empty_mach_queue_generation = 0;
    const auto name = static_cast<std::uint32_t>(registration.ident);
    if (!resolve_mach_binding(registration, process_.pid, snapshot.names))
        return std::nullopt;
    const auto object = registration.resolved_mach_object;
    const auto type = registration.resolved_mach_type;

    const auto remember_empty = [&]() -> std::optional<std::uint32_t> {
        // Namespace resolution and the negative observation share mach_mutex
        // with producers. Copying registrations across tasks must re-resolve
        // task-local names before this cache can be used.
        registration.empty_mach_queue_object = object;
        registration.empty_mach_queue_pid = process_.pid;
        registration.empty_mach_queue_generation =
            shared_state_->mach_queue_generation.snapshot_with_topology(
                object, snapshot.topology);
        return std::nullopt;
    };
    const auto queue_has_message = [&](std::uint32_t member) {
        const auto queue = shared_state_->mach_queues.find(member);
        if (queue == shared_state_->mach_queues.end() || queue->second.empty())
            return false;
        if (message_qos)
            *message_qos = queue->second.front().qos;
        return true;
    };
    if ((type & xnu::ipc::type_mask(Right::PortSet)) != 0U) {
        // XNU ipc_mqueue_set_peek walks preposts, not the full membership.
        // Reuse the ready-member order maintained for Mach receive.
        const auto preposts =
            shared_state_->mach_port_set_preposts.find(object);
        if (preposts == shared_state_->mach_port_set_preposts.end() ||
            preposts->second.empty()) {
            return remember_empty();
        }
        for (const auto member_object : preposts->second) {
            if (!queue_has_message(member_object))
                continue;
            if (const auto member_name = snapshot.names.name_for(member_object)) {
                return member_name;
            }
        }
        return remember_empty();
    }
    if ((type & xnu::ipc::type_mask(Right::Receive)) != 0U && queue_has_message(object)) {
        return name;
    }
    return remember_empty();
}

std::optional<std::uint32_t> CompatibilityKernel::socket_pending_byte_count(
    std::uint32_t fd, std::uint32_t& darwin_error) const
{
    darwin_error = 0;
    if (const auto socket = system_event_sockets_.find(fd);
        socket != system_event_sockets_.end()) {
        std::lock_guard lock { shared_state_->socket_mutex };
        return socket->second->pending_bytes;
    }
    if (const auto descriptor = virtual_descriptors_.find(fd);
        descriptor != virtual_descriptors_.end() &&
        descriptor->second == CompassDevice::descriptor_kind) {
        return shared_state_->sensors ? static_cast<std::uint32_t>(
            shared_state_->compass.pending_bytes(*shared_state_->sensors,
                shared_state_->clock.now())) : 0U;
    }
    if (const auto event_stream = wifi_driver_event_streams_.find(fd);
        event_stream != wifi_driver_event_streams_.end() &&
        event_stream->second) {
        std::lock_guard lock { shared_state_->socket_mutex };
        return event_stream->second->pending_byte_count();
    }
    if (const auto host = host_sockets_.find(fd); host != host_sockets_.end()) {
        const auto pending = host->second->pending_bytes();
        if (pending.status == HostSocketStatus::Error) {
            darwin_error = pending.darwin_error;
            return std::nullopt;
        }
        return static_cast<std::uint32_t>(std::min<std::size_t>(
            pending.transferred, std::numeric_limits<std::uint32_t>::max()));
    }
    if (const auto udp = virtual_udp_sockets_.find(fd);
        udp != virtual_udp_sockets_.end()) {
        return static_cast<std::uint32_t>(
            std::min<std::size_t>(udp->second->pending_bytes(),
                std::numeric_limits<std::uint32_t>::max()));
    }
    if (const auto descriptor = virtual_descriptors_.find(fd);
        descriptor != virtual_descriptors_.end() &&
        descriptor->second == bsd::baseband_device::descriptor_kind) {
        const auto endpoint = baseband_open_description(fd);
        return static_cast<std::uint32_t>(std::min<std::size_t>(
            endpoint ? endpoint->pending_receive_bytes() : 0U,
            std::numeric_limits<std::uint32_t>::max()));
    }
    if (const auto descriptor = virtual_descriptors_.find(fd);
        descriptor != virtual_descriptors_.end() &&
        descriptor->second == bsd::offline_serial_device::descriptor_kind) {
        return static_cast<std::uint32_t>(
            std::min<std::size_t>(shared_state_->offline_serial->pending_bytes(),
                std::numeric_limits<std::uint32_t>::max()));
    }
    if (const auto endpoint = socket_pair_endpoints_.find(fd);
        endpoint != socket_pair_endpoints_.end()) {
        std::lock_guard socket_lock { shared_state_->socket_mutex };
        return static_cast<std::uint32_t>(std::min<std::size_t>(
            endpoint->second.receive_queue().bytes.size(),
            std::numeric_limits<std::uint32_t>::max()));
    }
    if (const auto control = kernel_control_endpoints_.find(fd);
        control != kernel_control_endpoints_.end()) {
        std::lock_guard lock { control->second->mutex };
        return control->second->pending_bytes();
    }
    if (const auto descriptor = virtual_descriptors_.find(fd);
        descriptor != virtual_descriptors_.end() &&
        (descriptor->second.starts_with("unix-") ||
            descriptor->second.starts_with("inet") ||
            descriptor->second == "socketpair")) {
        return 0;
    }
    darwin_error = 25; // ENOTTY
    return std::nullopt;
}

std::shared_ptr<bsd::baseband_device::OpenDescription>
CompatibilityKernel::baseband_open_description(std::uint32_t fd) const
{
    for (unsigned depth = 0; depth < 256U; ++depth) {
        if (const auto description = baseband_open_descriptions_.find(fd);
            description != baseband_open_descriptions_.end()) {
            return description->second;
        }
        const auto duplicate = duplicated_descriptors_.find(fd);
        if (duplicate == duplicated_descriptors_.end())
            break;
        fd = duplicate->second;
    }
    return { };
}

std::optional<std::uint32_t> CompatibilityKernel::collect_ready_kevents(
    std::size_t processor, KqueueTable::iterator queue, std::uint32_t event_address,
    std::uint32_t event_count, darwin::kqueue::WireFormat format,
    bool waking_blocked_receiver, WorkqueueQosProbe* qos_probe,
    KeventDataBuffer* data_buffer,
    std::optional<std::uint32_t> required_qos_bucket,
    std::optional<std::uint64_t>* guest_time, const KqueueReadPath* parent)
{
    if (queue == kqueues_.end())
        return std::nullopt;
    if (queue->second.empty())
        return 0U;
    const auto queue_fd = queue->first;
    std::optional<std::uint64_t> local_time;
    auto& sampled_guest_time = guest_time ? *guest_time : local_time;
    const auto now = [&] {
        if (!sampled_guest_time)
            sampled_guest_time = shared_state_->clock.now();
        return *sampled_guest_time;
    };
    // Cache only complete negative scans of ordinary queues. Descriptor
    // backends, EV_CLEAR resets and workqueue QoS need their own live probes.
    auto& empty = empty_kqueues_[queue_fd % empty_kqueues_.size()];
    bool cacheable = queue_fd != darwin::kqueue::workqueue_descriptor && !qos_probe && !required_qos_bucket;
    EmptyKqueue observed;
    if (cacheable) {
        observed.entries = queue->second.data();
        observed.count = queue->second.size();
        observed.generation = queue_deadline_generation_;
        observed.mach = shared_state_->mach_queue_generation_snapshot();
        observed.process = shared_state_->io_generations->process.load(std::memory_order_acquire);
        if (empty.generation == observed.generation && empty.entries == observed.entries &&
            empty.count == observed.count && empty.mach == observed.mach && empty.process == observed.process &&
            (!empty.timer || now() < *empty.timer))
            return 0U;
        empty.generation = 0;
    }
    bool mutated = false;
    const auto mark_workqueue_mutated = [&] {
        if (!mutated && queue_fd == darwin::kqueue::workqueue_descriptor) {
            mutated = true;
            ++workqueue_observation_generation_;
            workqueue_mach_poll_cache_.reset();
        }
    };
    const KeventWireFormat wire { format };
    std::uint32_t written = 0;
    std::size_t port_index = 0, candidate_index = 0;
    std::unique_lock mach_lock { shared_state_->mach_mutex, std::defer_lock };
    MachKeventSnapshot snapshot {};
    const auto probe = [&](const KeventRegistration& knote, MachMessageQos* qos) -> std::optional<std::uint32_t> {
        // The request sampled all Mach sources before selecting QoS buckets.
        // Only reuse that observation for its zero-capacity readiness check.
        if ((!event_count && qos_probe && qos_probe->mach_sources_empty) ||
            (mach_lock.owns_lock()
                ? mach_kevent_observation_current_with_topology(knote, snapshot.topology)
                : mach_kevent_observation_current(knote)))
            return std::nullopt;
        if (!mach_lock.owns_lock()) {
            mach_lock.lock();
            snapshot = mach_kevent_snapshot_locked();
        }
        return probe_mach_kevent_locked(knote, qos, snapshot);
    };
    const bool has_fsevents_or_necp = !fsevent_descriptors_.empty() || !network_policy_descriptors_.empty();
    const bool has_listeners = !listening_sockets_.empty() || !isolated_stream_sockets_.empty();
    const bool indexed_probe = qos_probe && qos_probe->indexed;
    const bool inspect_qos = qos_probe || required_qos_bucket;
    const bool workqueue_qos = queue_fd == darwin::kqueue::workqueue_descriptor && inspect_qos;
    for (auto registration = queue->second.begin();
        registration != queue->second.end();) {
        if (indexed_probe) {
            assert(!event_count);
            if (candidate_index == qos_probe->candidates.size())
                break;
            registration = queue->second.begin() +
                static_cast<std::ptrdiff_t>(qos_probe->candidates[candidate_index++]);
        }
        if (cacheable && (registration->clear_delivered || registration->deferred_delete))
            cacheable = false;
        // Skip inactive knotes without breaking a batch of Mach probes.
        // Indexed requests already applied these tests to their I/O sample.
        // Drains and deferred deletes still need the selected bucket.
        if (!indexed_probe && !registration->clear_delivered && !registration->deferred_delete &&
            (!registration->enabled ||
                (registration->filter == darwin::kqueue::filter_user && !registration->user_triggered) ||
                (registration->filter == darwin::kqueue::filter_signal && registration->data <= 0) ||
                registration->filter == darwin::kqueue::filter_filesystem ||
                registration->filter == darwin::kqueue::filter_vm ||
                (registration->filter == darwin::kqueue::filter_process && registration->inactive_process_generation &&
                    registration->inactive_process_generation ==
                        shared_state_->io_generations->process.load(std::memory_order_acquire)))) {
            ++registration;
            continue;
        }
        if (mach_lock.owns_lock() && (registration->filter != darwin::kqueue::filter_mach_port ||
                registration->deferred_delete))
            mach_lock.unlock();
        MachMessageQos message_qos;
        std::optional<std::uint32_t> ready_mach_name;
        const bool ordinary_mach = !inspect_qos &&
            registration->filter == darwin::kqueue::filter_mach_port &&
            registration->enabled && !registration->deferred_delete;
        if (ordinary_mach) {
            ready_mach_name = probe(*registration, nullptr);
            if (ready_mach_name && !event_count)
                return 1U;
            if (!ready_mach_name && !registration->clear_delivered) {
                cacheable &= registration->empty_mach_queue_generation != 0;
                ++registration;
                continue;
            }
        }
        // Indexed requests already resolved ordinary Mach names as well as
        // receiving knotes. Reuse either positive only for this capacity-zero
        // pass. The actual upcall must still recheck the live queue.
        const auto qos_readiness = workqueue_qos && registration->enabled &&
            !registration->deferred_delete &&
            registration->filter == darwin::kqueue::filter_mach_port &&
            (indexed_probe || (registration->filter_flags & darwin::mach_message::option_receive) != 0U);
        if (qos_readiness) {
            if (qos_probe && port_index < qos_probe->ports.size() &&
                qos_probe->ports[port_index].index ==
                    static_cast<std::size_t>(registration - queue->second.begin())) {
                const auto& port = qos_probe->ports[port_index++];
                ready_mach_name = port.name;
                message_qos = port.qos;
            } else {
                ready_mach_name = probe(*registration, &message_qos);
                if (!ready_mach_name && !registration->clear_delivered) {
                    ++registration;
                    continue;
                }
            }
        }
        const auto bucket = inspect_qos
            ? (ready_mach_name
                ? workqueue_kevent_qos(*registration, message_qos).bucket
                : darwin::kqueue::workqueue_qos_bucket(registration->qos))
            : 0U;
        if (required_qos_bucket && bucket != *required_qos_bucket) {
            ++registration;
            continue;
        }
        std::optional<std::size_t> qos_rank;
        if (qos_probe) {
            qos_rank = qos_probe->candidate_rank(bucket);
            if (!qos_rank) {
                ++registration;
                continue;
            }
            // The request supplies positive receive snapshots and only
            // triggered user/signal candidates (except drains/deletes).
            // Their delivery metadata is immaterial to a readiness probe.
            if (indexed_probe && (ready_mach_name ||
                    (!registration->clear_delivered && !registration->deferred_delete &&
                        (registration->filter == darwin::kqueue::filter_user ||
                            registration->filter == darwin::kqueue::filter_signal)))) {
                if (qos_probe->record_ready(*qos_rank))
                    return 1U;
                ++registration;
                continue;
            }
        }
        if (registration->deferred_delete && registration->enabled) {
            if (event_count == 0U) {
                if (!qos_probe || qos_probe->record_ready(*qos_rank))
                    return 1U;
                ++registration;
                continue;
            }
            if (written == event_count) {
                ++registration;
                continue;
            }
            const KeventValue deletion {
                registration->ident, registration->filter,
                static_cast<std::uint16_t>(darwin::kqueue::event_delete |
                    darwin::kqueue::event_dispatch |
                    darwin::kqueue::event_udata_specific |
                    darwin::kqueue::event_one_shot),
                0U, 0, registration->user_data,
                { }, registration->qos,
            };
            if (!wire.write(memory_, event_address + written * wire.size(),
                    deletion))
                return std::nullopt;
            ++written;
            if (poll_gate_.attached())
                note_local_io_event_transition_locked(true);
            mark_workqueue_mutated();
            ++host_poll_descriptor_generation_;
            registration = queue->second.erase(registration);
            continue;
        }
        // Match the disabled-knote readiness rule before querying ports,
        // processes or vnode watches. Preserve the not-ready edge reset.
        if (!registration->enabled) {
            if (registration->clear_delivered) {
                mark_workqueue_mutated();
                registration->clear_delivered = false;
            }
            ++registration;
            continue;
        }
        const auto filter = registration->filter;
        const auto descriptor = static_cast<std::uint32_t>(registration->ident);
        const bool reading = filter == darwin::kqueue::filter_read;
        const bool timer = filter == darwin::kqueue::filter_timer;
        // Only timer knotes carry a deadline. Avoid touching the far end of
        // every registration on descriptor and Mach readiness scans.
        if (timer) {
            const auto deadline = registration->timer ? registration->timer->deadline() : std::nullopt;
            if (!deadline || now() < *deadline) {
                if (cacheable && deadline && (!observed.timer || *deadline < *observed.timer))
                    observed.timer = deadline;
                if (registration->clear_delivered) {
                    mark_workqueue_mutated();
                    registration->clear_delivered = false;
                }
                ++registration;
                continue;
            }
            // Only copyout consumes an expiration. EV_CLEAR never suppresses it.
            if (!event_count) {
                if (!qos_probe || qos_probe->record_ready(*qos_rank))
                    return 1U;
                ++registration;
                continue;
            }
        }
        // Inactive user/signal knotes and future timers continued above.
        // The process epoch covers the remaining retained process filters.
        if (filter != darwin::kqueue::filter_process)
            cacheable = false;

        // Only retained sources need the full state (including the process
        // generations acknowledged after copyout). Descriptor backends return
        // the EV_CLEAR generation and byte count from the same observation.
        std::optional<KeventSourceState> source;
        std::uint64_t generation = 0;
        std::uint32_t available = 1U;
        const SocketPairEndpoint* write_pair = nullptr;
        const HostSocket* socket = nullptr;
        bool listening = false;
        bool ready = timer;
        if (filter == darwin::kqueue::filter_mach_port) {
            if (!ordinary_mach && !qos_readiness)
                ready_mach_name = probe(*registration, nullptr);
            if (ready_mach_name) {
                if (!event_count) {
                    if (!qos_probe || qos_probe->record_ready(*qos_rank))
                        return 1U;
                    ++registration;
                    continue;
                }
                if (mach_lock.owns_lock())
                    mach_lock.unlock();
                available = *ready_mach_name;
                ready = true;
            }
        } else if (reading && descriptor != queue_fd) {
            listening = has_listeners && socket_listening(descriptor);
            if (listening && socket_defunct(descriptor)) {
                // Terminal listeners report only preserved connections.
                available = 0;
                if (const auto host = find_descriptor(host_sockets_, descriptor);
                    host != host_sockets_.end()) {
                    available = static_cast<std::uint32_t>(host->second->preserved_accept_count());
                } else if (const auto listener = find_descriptor(unix_listener_states_, descriptor);
                    listener != unix_listener_states_.end()) {
                    std::lock_guard socket_lock { shared_state_->socket_mutex };
                    available = static_cast<std::uint32_t>(listener->second->pending_endpoints.size());
                }
                ready = available != 0;
            } else {
                if (has_fsevents_or_necp && !cached_pair(socket_pair_endpoints_, socket_lookups_, descriptor))
                    source = kevent_source_state(*registration, sampled_guest_time);
                if (!source) {
                    const KqueueReadPath path { queue_fd, parent };
                    ready = descriptor_backend_readable(descriptor, &generation,
                        listening, &available, &socket, &path);
                }
            }
        } else if (filter == darwin::kqueue::filter_write) {
            ready = descriptor_writable(descriptor, &write_pair, &socket);
        } else if (!timer && !reading) {
            source = kevent_source_state(*registration, sampled_guest_time);
        }
        if (source) {
            ready = source->ready;
            generation = source->generation;
            available = source->available;
        }
        if (!ready) {
            // EVFILT_SOCK reports only new hints. Reading SO_ERROR can
            // clear an error while the delivered socket state persists.
            const bool retained_socket_state =
                registration->filter == darwin::kqueue::filter_socket && generation != 0;
            if (registration->clear_delivered && !retained_socket_state) {
                if (reading && find_descriptor(kqueues_, descriptor) != kqueues_.end()) {
                    // The last scan may have omitted this suppressed edge.
                    note_timer_deadline_transition();
                    note_local_io_event_transition_locked(true);
                }
                mark_workqueue_mutated();
                registration->clear_delivered = false;
            }
            ++registration;
            continue;
        }
        const auto clears_after_delivery =
            (registration->flags & darwin::kqueue::event_clear) != 0U;
        // Keep scanning after copyout fills: negative levels rearm EV_CLEAR
        // and a suppressed child queue still affects timer wakeups. Socket
        // metadata cannot affect either decision once the buffer is full.
        if (event_count && written == event_count && (!reading || socket ||
                !clears_after_delivery || !registration->clear_delivered)) {
            ++registration;
            continue;
        }
        if (!event_count && !(clears_after_delivery && registration->clear_delivered)) {
            if (!qos_probe || qos_probe->record_ready(*qos_rank))
                return 1U;
            ++registration;
            continue;
        }
        if (write_pair)
            available = observe_pair_read(*write_pair).bytes;
        auto result_flags = source ? source->result_flags : std::uint16_t {};
        if (socket) {
            if (!reading && event_count)
                listening = has_listeners && socket_listening(descriptor);
            // A zero-capacity EV_CLEAR comparison needs FIONREAD for a
            // host read, but never the extra locked EOF/error snapshot.
            if (event_count && !listening) {
                const auto events = socket->readiness();
                if ((events & (SocketDisconnected | SocketError)) || (reading && (events & SocketReadClosed)))
                    result_flags |= darwin::kqueue::event_end_of_file;
            }
            if (reading && !listening)
                available = static_cast<std::uint32_t>(socket->pending_bytes().transferred);
        }
        // Process readiness is already edge-consumed by its observed
        // generations. Comparing only `data` can collapse distinct process
        // events (for example NOTE_EXEC data=1 followed by signal-1 exit).
        // EVFILT_MACHPORT's readiness probe does not consume the message. XNU
        // keeps its wait-queue-backed knote active while any member queue is
        // nonempty, even with EV_CLEAR; the client drains messages separately
        // through mach_msg. Re-evaluate it on every kevent call so a busy port
        // set cannot strand messages behind the first reported member.
        if (clears_after_delivery &&
            registration->filter != darwin::kqueue::filter_process &&
            registration->filter != darwin::kqueue::filter_timer &&
            registration->filter != darwin::kqueue::filter_vnode &&
            registration->filter != darwin::kqueue::filter_mach_port &&
            registration->clear_delivered &&
            registration->clear_source_generation == generation &&
            registration->clear_available == available) {
            if (reading && find_descriptor(kqueues_, descriptor) != kqueues_.end())
                suppressed_kqueue_read_ = true;
            ++registration;
            continue;
        }
        // A zero-capacity query probes workqueue readiness without consuming
        // the knote. The event is copied out when the kernel starts a worker.
        if (event_count == 0U) {
            if (!qos_probe || qos_probe->record_ready(*qos_rank))
                return 1U;
            ++registration;
            continue;
        }
        if (written == event_count) {
            ++registration;
            continue;
        }
        result_flags |= static_cast<std::uint16_t>(registration->flags &
            (darwin::kqueue::event_add | darwin::kqueue::event_enable |
                darwin::kqueue::event_clear |
                darwin::kqueue::event_dispatch |
                darwin::kqueue::event_one_shot |
                darwin::kqueue::event_udata_specific));
        auto filter_flags = source ? source->filter_flags : 0U;
        const auto event = event_address + written * wire.size();
        auto extension = registration->extension;
        auto data = registration->filter == darwin::kqueue::filter_user
            ? registration->data : static_cast<std::int64_t>(available);
        if (timer) {
            data = registration->timer->expirations(*sampled_guest_time);
            extension[0] = 0;
        }
        if (format != darwin::kqueue::WireFormat::Legacy32 && registration->filter == darwin::kqueue::filter_mach_port &&
            (registration->filter_flags & darwin::mach_message::option_receive) != 0U) {
            const auto process_buffer_requested = data_buffer &&
                registration->extension[1] == 0U;
            if (process_buffer_requested && data_buffer->remaining <
                    darwin::mig_wire::header_remote_port_offset) {
                ++registration;
                continue;
            }
            const auto use_process_buffer = process_buffer_requested;
            const auto received = receive_kevent_mach_message(
                *registration, processor, waking_blocked_receiver,
                use_process_buffer ? data_buffer->address : 0U,
                use_process_buffer ? data_buffer->remaining : 0U);
            if (!received) {
                ++registration;
                continue;
            }
            filter_flags = received->status;
            if (received->status == 0U) {
                data = 0;
                extension[1] = received->copied_size;
            } else {
                extension[1] = received->message_size;
            }
            if (use_process_buffer &&
                (received->status == 0U || received->status ==
                    darwin::mach_message::receive_too_large)) {
                // MACH_RCV_LARGE writes a size-only identity header into the
                // process buffer. libdispatch still needs its address in the
                // kevent to retry the oversized message on the named port.
                extension[0] = data_buffer->address;
                const auto bytes = received->status == 0U
                    ? received->copied_size
                    : darwin::mig_wire::header_remote_port_offset;
                const auto consumed = std::min(
                    (bytes + 15U) & ~15U, data_buffer->remaining);
                data_buffer->address += consumed;
                data_buffer->remaining -= consumed;
            }
        }
        if (!wire.write(memory_, event, KeventValue { registration->ident,
                registration->filter, result_flags, filter_flags, data,
                registration->user_data, extension, registration->qos }))
            return std::nullopt;
        if (queue_fd == darwin::kqueue::workqueue_descriptor &&
            shared_state_->pthread_contract.priority_encoding !=
                PthreadPriorityEncoding::QueueIndex &&
            required_qos_bucket && *required_qos_bucket != 0U &&
            *required_qos_bucket != darwin::kqueue::event_manager_qos_flag &&
            registration->filter == darwin::kqueue::filter_mach_port &&
            (registration->filter_flags &
                darwin::mach_message::option_receive) != 0U &&
            registration->workqueue_servicer != processor) {
            mark_workqueue_mutated();
            registration->workqueue_servicer = static_cast<std::uint32_t>(processor);
        }
        ++written;
        if (timer) {
            registration->timer->consume(*sampled_guest_time);
            if (queue_fd == darwin::kqueue::workqueue_descriptor)
                note_workqueue_kevent_transition();
            else {
                // A readable child can supply the workqueue's earliest timer.
                workqueue_timer_snapshot_.reset();
                note_queue_deadline_transition();
                // Only a previously suppressed EV_CLEAR parent needs to
                // observe a drain. A still-active parent will rearm this bit.
                if (suppressed_kqueue_read_) {
                    suppressed_kqueue_read_ = false;
                    note_local_io_event_transition_locked(true);
                }
            }
        }
        if (clears_after_delivery) {
            mark_workqueue_mutated();
            registration->clear_delivered = true;
            registration->clear_available = available;
            registration->clear_source_generation = generation;
            if (registration->filter == darwin::kqueue::filter_user)
                registration->user_triggered = false;
            if (poll_gate_.attached() && registration->filter == darwin::kqueue::filter_signal)
                registration->data = 0;
            if (registration->vnode_watch)
                registration->vnode_watch->acknowledge(filter_flags);
        }
        const auto one_shot_delivery =
            (result_flags & darwin::kqueue::event_one_shot) != 0U;
        const auto dispatch2 =
            (registration->flags & (darwin::kqueue::event_dispatch |
                darwin::kqueue::event_udata_specific)) ==
                (darwin::kqueue::event_dispatch |
                    darwin::kqueue::event_udata_specific);
        if (poll_gate_.attached() && (one_shot_delivery ||
                (registration->flags & darwin::kqueue::event_dispatch) != 0U))
            note_local_io_event_transition_locked(true);
        if (one_shot_delivery || (registration->flags & darwin::kqueue::event_dispatch)) {
            ++host_poll_descriptor_generation_;
            mark_workqueue_mutated();
        }
        if (one_shot_delivery && !dispatch2) {
            registration = queue->second.erase(registration);
        } else {
            if ((registration->flags & darwin::kqueue::event_dispatch) != 0U)
                registration->enabled = false;
            if (one_shot_delivery)
                registration->deferred_delete = true;
            if (registration->filter == darwin::kqueue::filter_process) {
                // A later process edge can arrive after readiness was
                // evaluated but before the event has been copied out. Only
                // acknowledge generations represented by this delivery, and
                // use the values captured by that evaluation. Re-reading and
                // copying every current generation here can consume an edge
                // that was never returned to the guest.
                if ((filter_flags & darwin::kqueue::process_note_exec) != 0U) {
                    mark_workqueue_mutated();
                    registration->process_exec_generation =
                        source->process_exec_generation;
                }
                if ((filter_flags & darwin::kqueue::process_note_exit) != 0U) {
                    mark_workqueue_mutated();
                    registration->process_exit_generation =
                        source->process_exit_generation;
                }
            }
            ++registration;
        }
    }
    if (cacheable && !written)
        empty = observed;
    return qos_probe && qos_probe->selected_bucket() ? 1U : written;
}

void CompatibilityKernel::detach_kevents_for_descriptor(std::uint32_t fd)
{
    for (auto& [queue_fd, registrations] : kqueues_) {
        (void)queue_fd;
        std::erase_if(registrations, [fd](const auto& registration) {
            return registration.ident == fd &&
                   (registration.filter == darwin::kqueue::filter_read ||
                       registration.filter == darwin::kqueue::filter_write ||
                       registration.filter == darwin::kqueue::filter_socket ||
                       registration.filter == darwin::kqueue::filter_vnode);
        });
    }
}

} // namespace ilemu
