// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Dispatch guest socket creation, connection and network I/O
// syscalls.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/kern/uipc_syscalls.c

#include "kernel/kernel.hpp"

#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_kernel_control_abi.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "network/darwin_network_abi.hpp"
#include "kernel/darwin_resource_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "kernel/kernel_network.hpp"
#include <kernel/local_socket_control.hpp>
#include <kernel/virtual_udp_error.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "support.hpp"

namespace ilemu {
namespace {

    std::optional<std::string> read_unix_socket_path(
        const AddressSpace& memory, std::uint32_t address, std::uint32_t size)
    {
        // SUN_LEN excludes the terminating NUL. Full sockaddr_un buffers may
        // include it, so accept either representation within the supplied size.
        const auto bytes = memory.read_bytes(address, size);
        if (!bytes)
            return std::nullopt;
        const auto end = std::find(bytes->begin(), bytes->end(), std::byte { 0 });
        std::string path;
        path.reserve(static_cast<std::size_t>(end - bytes->begin()));
        std::transform(bytes->begin(), end, std::back_inserter(path),
            [](std::byte value) { return std::to_integer<char>(value); });
        return path;
    }

} // namespace

void CompatibilityKernel::dispatch_bsd_socket(Cpu& cpu, std::uint32_t number)
{
    const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
    auto& registers = cpu.registers();
    switch (number) {
    case 27: { // recvmsg
        GuestReceiveMessage message;
        if (const auto error =
                message.import(memory_, registers[1], registers[2],
                    shared_state_->darwin_version, bsd_support::maximum_io)) {
            bsd_error(cpu, error);
            return;
        }
        auto fd = registers[0];
        if (const auto duplicate = duplicated_descriptors_.find(fd);
            duplicate != duplicated_descriptors_.end()) {
            fd = duplicate->second;
        }
        if (receive_socket_message(cpu, fd, message))
            return;
        if ((registers[2] & darwin::socket::message_dont_wait) != 0 ||
            (file_status_flags_[fd] & darwin::open_flag::non_block) != 0) {
            bsd_error(cpu, bsd_support::would_block);
            return;
        }
        record_bsd_sleep();
        pending_recvmsgs_[cpu.processor_id()] =
            PendingRecvmsg { fd, std::move(message), cpu.processor_id() };
        process_.waiting_for_events = true;
        cpu.halt(Dynarmic::HaltReason::UserDefined5);
        return;
    }
    case 28: { // sendmsg
        auto fd = registers[0];
        if (const auto duplicate = duplicated_descriptors_.find(fd);
            duplicate != duplicated_descriptors_.end()) {
            fd = duplicate->second;
        }
        if (send_socket_message(cpu, fd, registers[1], registers[2]))
            return;
        const auto endpoint = socket_pair_endpoints_.find(fd);
        if (endpoint == socket_pair_endpoints_.end()) {
            bsd_error(cpu, virtual_descriptors_.contains(fd)
                               ? 57U
                               : bsd_support::bad_file_descriptor); // ENOTCONN
            return;
        }
        if (!endpoint->second.local_write_open() ||
            !endpoint->second.peer_read_open()) {
            bsd_socket_write_error(cpu, fd, darwin::error::broken_pipe);
            return;
        }
        const auto message = registers[1];
        if (!memory_.accessible(message, darwin::socket::arm32_message::size,
                MemoryPermission::Read)) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        const auto iov_address = memory_.read32(message + 8);
        const auto iov_count = memory_.read32(message + 12);
        if (!iov_address || !iov_count) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        if (*iov_count > darwin::io::maximum_vector_count) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        const auto iovec_bytes = static_cast<std::size_t>(*iov_count) *
                                 darwin::socket::arm32_iovec::size;
        if (*iov_count != 0 &&
            (*iov_address == 0 || !memory_.accessible(*iov_address, iovec_bytes,
                                      MemoryPermission::Read))) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        const auto control_address = memory_.read32(
            message + darwin::socket::arm32_message::control_offset);
        const auto control_size_value = memory_.read32(
            message + darwin::socket::arm32_message::control_length_offset);
        if (!control_address || !control_size_value) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        const auto control_size = *control_size_value;
        LocalSocketControl control;
        if (const auto error = control.copy_from(memory_, *control_address, control_size)) {
            bsd_error(cpu, error);
            return;
        }
        std::uint32_t total = 0;
        std::vector<std::byte> outgoing;
        for (std::uint32_t index = 0; index < *iov_count; ++index) {
            const auto base = memory_.read32(*iov_address + index * 8U);
            const auto size = memory_.read32(*iov_address + index * 8U + 4U);
            if (!base || !size || *size > bsd_support::maximum_io ||
                total > bsd_support::maximum_io - *size) {
                bsd_error(cpu, !base || !size ? bsd_support::bad_address
                                              : bsd_support::invalid_argument);
                return;
            }
            const auto bytes = memory_.read_bytes(*base, *size);
            if (!bytes) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            outgoing.insert(outgoing.end(), bytes->begin(), bytes->end());
            total += *size;
        }
        if (const auto error = control.validate()) {
            bsd_error(cpu, error);
            return;
        }
        std::vector<KernelSharedState::DescriptorTransfer> transfers;
        transfers.reserve(control.descriptor_count());
        for (std::size_t index = 0; index < control.descriptor_count(); ++index) {
            const auto passed_fd = control.descriptor(index);
            if (reject_guarded_descriptor(cpu, passed_fd, DarwinFileGuard::socket_ipc))
                return;
            const auto transfer = export_descriptor(passed_fd);
            if (!transfer) {
                bsd_error(cpu, bsd_support::bad_file_descriptor);
                return;
            }
            if ((shared_state_->darwin_version >=
                    DarwinGeneration::IphoneOs3) &&
                !transfer->sendable_file_type()) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            transfers.push_back(*transfer);
        }
        const auto transfer_count = transfers.size();
        {
            std::unique_lock socket_lock { shared_state_->socket_mutex };
            const auto queue = endpoint->second.send_queue();
            if (!queue) {
                socket_lock.unlock();
                bsd_socket_write_error(cpu, fd, darwin::error::broken_pipe);
                return;
            }
            auto& destination = queue->bytes;
            const auto ancillary_offset =
                queue->read_offset + destination.size();
            destination.insert(
                destination.end(), outgoing.begin(), outgoing.end());
            endpoint->second.note_sender(process_.pid);
            if (control.present()) {
                queue->ancillary.push_back(KernelSharedState::SocketAncillaryRecord {
                        ancillary_offset, std::move(transfers) });
            }
            ++endpoint->second.description->lifetime->readiness_generation;
            shared_state_->note_io_event_transition();
        }
        output_.write("[network] sendmsg pid=" +
                      std::to_string(process_.pid) + " fd=" +
                      std::to_string(fd) +
                      " bytes=" + std::to_string(total) +
                      " control=" + std::to_string(control_size) +
                      " rights=" + std::to_string(transfer_count) + "\n");
        shared_state_->note_io_object_transition(endpoint->second.io_object_id());
        bsd_success(cpu, total);
        return;
    }
    case darwin::syscall::receive_from: {
        // recvfrom imports a supplied length even when no source is requested.
        auto source = std::optional {GuestSocketAddressOutput {}};
        if (registers[5] != 0)
            source = GuestSocketAddressOutput::capture(memory_, registers[4], registers[5]);
        if (!source) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        auto fd = registers[0];
        if (const auto duplicate = duplicated_descriptors_.find(fd);
            duplicate != duplicated_descriptors_.end()) {
            fd = duplicate->second;
        }
        if (!virtual_descriptors_.contains(fd)) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        if (!host_sockets_.contains(fd) && !virtual_udp_sockets_.contains(fd) &&
            !socket_pair_endpoints_.contains(fd) &&
            !kernel_control_endpoints_.contains(fd) &&
            !system_event_sockets_.contains(fd)) {
            bsd_error(cpu, bsd_support::not_connected);
            return;
        }
        if (registers[2] > bsd_support::maximum_io) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        const bool peek = (registers[3] & 0x2U) != 0; // MSG_PEEK
        if (receive_socket_bytes(
                cpu, fd, registers[1], registers[2], *source, { }, peek)) {
            return;
        }
        if ((registers[3] & darwin::socket::message_dont_wait) != 0 ||
            (file_status_flags_[fd] & darwin::open_flag::non_block) != 0) {
            bsd_error(cpu, bsd_support::would_block);
            return;
        }
        record_bsd_sleep();
        pending_socket_reads_[cpu.processor_id()] =
            PendingSocketRead { fd, registers[1], registers[2], *source,
                cpu.processor_id(), std::nullopt, { }, { }, peek };
        process_.waiting_for_events = true;
        bsd_success(cpu, 0);
        cpu.halt(Dynarmic::HaltReason::UserDefined5);
        return;
    }
    case darwin::syscall::accept: {
        auto output = std::optional {GuestSocketAddressOutput {}};
        if (registers[1] != 0)
            output = GuestSocketAddressOutput::capture(memory_, registers[1], registers[2]);
        if (!output) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        const auto listener_fd = registers[0];
        if (!socket_listening(listener_fd)) {
            bsd_error(cpu, virtual_descriptors_.contains(listener_fd)
                               ? bsd_support::invalid_argument
                               : bsd_support::bad_file_descriptor);
            return;
        }
        if (host_sockets_.contains(listener_fd)) {
            if (complete_host_accept(cpu, listener_fd, *output))
                return;
            if ((file_status_flags_[listener_fd] &
                    darwin::open_flag::non_block) != 0) {
                bsd_error(cpu, bsd_support::would_block);
                return;
            }
            record_bsd_sleep();
            pending_host_accepts_[cpu.processor_id()] =
                PendingHostAccept { listener_fd, *output, cpu.processor_id() };
            process_.waiting_for_events = true;
            bsd_success(cpu, 0);
            cpu.halt(Dynarmic::HaltReason::UserDefined5);
            return;
        }
        if (complete_unix_accept(
                cpu, listener_fd, *output)) {
            return;
        }
        if ((file_status_flags_[listener_fd] & darwin::open_flag::non_block) !=
            0) {
            bsd_error(cpu, bsd_support::would_block);
            return;
        }
        record_bsd_sleep();
        pending_unix_accepts_[cpu.processor_id()] =
            PendingUnixAccept { listener_fd, *output, cpu.processor_id() };
        process_.waiting_for_events = true;
        bsd_success(cpu, 0);
        cpu.halt(Dynarmic::HaltReason::UserDefined5);
        return;
    }
    case 31: // getpeername
    case 32: { // getsockname
        const auto fd = registers[0];
        const auto socket = virtual_descriptors_.find(fd);
        const auto type = socket_type(fd);
        if (!type) {
            bsd_error(cpu, socket != virtual_descriptors_.end() ||
                    file_descriptors_.contains(fd) || duplicated_descriptors_.contains(fd)
                ? 38U : bsd_support::bad_file_descriptor); // ENOTSOCK / EBADF
            return;
        }
        const bool peer = number == 31;
        std::optional<GuestSocketAddressOutput> local_output;
        if (!peer) {
            local_output = GuestSocketAddressOutput::capture(memory_, registers[1], registers[2]);
            if (!local_output) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
        }
        const auto copy_name = [&](std::span<const std::byte> address) {
            return peer ? copy_socket_address(registers[1], registers[2], address)
                        : local_output->copy(memory_, address);
        };
        if (name_kernel_control_socket(cpu, peer))
            return;
        if (const auto host = host_sockets_.find(fd);
            host != host_sockets_.end()) {
            const auto address = peer ? host->second->peer_address()
                                      : host->second->local_address();
            if (address.status == HostSocketStatus::Error) {
                bsd_error(cpu, address.darwin_error);
            } else if (!copy_name(address.address)) {
                bsd_error(cpu, bsd_support::bad_address);
            } else {
                bsd_success(cpu, 0);
            }
            return;
        }
        if (const auto udp = virtual_udp_sockets_.find(fd);
            udp != virtual_udp_sockets_.end()) {
            if (peer) {
                const auto address = udp->second->peer_address();
                if (!address) {
                    bsd_error(cpu, bsd_support::not_connected);
                } else if (!copy_name(*address)) {
                    bsd_error(cpu, bsd_support::bad_address);
                } else {
                    bsd_success(cpu, 0);
                }
            } else if (!copy_name(udp->second->local_address())) {
                bsd_error(cpu, bsd_support::bad_address);
            } else {
                bsd_success(cpu, 0);
            }
            return;
        }
        if (kernel_network::is_isolated_stream_descriptor(socket->second)) {
            if (peer) {
                bsd_error(cpu, bsd_support::not_connected);
                return;
            }
            const auto address = isolated_stream_sockets_.at(fd)->local_address();
            if (!copy_name(address)) {
                bsd_error(cpu, bsd_support::bad_address);
            } else {
                bsd_success(cpu, 0);
            }
            return;
        }
        if (peer && !socket_pair_endpoints_.contains(fd)) {
            bsd_error(cpu, bsd_support::not_connected);
            return;
        }
        std::uint8_t family = 1; // AF_UNIX
        if (socket->second == "inet-dgram")
            family = 2;
        else if (socket->second == "inet6-dgram")
            family = 30;
        else if (socket->second == "route-socket")
            family = 17;
        else if (socket->second == "system-event-socket")
            family = 32;
        std::string name;
        if (!peer) {
            if (const auto bound = bound_socket_names_.find(fd);
                bound != bound_socket_names_.end()) {
                name = bound->second;
            }
        }
        const auto address_size =
            static_cast<std::uint32_t>(std::min<std::size_t>(
                255, 2U + (name.empty() ? 0U : name.size() + 1U)));
        std::vector<std::byte> address(address_size, std::byte { 0 });
        address[0] = static_cast<std::byte>(address_size);
        address[1] = static_cast<std::byte>(family);
        for (std::size_t index = 0;
            index < name.size() && index + 2 < address.size(); ++index) {
            address[index + 2] = static_cast<std::byte>(name[index]);
        }
        if (!copy_name(address)) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        bsd_success(cpu, 0);
        return;
    }
    case darwin::syscall::socket: {
        if (registers[0] == darwin::socket::local &&
            (registers[1] == darwin::socket::stream ||
                registers[1] == darwin::socket::datagram ||
                registers[1] == darwin::socket::sequenced_packet)) {
            const auto fd = allocate_file_descriptor();
            if (!fd) {
                bsd_error(cpu, 24);
                return;
            }
            virtual_descriptors_.emplace(*fd,
                registers[1] == darwin::socket::stream     ? "unix-stream"
                : registers[1] == darwin::socket::datagram ? "unix-dgram"
                                                           : "unix-seqpacket");
            file_status_flags_[*fd] = darwin::open_flag::read_write;
            descriptor_flags_[*fd] = 0;
            socket_options_[*fd] = std::make_shared<SocketOptions>();
            if (poll_gate_.attached())
                socket_options_[*fd]->unix_io_object_id = allocate_io_object_id();
            bsd_success(cpu, *fd);
            return;
        }
        if ((registers[0] == darwin::network::address_family_inet ||
                registers[0] == darwin::network::address_family_inet6) &&
            (registers[1] == darwin::socket::stream ||
                registers[1] == darwin::socket::datagram)) {
            if ((host_network_policy_ == HostNetworkPolicy::Isolated ||
                    host_network_policy_ == HostNetworkPolicy::Disabled) &&
                registers[1] == darwin::socket::stream) {
                const auto fd = allocate_file_descriptor();
                if (!fd) {
                    bsd_error(cpu, 24); // EMFILE
                    return;
                }
                virtual_descriptors_.emplace(
                    *fd, registers[0] == darwin::network::address_family_inet
                             ? kernel_network::isolated_ipv4_stream_descriptor
                             : kernel_network::isolated_ipv6_stream_descriptor);
                file_status_flags_[*fd] = darwin::open_flag::read_write;
                descriptor_flags_[*fd] = 0;
                socket_options_[*fd] = std::make_shared<SocketOptions>();
                isolated_stream_sockets_[*fd] = shared_state_->isolated_stream_network->create(
                    registers[0], process_.effective_uid);
                bsd_success(cpu, *fd);
                return;
            }
            if (host_network_policy_ != HostNetworkPolicy::Isolated &&
                host_network_policy_ != HostNetworkPolicy::Disabled) {
                const auto created = HostSocket::create(host_network_policy_,
                    registers[0], registers[1], registers[2],
                    host_network_policy_ == HostNetworkPolicy::Host
                        ? wifi_state_
                        : nullptr);
                if (!created.socket) {
                    output_.write("[network] socket-create failed pid=" +
                                  std::to_string(process_.pid) +
                                  " family=" + std::to_string(registers[0]) +
                                  " type=" + std::to_string(registers[1]) +
                                  " protocol=" + std::to_string(registers[2]) +
                                  " error=" +
                                  std::to_string(created.darwin_error) + "\n");
                    bsd_error(cpu, created.darwin_error);
                    return;
                }
                const auto fd = install_host_socket(created.socket);
                if (!fd) {
                    bsd_error(cpu, 24); // EMFILE
                    return;
                }
                bsd_success(cpu, *fd);
                return;
            }
            const auto fd = allocate_file_descriptor();
            if (!fd) {
                bsd_error(cpu, 24);
                return;
            }
            virtual_descriptors_.emplace(
                *fd, registers[0] == darwin::network::address_family_inet
                         ? "inet-dgram"
                         : "inet6-dgram");
            const auto uid_sharing =
                (shared_state_->darwin_version >= DarwinGeneration::IphoneOs2)
                    ? bsd::SocketUidSharing::ExplicitOptIn
                    : bsd::SocketUidSharing::OwnerOnly;
            auto udp = shared_state_->virtual_udp_network->create(
                registers[0], process_.effective_uid, uid_sharing);
            if (!udp) {
                virtual_descriptors_.erase(*fd);
                bsd_error(cpu, 47); // EAFNOSUPPORT
                return;
            }
            virtual_udp_sockets_[*fd] = std::move(udp);
            file_status_flags_[*fd] = darwin::open_flag::read_write;
            descriptor_flags_[*fd] = 0;
            socket_options_[*fd] = std::make_shared<SocketOptions>();
            bsd_success(cpu, *fd);
            return;
        }
        // XNU rts_attach uses the protocol as a broadcast filter. The
        // reachability client opens PF_ROUTE/SOCK_RAW/PF_ROUTE to receive
        // only its direct RTM_GET_SILENT replies, not IP route broadcasts.
        if (registers[0] == darwin::route::protocol_family &&
            registers[1] == darwin::socket::raw) {
            const auto fd = allocate_file_descriptor();
            if (!fd) {
                bsd_error(cpu, 24); // EMFILE
                return;
            }
            virtual_descriptors_.emplace(*fd, "route-socket");
            file_status_flags_[*fd] = darwin::open_flag::read_write;
            descriptor_flags_[*fd] = 0;
            socket_options_[*fd] = std::make_shared<SocketOptions>();
            {
                std::lock_guard route_lock {
                    shared_state_->route_socket_mutex
                };
                route_socket_states_[*fd] =
                    std::make_shared<KernelSharedState::RouteSocketState>(
                        KernelSharedState::RouteSocketState {
                            shared_state_->next_route_socket_identifier++,
                            shared_state_->next_route_message_identifier,
                            registers[2] });
            }
            bsd_success(cpu, *fd);
            return;
        }
        if (registers[0] == darwin::kernel_control::protocol_family_system &&
            registers[1] == darwin::socket::raw &&
            registers[2] == darwin::kernel_control::protocol_event) {
            // PF_SYSTEM, SOCK_RAW, SYSPROTO_EVENT. Host kernels do not expose
            // this Darwin family, so it is backed by the guest kernel event
            // queue.
            const auto fd = allocate_file_descriptor();
            if (!fd) {
                bsd_error(cpu, 24); // EMFILE
                return;
            }
            virtual_descriptors_.emplace(*fd, "system-event-socket");
            file_status_flags_[*fd] = darwin::open_flag::read_write;
            descriptor_flags_[*fd] = 0;
            socket_options_[*fd] = std::make_shared<SocketOptions>();
            {
                std::lock_guard socket_lock { shared_state_->socket_mutex };
                auto socket = std::make_shared<SystemEventSocket>();
                auto& listeners = shared_state_->system_event_listeners;
                std::erase_if(listeners,
                    [](const auto& entry) { return entry.expired(); });
                listeners.emplace_back(socket);
                system_event_sockets_.emplace(*fd, std::move(socket));
            }
            bsd_success(cpu, *fd);
            return;
        }
        if (create_kernel_control_socket(cpu))
            return;
        trace_unknown(cpu, "BSD socket domain", registers[0]);
        bsd_error(cpu, 47); // EAFNOSUPPORT
        return;
    }
    case darwin::syscall::connect: {
        const auto fd = registers[0];
        const auto socket = virtual_descriptors_.find(fd);
        if (socket == virtual_descriptors_.end()) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        if (registers[2] < 2 ||
            registers[2] > bsd_support::maximum_socket_address_size) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        if (const auto host = host_sockets_.find(fd);
            host != host_sockets_.end()) {
            const auto address = memory_.read_bytes(registers[1], registers[2]);
            if (!address) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            const auto connected = host->second->connect(*address);
            if (connected.status == HostSocketStatus::Error) {
                bsd_error(cpu, connected.darwin_error);
            } else if (connected.status == HostSocketStatus::WouldBlock) {
                if ((file_status_flags_[fd] & darwin::open_flag::non_block) !=
                    0) {
                    bsd_error(cpu, connected.darwin_error);
                } else {
                    record_bsd_sleep();
                    pending_host_connects_[cpu.processor_id()] =
                        PendingHostConnect { fd, cpu.processor_id() };
                    process_.waiting_for_events = true;
                    bsd_success(cpu, 0);
                    cpu.halt(Dynarmic::HaltReason::UserDefined5);
                }
            } else {
                bsd_success(cpu, 0);
            }
            return;
        }
        if (const auto udp = virtual_udp_sockets_.find(fd);
            udp != virtual_udp_sockets_.end()) {
            const auto address = memory_.read_bytes(registers[1], registers[2]);
            if (!address) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            const auto family = std::to_integer<std::uint8_t>(
                (*address)[darwin::network::sockaddr_family_offset]);
            if (family == darwin::network::address_family_unspecified) {
                const auto result = udp->second->disconnect();
                if (result == bsd::VirtualUdpStatus::Success)
                    bsd_success(cpu, 0);
                else
                    bsd_error(cpu, bsd_support::not_connected);
            } else {
                const auto result = udp->second->connect(*address);
                if (result == bsd::VirtualUdpStatus::Success) {
                    bsd_success(cpu, 0);
                } else {
                    bsd_error(cpu, virtual_udp_error(result));
                }
            }
            return;
        }
        if (kernel_network::is_isolated_stream_descriptor(socket->second)) {
            // Isolation keeps the local endpoint model usable without
            // translating a guest destination onto the host loopback namespace.
            // sockargs copies the address before soconnect checks socket state.
            if (!memory_.read_bytes(registers[1], registers[2])) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            bsd_error(cpu, isolated_stream_sockets_.at(fd)->connect_error());
            return;
        }
        if (connect_kernel_control_socket(cpu))
            return;
        const auto family = memory_.read8(registers[1] + 1);
        if (!family) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        std::string name;
        if (*family == 1) {
            const auto path = read_unix_socket_path(
                memory_, registers[1] + 2, registers[2] - 2);
            if (!path) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            name = *path;
        }
        output_.write("[network] connect pid=" + std::to_string(process_.pid) +
                      " fd=" + std::to_string(fd) +
                      " family=" + std::to_string(*family) + " " + name + "\n");
        if (*family != 1 || !socket->second.starts_with("unix-")) {
            bsd_error(cpu, 47); // EAFNOSUPPORT
            return;
        }
        if (socket_pair_endpoints_.contains(fd)) {
            bsd_error(cpu, bsd_support::already_connected);
            return;
        }
        const auto node_path = resolve_guest_path(cpu, name).generic_string();
        std::lock_guard socket_lock { shared_state_->socket_mutex };
        const auto registration = shared_state_->unix_listeners.find(node_path);
        const auto listener =
            registration == shared_state_->unix_listeners.end()
                ? std::shared_ptr<KernelSharedState::UnixListener> { }
                : registration->second.lock();
        if (!listener) {
            bsd_error(cpu, bsd_support::connection_refused);
            return;
        }
        const auto pair = shared_state_->next_socket_pair++;
        auto endpoints = make_socket_pair_endpoints(pair, darwin::socket::stream,
            shared_state_->io_object_generation);
        endpoints.first.note_sender(process_.pid);
        endpoints.second.note_sender(listener->owner_pid);
        endpoints.first.peer_credentials = listener->credentials;
        endpoints.second.peer_credentials.emplace(
            process_.effective_uid, process_.effective_gid);
        socket_pair_endpoints_[fd] = std::move(endpoints.first);
        listener->pending_endpoints.push_back({ std::move(endpoints.second),
            listener->options->accepted_snapshot(
                shared_state_->darwin_version) });
        ++listener->connection_generation;
        ++*listener->readiness_generation;
        shared_state_->note_io_object_transition(listener->options->unix_io_object_id);
        if (poll_gate_.attached()) {
            // Replace the unconnected socket subscription with the new pair.
            shared_state_->note_io_object_transition(socket_options_.at(fd)->unix_io_object_id);
            shared_state_->note_io_object_transition(socket_pair_endpoints_.at(fd).io_object_id());
            note_local_io_event_transition_locked(true);
        }
        output_.write("[network] connected pair=" + std::to_string(pair) +
                      " listener-pid=" + std::to_string(listener->owner_pid) +
                      "\n");
        bsd_success(cpu, 0);
        return;
    }
    case 447: { // connectx
        const auto fd = registers[0];
        const auto source_address = registers[1];
        const auto source_length = registers[2];
        const auto destination_address = registers[3];
        const auto destination_length = registers[4];
        const auto association_id = registers[6];
        const auto connection_id_address = registers[7];

        if (association_id != 0U) {
            bsd_error(cpu, darwin::error::operation_not_supported);
            return;
        }
        if (source_address != 0U) {
            registers[0] = fd;
            registers[1] = source_address;
            registers[2] = source_length;
            dispatch_bsd_socket(cpu, darwin::syscall::bind);
            if ((cpu.cpsr() & bsd_support::carry_flag) != 0U)
                return;
        }

        // The compatibility network backend resolves ordinary single-address
        // connections through the existing connect path. Darwin interface
        // scope has no equivalent in the host-network socket abstraction.
        registers[0] = fd;
        registers[1] = destination_address;
        registers[2] = destination_length;
        dispatch_bsd_socket(cpu, darwin::syscall::connect);
        if ((cpu.cpsr() & bsd_support::carry_flag) != 0U)
            return;
        if (connection_id_address != 0U) {
            // This backend does not expose multipath connection identities;
            // XNU also treats the connection-ID copyout as best effort.
            static_cast<void>(memory_.write64(connection_id_address, 0U));
        }
        return;
    }
    case darwin::syscall::bind: {
        const auto socket = virtual_descriptors_.find(registers[0]);
        if (socket == virtual_descriptors_.end()) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        if (registers[2] < 2 ||
            registers[2] > bsd_support::maximum_socket_address_size) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        if (const auto host = host_sockets_.find(registers[0]);
            host != host_sockets_.end()) {
            const auto address = memory_.read_bytes(registers[1], registers[2]);
            if (!address) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            const auto bound = host->second->bind(*address);
            if (bound.status == HostSocketStatus::Error) {
                bsd_error(cpu, bound.darwin_error);
            } else {
                bsd_success(cpu, 0);
            }
            return;
        }
        if (const auto udp = virtual_udp_sockets_.find(registers[0]);
            udp != virtual_udp_sockets_.end()) {
            const auto address = memory_.read_bytes(registers[1], registers[2]);
            if (!address) {
                bsd_error(cpu, bsd_support::bad_address);
            } else if (const auto result = udp->second->bind(*address);
                       result != bsd::VirtualUdpStatus::Success) {
                bsd_error(cpu, virtual_udp_error(result));
            } else {
                output_.write("[network] virtual UDP bind fd=" +
                              std::to_string(registers[0]) + "\n");
                bsd_success(cpu, 0);
            }
            return;
        }
        if (kernel_network::is_isolated_stream_descriptor(socket->second)) {
            const auto ipv6 = socket->second ==
                              kernel_network::isolated_ipv6_stream_descriptor;
            const auto expected_family =
                ipv6 ? darwin::network::address_family_inet6
                     : darwin::network::address_family_inet;
            const auto expected_size =
                ipv6 ? darwin::network::arm32_sockaddr_in6_size
                     : darwin::network::arm32_sockaddr_in_size;
            const auto address =
                memory_.read_bytes(registers[1], registers[2]);
            if (!address) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            // sockargs copyin precedes sobind's terminal-state check, which
            // itself precedes protocol-specific size and family validation.
            const auto& stream = isolated_stream_sockets_.at(registers[0]);
            if (stream->defunct() || registers[2] < expected_size) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            if (std::to_integer<std::uint8_t>(
                    (*address)[darwin::network::sockaddr_family_offset]) !=
                expected_family) {
                bsd_error(cpu, 47); // EAFNOSUPPORT
                return;
            }
            const auto error = stream->bind(*address);
            if (error != 0)
                bsd_error(cpu, error);
            else
                bsd_success(cpu, 0);
            return;
        }
        const auto family = memory_.read8(registers[1] + 1);
        if (!family) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        std::string name;
        if (*family == 1) {
            const auto path = read_unix_socket_path(
                memory_, registers[1] + 2, registers[2] - 2);
            if (!path) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            name = *path;
        } else {
            name = "family:" + std::to_string(*family);
        }
        if (*family == darwin::socket::local) {
            const auto node_path = resolve_guest_path(cpu, name, false).generic_string();
            std::lock_guard socket_lock { shared_state_->socket_mutex };
            if (name.empty()) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            if (bound_socket_names_.contains(registers[0])) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            const auto object = poll_gate_.attached() && socket_options_.contains(registers[0])
                ? socket_options_.at(registers[0])->unix_io_object_id : 0U;
            if (!shared_state_->unix_socket_nodes.try_emplace(node_path,
                    process_.effective_uid, process_.effective_gid,
                    0777U & ~process_.file_creation_mask, object).second) {
                bsd_error(cpu, bsd_support::address_in_use);
                return;
            }
            if (object)
                shared_state_->note_io_object_transition(object);
        }
        bound_socket_names_[registers[0]] = name;
        output_.write("[network] bind fd=" + std::to_string(registers[0]) +
                      " " + name + "\n");
        bsd_success(cpu, 0);
        return;
    }
    case 105: { // setsockopt
        const auto fd = registers[0];
        const auto value_address = registers[3];
        const auto value_size = registers[4];
        if (value_address == 0 && value_size != 0) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        if (!socket_type(fd)) {
            bsd_error(cpu, virtual_descriptors_.contains(fd) ||
                    file_descriptors_.contains(fd) || duplicated_descriptors_.contains(fd)
                ? 38U : bsd_support::bad_file_descriptor); // ENOTSOCK / EBADF
            return;
        }
        // These are native sogetopt queries, never mutable socket options.
        // Reject before copyin, as sosetopt does for an unsupported option.
        if (registers[1] == darwin::socket::option_level &&
            (registers[2] == darwin::socket::option_type ||
             registers[2] == darwin::socket::option_error ||
             registers[2] == darwin::socket::option_pending_bytes)) {
            bsd_error(cpu, darwin::error::no_protocol_option);
            return;
        }
        auto copied_size = value_size;
        if (const auto fixed_size = SocketOptions::input_size(registers[1], registers[2])) {
            if (value_size < *fixed_size) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            copied_size = static_cast<std::uint32_t>(*fixed_size);
        }
        // Native socklen_t is unsigned, including the earliest ARM firmware.
        // Fixed options consume only their prefix, regardless of tail length.
        if (copied_size > bsd_support::maximum_io) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        std::vector<std::byte> value;
        if (copied_size != 0) {
            const auto bytes = memory_.read_bytes(value_address, copied_size);
            if (!bytes) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            value = *bytes;
        }
        const auto defunct_option =
            registers[1] == darwin::socket::option_level &&
            registers[2] == darwin::socket::option_defunct_ok;
        const auto error = socket_options_.at(fd)->update(
            registers[1], registers[2], std::move(value),
            [&](const SocketOptions::Value& bytes) -> std::uint32_t {
                if (defunct_option && process_.effective_uid != 0U &&
                    std::none_of(bytes.begin(), bytes.end(),
                        [](std::byte byte) { return byte != std::byte { 0 }; }))
                    return darwin::error::operation_not_permitted;
                if (const auto host = host_sockets_.find(fd);
                    host != host_sockets_.end() && !defunct_option) {
                    const auto result = host->second->set_option(
                        registers[1], registers[2], bytes);
                    if (result.status == HostSocketStatus::Error)
                        return result.darwin_error;
                }
                if (const auto stream = isolated_stream_sockets_.find(fd);
                    stream != isolated_stream_sockets_.end() && !defunct_option) {
                    stream->second->set_option(registers[1], registers[2], bytes);
                }
                if (const auto udp = virtual_udp_sockets_.find(fd);
                    udp != virtual_udp_sockets_.end() && !defunct_option) {
                    const auto result = udp->second->set_option(
                        registers[1], registers[2], bytes);
                    if (result != bsd::VirtualUdpStatus::Success)
                        return virtual_udp_error(result);
                }
                return 0;
            });
        if (error != 0) {
            bsd_error(cpu, error);
            return;
        }
        output_.write(
            "[network] setsockopt pid=" + std::to_string(process_.pid) +
            " fd=" + std::to_string(fd) +
            " level=" + std::to_string(registers[1]) +
            " option=" + std::to_string(registers[2]) +
            " bytes=" + std::to_string(value_size) + "\n");
        bsd_success(cpu, 0);
        return;
    }
    case darwin::syscall::listen: {
        if (!virtual_descriptors_.contains(registers[0])) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
        } else if (socket_defunct(registers[0])) {
            bsd_error(cpu, bsd_support::invalid_argument);
        } else if (const auto host = host_sockets_.find(registers[0]);
            host != host_sockets_.end()) {
            const auto listened = host->second->listen(registers[1]);
            if (listened.status == HostSocketStatus::Error) {
                bsd_error(cpu, listened.darwin_error);
            } else {
                listening_sockets_.insert(registers[0]);
                bsd_success(cpu, 0);
            }
        } else if (kernel_network::is_isolated_stream_descriptor(
                       virtual_descriptors_.at(registers[0]))) {
            const auto error = isolated_stream_sockets_.at(registers[0])->listen();
            if (error != 0)
                bsd_error(cpu, error);
            else
                bsd_success(cpu, 0);
        } else if (!bound_socket_names_.contains(registers[0])) {
            bsd_error(cpu, 22);
        } else {
            const auto& name = bound_socket_names_.at(registers[0]);
            const auto node_path = resolve_guest_path(cpu, name, false).generic_string();
            std::lock_guard socket_lock { shared_state_->socket_mutex };
            const auto own = unix_listener_states_.find(registers[0]);
            const auto linked = shared_state_->unix_socket_nodes.contains(node_path);
            auto existing =
                linked && shared_state_->unix_listeners.contains(node_path)
                    ? shared_state_->unix_listeners.at(node_path).lock()
                    : std::shared_ptr<KernelSharedState::UnixListener> { };
            if (linked && existing &&
                (own == unix_listener_states_.end() ||
                    own->second != existing)) {
                bsd_error(cpu, bsd_support::address_in_use);
            } else {
                if (!existing && own != unix_listener_states_.end()) {
                    existing = own->second;
                }
                if (!existing) {
                    existing =
                        std::make_shared<KernelSharedState::UnixListener>(
                            KernelSharedState::UnixListener {
                                .datagram_receiver = {}, .owner_pid = process_.pid, .owner_fd = registers[0],
                                .pending_endpoints = {}, .options = {} });
                }
                existing->options = socket_options_.at(registers[0]);
                existing->credentials.emplace(
                    process_.effective_uid, process_.effective_gid);
                // unlink after bind but before listen leaves an unnamed
                // listening socket. Do not resurrect the pathname.
                if (linked)
                    shared_state_->unix_listeners[node_path] = existing;
                if (poll_gate_.attached())
                    shared_state_->note_io_object_transition(existing->options->unix_io_object_id);
                unix_listener_states_[registers[0]] = std::move(existing);
                listening_sockets_.insert(registers[0]);
                output_.write(
                    "[network] listen pid=" + std::to_string(process_.pid) +
                    " fd=" + std::to_string(registers[0]) + " " + name + "\n");
                bsd_success(cpu, 0);
            }
        }
        return;
    }
    case 118: { // getsockopt
        const auto fd = registers[0];
        const auto socket = virtual_descriptors_.find(fd);
        const auto type = socket_type(fd);
        if (!type) {
            bsd_error(cpu, socket != virtual_descriptors_.end() ||
                    file_descriptors_.contains(fd) || duplicated_descriptors_.contains(fd)
                ? 38U : bsd_support::bad_file_descriptor); // ENOTSOCK / EBADF
            return;
        }
        const auto value_address = registers[3];
        const auto size_address = registers[4];
        std::uint32_t capacity = 0;
        if (value_address != 0) {
            const auto requested_size = memory_.read32(size_address);
            if (!requested_size) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            capacity = *requested_size;
            // Darwin socklen_t is unsigned. Bound the copy by the generated
            // option size below, not by an unrelated signed IO limit.
        }

        std::vector<std::byte> value;
        if (registers[1] == darwin::socket::option_level &&
            registers[2] == darwin::socket::option_type) {
            value.resize(sizeof(*type));
            for (std::size_t byte = 0; byte < value.size(); ++byte)
                value[byte] = static_cast<std::byte>(*type >> (byte * 8U));
        } else if (registers[1] == darwin::socket::local_option_level &&
            registers[2] == darwin::socket::local_peer_credentials &&
            (socket->second.starts_with("unix-") ||
                socket->second == "socketpair")) {
            const auto endpoint = socket_pair_endpoints_.find(fd);
            if (endpoint == socket_pair_endpoints_.end() ||
                !endpoint->second.peer_credentials) {
                bsd_error(cpu, socket->second == "unix-dgram"
                                   ? bsd_support::invalid_argument
                                   : bsd_support::not_connected);
                return;
            }
            const auto encoded = endpoint->second.peer_credentials->encode();
            value.assign(encoded.begin(), encoded.end());
        } else if (registers[1] == darwin::socket::local_option_level &&
            (registers[2] == darwin::socket::local_peer_pid ||
                registers[2] == darwin::socket::local_peer_effective_pid) &&
            (socket->second.starts_with("unix-") ||
                socket->second == "socketpair")) {
            const auto endpoint = socket_pair_endpoints_.find(fd);
            const auto pid = endpoint == socket_pair_endpoints_.end()
                ? std::optional<std::uint32_t> { }
                : endpoint->second.peer_pid();
            if (!pid) {
                bsd_error(cpu, bsd_support::not_connected);
                return;
            }
            value.resize(sizeof(*pid));
            for (std::size_t byte = 0; byte < value.size(); ++byte)
                value[byte] = static_cast<std::byte>(*pid >> (byte * 8U));
        } else if (registers[1] == darwin::socket::option_level &&
            registers[2] == darwin::socket::option_pending_bytes) {
            std::uint32_t pending_error = 0;
            const auto pending_count =
                socket_pending_byte_count(fd, pending_error);
            if (!pending_count) {
                bsd_error(cpu, pending_error);
                return;
            }
            value.resize(sizeof(*pending_count));
            for (std::size_t byte = 0; byte < sizeof(*pending_count); ++byte) {
                value[byte] =
                    static_cast<std::byte>(*pending_count >> (byte * 8U));
            }
        } else if (registers[1] == darwin::socket::option_level &&
                   registers[2] == darwin::socket::option_error) {
            std::uint32_t socket_error = 0;
            if (socket_defunct(fd)) {
                socket_error = socket_options_.at(fd)->take_defunct_error();
            } else if (const auto host = host_sockets_.find(fd);
                host != host_sockets_.end()) {
                const auto queried = host->second->socket_error();
                if (queried.status == HostSocketStatus::Error) {
                    bsd_error(cpu, queried.darwin_error);
                    return;
                }
                socket_error = queried.darwin_error;
            }
            value.resize(sizeof(socket_error));
            for (std::size_t byte = 0; byte < sizeof(socket_error); ++byte) {
                value[byte] =
                    static_cast<std::byte>(socket_error >> (byte * 8U));
            }
        }
        if (value.empty()) {
            if (const auto udp = virtual_udp_sockets_.find(fd);
                udp != virtual_udp_sockets_.end()) {
                if (const auto queried =
                        udp->second->get_option(registers[1], registers[2])) {
                    if (queried->status != bsd::VirtualUdpStatus::Success) {
                        bsd_error(cpu, virtual_udp_error(queried->status));
                        return;
                    }
                    value.resize(sizeof(queried->value));
                    for (std::size_t byte = 0; byte < value.size(); ++byte)
                        value[byte] = static_cast<std::byte>(
                            queried->value >> (byte * 8U));
                }
            }
        }
        if (value.empty()) {
            if (const auto descriptor = socket_options_.find(fd);
                descriptor != socket_options_.end()) {
                if (auto option = descriptor->second->get(registers[1],
                        registers[2], shared_state_->darwin_version)) {
                    value = std::move(*option);
                }
            }
        }
        if (value.empty() && registers[1] == darwin::socket::option_level) {
            std::uint32_t default_value = 0;
            if (registers[2] ==
                       darwin::socket::option_accept_connection) {
                default_value = socket_listening(fd) ? 1U : 0U;
            } else if (registers[2] == darwin::socket::option_defunct_ok) {
                default_value = !(socket->second.starts_with("unix-") ||
                                  socket->second == "socketpair");
            }
            value.resize(sizeof(default_value));
            for (std::size_t byte = 0; byte < sizeof(default_value); ++byte) {
                value[byte] =
                    static_cast<std::byte>(default_value >> (byte * 8U));
            }
        }
        if (value.empty()) {
            output_.write("[network] unsupported getsockopt pid=" +
                          std::to_string(process_.pid) + " fd=" +
                          std::to_string(fd) + " level=" +
                          std::to_string(registers[1]) + " option=" +
                          std::to_string(registers[2]) + " capacity=" +
                          std::to_string(capacity) + "\n");
            bsd_error(cpu, darwin::error::no_protocol_option);
            return;
        }
        const auto copied_size = std::min<std::uint32_t>(
            capacity, static_cast<std::uint32_t>(value.size()));
        if ((copied_size != 0 && !memory_.copy_to_user(value_address,
                                     std::span<const std::byte> {
                                         value.data(), copied_size })) ||
            // sooptcopyout reports bytes copied, not the available size. A
            // null value pointer starts with capacity zero and reports zero.
            !memory_.write32(size_address, copied_size)) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        bsd_success(cpu, 0);
        return;
    }
    case darwin::syscall::write_vector: {
        const auto fd = registers[0];
        const auto vector_address = registers[1];
        const auto vector_count = registers[2];
        if (vector_count > darwin::io::maximum_vector_count) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        if (vector_count == 0) {
            bsd_success(cpu, 0);
            return;
        }
        const auto vector_bytes = static_cast<std::size_t>(vector_count) *
                                  darwin::socket::arm32_iovec::size;
        if (vector_address == 0 || !memory_.accessible(vector_address,
                                       vector_bytes, MemoryPermission::Read)) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }

        struct GuestIovec {
            std::uint32_t base { };
            std::uint32_t size { };
        };
        std::vector<GuestIovec> iovecs;
        iovecs.reserve(vector_count);
        std::size_t payload_size = 0;
        for (std::uint32_t index = 0; index < vector_count; ++index) {
            const auto entry =
                vector_address + index * darwin::socket::arm32_iovec::size;
            const auto base = memory_.read32(
                entry + darwin::socket::arm32_iovec::base_offset);
            const auto size = memory_.read32(
                entry + darwin::socket::arm32_iovec::length_offset);
            if (!base || !size) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            if (*size > bsd_support::maximum_io ||
                payload_size > bsd_support::maximum_io - *size) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            iovecs.push_back(GuestIovec { *base, *size });
            payload_size += *size;
        }

        auto host_fd = fd;
        if (const auto duplicate = duplicated_descriptors_.find(host_fd);
            duplicate != duplicated_descriptors_.end()) {
            host_fd = duplicate->second;
        }
        if (const auto error = defunct_socket_send_error(host_fd, 0)) {
            bsd_socket_write_error(cpu, host_fd, *error);
            return;
        }
        if (host_sockets_.contains(host_fd)) {
            if (payload_size == 0) {
                bsd_success(cpu, 0);
                return;
            }
            std::vector<std::byte> payload;
            payload.reserve(payload_size);
            for (const auto& iovec : iovecs) {
                if (iovec.size == 0U)
                    continue;
                const auto bytes = memory_.read_bytes(iovec.base, iovec.size);
                if (!bytes) {
                    bsd_error(cpu, bsd_support::bad_address);
                    return;
                }
                payload.insert(payload.end(), bytes->begin(), bytes->end());
            }
            const auto nonblocking = (file_status_flags_[host_fd] &
                                         darwin::open_flag::non_block) != 0;
            static_cast<void>(send_host_socket_bytes(
                cpu, host_fd, std::move(payload), { }, nonblocking));
            return;
        }
        if (file_descriptors_.contains(host_fd)) {
            std::vector<GuestReadVector> vectors;
            vectors.reserve(iovecs.size());
            for (const auto& vector : iovecs)
                vectors.push_back({ vector.base, vector.size });
            if (auto operation = prepare_file_io(cpu, host_fd, FileIoOperation::Kind::Write,
                    0, payload_size, std::nullopt, std::move(vectors)))
                wait_for_file_io(cpu, std::move(operation));
            return;
        }
        std::uint32_t total = 0;
        for (const auto& iovec : iovecs) {
            registers[0] = fd;
            registers[1] = iovec.base;
            registers[2] = iovec.size;
            dispatch_bsd(cpu, darwin::syscall::write);
            if ((cpu.cpsr() & bsd_support::carry_flag) != 0) {
                if (total != 0)
                    bsd_success(cpu, total);
                return;
            }
            total += registers[0];
            if (registers[0] < iovec.size)
                break;
        }
        bsd_success(cpu, total);
        return;
    }
    case darwin::syscall::send_to: {
        auto fd = registers[0];
        if (const auto duplicate = duplicated_descriptors_.find(fd);
            duplicate != duplicated_descriptors_.end()) {
            fd = duplicate->second;
        }
        if (!virtual_descriptors_.contains(fd)) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        const auto size = static_cast<std::size_t>(registers[2]);
        if (size > bsd_support::maximum_io) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        if (const auto error = defunct_socket_send_error(fd, registers[3])) {
            // sendit imports a supplied destination before entering sosend.
            // A bad payload pointer is not touched after terminal rejection.
            if (registers[4] != 0) {
                if (registers[5] < 2 ||
                    registers[5] > bsd_support::maximum_socket_address_size) {
                    bsd_error(cpu, bsd_support::invalid_argument);
                    return;
                }
                if (!memory_.read_bytes(registers[4], registers[5])) {
                    bsd_error(cpu, bsd_support::bad_address);
                    return;
                }
            }
            bsd_socket_write_error(cpu, fd, *error);
            return;
        }
        auto bytes = memory_.read_bytes(registers[1], size);
        if (!bytes) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        if (kernel_control_endpoints_.contains(fd)) {
            if (registers[4] != 0 || registers[5] != 0) {
                bsd_error(cpu, bsd_support::already_connected);
                return;
            }
            static_cast<void>(write_kernel_control_socket(cpu, fd, *bytes));
            return;
        }
        if (const auto host = host_sockets_.find(fd);
            host != host_sockets_.end()) {
            std::vector<std::byte> destination;
            if (registers[4] != 0 || registers[5] != 0) {
                if (registers[4] == 0 || registers[5] < 2 ||
                    registers[5] > bsd_support::maximum_socket_address_size) {
                    bsd_error(cpu, bsd_support::invalid_argument);
                    return;
                }
                const auto address =
                    memory_.read_bytes(registers[4], registers[5]);
                if (!address) {
                    bsd_error(cpu, bsd_support::bad_address);
                    return;
                }
                destination = *address;
            }
            const auto nonblocking =
                (registers[3] & darwin::socket::message_dont_wait) != 0 ||
                (file_status_flags_[fd] & darwin::open_flag::non_block) != 0;
            static_cast<void>(send_host_socket_bytes(cpu, fd, std::move(*bytes),
                std::move(destination), nonblocking));
            return;
        }
        if (const auto endpoint = socket_pair_endpoints_.find(fd);
            endpoint != socket_pair_endpoints_.end()) {
            if (!endpoint->second.local_write_open() ||
                !endpoint->second.peer_read_open()) {
                bsd_socket_write_error(cpu, fd, darwin::error::broken_pipe);
                return;
            }
            std::unique_lock socket_lock { shared_state_->socket_mutex };
            const auto queue = endpoint->second.send_queue();
            if (!queue) {
                socket_lock.unlock();
                bsd_socket_write_error(cpu, fd, darwin::error::broken_pipe);
                return;
            }
            auto& destination = queue->bytes;
            destination.insert(destination.end(), bytes->begin(), bytes->end());
            endpoint->second.note_sender(process_.pid);
            ++endpoint->second.description->lifetime->readiness_generation;
            shared_state_->note_io_object_transition(endpoint->second.io_object_id());
            bsd_success(cpu, static_cast<std::uint32_t>(bytes->size()));
            return;
        }
        if (const auto udp = virtual_udp_sockets_.find(fd);
            udp != virtual_udp_sockets_.end()) {
            bsd::VirtualUdpStatus sent { };
            if (registers[4] == 0 && registers[5] == 0) {
                sent = udp->second->send(*bytes);
            } else if (registers[4] == 0 || registers[5] < 2) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            } else {
                const auto destination =
                    memory_.read_bytes(registers[4], registers[5]);
                if (!destination) {
                    bsd_error(cpu, bsd_support::bad_address);
                    return;
                }
                sent = udp->second->send(*bytes, *destination);
            }
            if (sent != bsd::VirtualUdpStatus::Success) {
                bsd_socket_write_error(cpu, fd, virtual_udp_error(sent));
                return;
            }
            shared_state_->note_io_event_transition();
            bsd_success(cpu, static_cast<std::uint32_t>(bytes->size()));
            return;
        }
        // An unconnected Unix datagram needs a live destination. Darwin's
        // sendto arguments beyond r3 are stack based, and the current callers
        // reach this path only after a failed /var/run/syslog connection.
        bsd_error(cpu, bsd_support::not_connected);
        return;
    }
    case darwin::syscall::shutdown: {
        auto fd = registers[0];
        if (const auto duplicate = duplicated_descriptors_.find(fd);
            duplicate != duplicated_descriptors_.end()) {
            fd = duplicate->second;
        }
        if (const auto host = host_sockets_.find(fd);
            host != host_sockets_.end()) {
            const auto result = host->second->shutdown(registers[1]);
            if (result.status == HostSocketStatus::Error) {
                bsd_error(cpu, result.darwin_error);
            } else {
                bsd_success(cpu, 0);
            }
            return;
        }
        if (const auto endpoint = socket_pair_endpoints_.find(fd);
            endpoint != socket_pair_endpoints_.end()) {
            const auto how = registers[1];
            if (how > darwin::socket::shutdown_read_write) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            if (how == darwin::socket::shutdown_read ||
                how == darwin::socket::shutdown_read_write) {
                std::lock_guard socket_lock { shared_state_->socket_mutex };
                endpoint->second.shutdown_read();
            }
            if (how == darwin::socket::shutdown_write ||
                how == darwin::socket::shutdown_read_write) {
                endpoint->second.shutdown_write();
            }
            shared_state_->note_io_object_transition(endpoint->second.io_object_id());
            bsd_success(cpu, 0);
        } else {
            bsd_error(cpu, virtual_descriptors_.contains(fd)
                               ? bsd_support::not_connected
                               : bsd_support::bad_file_descriptor);
        }
        return;
    }
    case darwin::syscall::socket_pair: {
        if (registers[0] != darwin::socket::local ||
            (registers[1] != darwin::socket::stream &&
                registers[1] != darwin::socket::datagram &&
                registers[1] != darwin::socket::sequenced_packet)) {
            bsd_error(cpu, 47); // EAFNOSUPPORT
            return;
        }
        const auto first = allocate_file_descriptor();
        if (!first) {
            bsd_error(cpu, 24); // EMFILE
            return;
        }
        virtual_descriptors_.emplace(*first, "socketpair");
        file_status_flags_[*first] = darwin::open_flag::read_write;
        descriptor_flags_[*first] = 0;
        const auto second = allocate_file_descriptor();
        if (!second) {
            virtual_descriptors_.erase(*first);
            file_status_flags_.erase(*first);
            descriptor_flags_.erase(*first);
            bsd_error(cpu, 24); // EMFILE
            return;
        }
        virtual_descriptors_.emplace(*second, "socketpair");
        file_status_flags_[*second] = darwin::open_flag::read_write;
        descriptor_flags_[*second] = 0;
        const auto pair = shared_state_->next_socket_pair++;
        auto endpoints = make_socket_pair_endpoints(pair, registers[1],
            shared_state_->io_object_generation);
        endpoints.first.note_sender(process_.pid);
        endpoints.second.note_sender(process_.pid);
        socket_options_[*first] = std::make_shared<SocketOptions>();
        socket_options_[*second] = std::make_shared<SocketOptions>();
        if (registers[1] == darwin::socket::stream) {
            endpoints.first.peer_credentials.emplace(
                process_.effective_uid, process_.effective_gid);
            endpoints.second.peer_credentials = endpoints.first.peer_credentials;
        }
        socket_pair_endpoints_.emplace(*first, std::move(endpoints.first));
        socket_pair_endpoints_.emplace(*second, std::move(endpoints.second));
        output_.write(
            "[network] socketpair pid=" + std::to_string(process_.pid) +
            " pair=" + std::to_string(pair) + " type=" +
            std::to_string(registers[1]) + " fds=" + std::to_string(*first) +
            "," + std::to_string(*second) + "\n");
        if (!memory_.write32(registers[3], *first) ||
            !memory_.write32(registers[3] + 4, *second)) {
            // XNU socketpair frees both fileprocs even after a partial copyout.
            static_cast<void>(release_file_descriptor(*second));
            static_cast<void>(release_file_descriptor(*first));
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        bsd_success(cpu, 0);
        return;
    }
    default:
        trace_unknown(cpu, "BSD syscall", number);
        bsd_error(cpu, bsd_support::not_implemented);
        return;
    }
}

} // namespace ilemu
