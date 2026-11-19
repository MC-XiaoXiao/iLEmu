// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Handle descriptor I/O, memory mappings and shared-memory syscall
// operations.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/kern/kern_descrip.c
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/kern/kern_mman.c

#include "kernel/kernel.hpp"
#include "../mach/vm/protect.hpp"
#include "vm/protection.hpp"
#include "filesystem/hfs_path_configuration.hpp"

#include "kernel/baseband_device.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_file_flags.hpp"
#include "foundation/code_signature.hpp"
#include <kernel/virtual_udp_error.hpp>
#include "kernel/darwin_kqueue_abi.hpp"
#include "network/darwin_network_abi.hpp"
#include "kernel/darwin_resource_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "device_state/graphics_services_capabilities.hpp"
#include "kernel/kernel_network.hpp"
#include "kernel/null_device.hpp"
#include "kernel/offline_serial_device.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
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

#include <sys/stat.h>
#include <unistd.h>

#include "support.hpp"

namespace ilemu {
namespace {

    constexpr std::uint32_t maximum_baseband_io_traces = 64;

} // namespace

void CompatibilityKernel::dispatch_bsd_descriptor_memory(
    Cpu& cpu, std::uint32_t number)
{
    const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
    service_completed_file_renames();
    if (!shared_state_->file_io.empty()) {
        switch (number) {
        case darwin::syscall::read:
        case darwin::syscall::read_vector:
        case darwin::syscall::write:
        case 41: // dup
        case 42: // pipe
        case darwin::syscall::duplicate_to:
        case darwin::syscall::get_descriptor_table_size:
        case darwin::syscall::memory_advise:
            break;
        default:
            static_cast<void>(defer_filesystem_dispatch(cpu, number));
            return;
        }
    }
    if (shared_state_->filesystem_renames_pending.load(std::memory_order_acquire) != 0) {
        const auto needs_namespace = [&] {
            switch (number) {
            case 41: // dup retains an already-open vnode
            case 42: // pipe
            case 73: // munmap
            case darwin::syscall::duplicate_to:
            case darwin::syscall::get_descriptor_table_size:
            case darwin::syscall::memory_synchronize:
            case darwin::syscall::memory_protect:
            case darwin::syscall::memory_advise:
                return false;
            case 197: // mmap only resolves a pathname for a file backing
                return (cpu.registers()[3] & darwin::map_flag::anonymous) == 0;
            case 266: // shm_open
            case 267: // shm_unlink
                return true;
            default:
                auto fd = cpu.registers()[0];

                return files_.has<&VnodeBackend::path>(fd) &&
                       !files_.has<&VnodeBackend::description>(fd);
            }
        };
        if (needs_namespace() && defer_filesystem_dispatch(cpu, number))
            return;
    }
    auto& registers = cpu.registers();
    switch (number) {
    case darwin::syscall::read:
    case darwin::syscall::read_vector: {
        auto fd = registers[0];

        std::vector<GuestReadVector> vectors;
        auto size = static_cast<std::size_t>(registers[2]);
        if (number == darwin::syscall::read_vector) {
            std::uint64_t residual = 0;
            const auto error = GuestReadBuffer::import(memory_, registers[1],
                registers[2], shared_state_->darwin_version, vectors, residual);
            if (error) {
                bsd_error(cpu, error);
                return;
            }
            const auto flags = files_.get<&FileGlob::status_flags>(fd);
            if ((!files_.has<&VnodeBackend::path>(fd) && !files_.has<&FileGlob::kind>(fd)) ||
                (flags != nullptr && ((*flags) & 3U) == darwin::open_flag::write_only)) {
                bsd_error(cpu, bsd_support::bad_file_descriptor);
                return;
            }
            // Keep the existing bounded backend buffer. A successful short
            // read is allowed; never allocate the guest aggregate length.
            size = static_cast<std::size_t>(std::min<std::uint64_t>(residual, bsd_support::maximum_io));
        }
        const GuestReadBuffer target {registers[1], vectors};
        bool advance_vector_offset = false;
        std::unique_lock<std::mutex> read_offset_lock;
        if (size > bsd_support::maximum_io) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        const auto virtual_descriptor = files_.get<&FileGlob::kind>(fd);
        if (virtual_descriptor != nullptr &&
            (*virtual_descriptor) == "nexus") {
            bsd_error(cpu, darwin::error::no_such_device_or_address);
            return;
        }
        const auto offline_serial_descriptor =
            virtual_descriptor != nullptr &&
            (*virtual_descriptor) ==
                bsd::offline_serial_device::descriptor_kind;
        if (offline_serial_descriptor) {
            if (size == 0) {
                bsd_success(cpu, 0);
                return;
            }
            if (auto bytes = offline_serial_state_.read(size); !bytes.empty()) {
                if (!target.copy(memory_, bytes)) {
                    bsd_error(cpu, bsd_support::bad_address);
                } else {
                    bsd_success(cpu, static_cast<std::uint32_t>(bytes.size()));
                }
                return;
            }
            if ((files_.ensure<&FileGlob::status_flags>(fd) & darwin::open_flag::non_block) != 0) {
                bsd_error(cpu, bsd_support::would_block);
                return;
            }
            const auto attributes = offline_serial_state_.attributes();
            const auto timeout =
                attributes
                    .control_characters[darwin::tty::timeout_deciseconds_index];
            if (timeout == 0) {
                // Without a read timeout, a disconnected character device
                // reports the carrier failure instead of suspending a process
                // forever.
                bsd_error(cpu, darwin::error::io);
                return;
            }
            constexpr std::uint64_t nanoseconds_per_decisecond = 100'000'000ULL;
            const auto deadline = shared_state_->clock.now() +
                                  static_cast<std::uint64_t>(timeout) *
                                      nanoseconds_per_decisecond;
            record_bsd_sleep();
            thread_wait_record(cpu.processor_id()).continuation = PendingSocketRead { fd,
                registers[1], static_cast<std::uint32_t>(size), {}, deadline, std::move(vectors) };
            begin_socket_receive_wait(cpu, WaitKind::SocketRead);
            return;
        }
        const auto baseband_descriptor =
            virtual_descriptor != nullptr &&
            (*virtual_descriptor) == bsd::baseband_device::descriptor_kind;
        const auto readable_socket =
            files_.has<&SocketBackend::host>(fd) || files_.has<&SocketBackend::udp>(fd) ||
            files_.has<&SocketBackend::bpf>(fd) ||
            files_.has<&SocketBackend::control>(fd) ||
            files_.has<&SocketBackend::endpoint>(fd) || baseband_descriptor ||
            socket_defunct(fd) ||
            (virtual_descriptor != nullptr &&
                ((*virtual_descriptor) == "system-event-socket" ||
                    (*virtual_descriptor) == CompassDevice::descriptor_kind ||
                    (*virtual_descriptor) == "route-socket" ||
                    (*virtual_descriptor) ==
                        darwin::network::apple80211_driver::
                            event_descriptor_kind));
        if (readable_socket) {
            if (const auto result = receive_socket_bytes(
                    fd, registers[1], static_cast<std::uint32_t>(size), {}, vectors)) {
                complete_socket_receive(cpu, *result);
                return;
            }
            if ((files_.ensure<&FileGlob::status_flags>(fd) & darwin::open_flag::non_block) != 0) {
                bsd_error(cpu, bsd_support::would_block);
                return;
            }
            // Socket sbwait and BPF reads enter BSD _sleep. Device-specific
            // IOKit waits need their own verified accounting source.
            if (!baseband_descriptor &&
                (virtual_descriptor == nullptr ||
                    (*virtual_descriptor) != darwin::network::
                        apple80211_driver::event_descriptor_kind))
                record_bsd_sleep();
            thread_wait_record(cpu.processor_id()).continuation = PendingSocketRead { fd,
                registers[1], static_cast<std::uint32_t>(size), {}, std::nullopt, std::move(vectors) };
            output_.write(std::string { baseband_descriptor ? "[baseband]"
                                                            : "[network]" } +
                          " read wait pid=" + std::to_string(process_.pid) +
                          " fd=" + std::to_string(fd) +
                          " bytes=" + std::to_string(size) + "\n");
            begin_socket_receive_wait(cpu, WaitKind::SocketRead);
            return;
        }
        std::vector<std::byte> bytes(size);
        if (const auto device = files_.get<&FileGlob::kind>(fd);
            device != nullptr &&
            (*device) == "random") {
            for (auto& byte : bytes) {
                random_state_ ^= random_state_ << 13U;
                random_state_ ^= random_state_ >> 7U;
                random_state_ ^= random_state_ << 17U;
                byte = static_cast<std::byte>(random_state_ & 0xffU);
            }
        } else if (const auto resolver = files_.get<&FileGlob::kind>(fd);
            resolver != nullptr &&
            (*resolver) == "resolver-config") {
            constexpr std::string_view configuration {
                "nameserver 10.0.2.3\n"
            };
            read_offset_lock = files_.ensure<&FileGlob::offset>(fd).lock();
            const auto offset =
                std::min<std::size_t>(files_.ensure<&FileGlob::offset>(fd), configuration.size());
            const auto count =
                std::min<std::size_t>(size, configuration.size() - offset);
            bytes.resize(count);
            const auto begin =
                configuration.begin() + static_cast<std::ptrdiff_t>(offset);
            std::transform(begin, begin + static_cast<std::ptrdiff_t>(count),
                bytes.begin(),
                [](char value) { return static_cast<std::byte>(value); });
            if (vectors.empty())
                files_.ensure<&FileGlob::offset>(fd) = offset + count;
            else
                advance_vector_offset = true;
        } else if (const auto console_device = files_.get<&FileGlob::kind>(fd);
            console_device != nullptr &&
            ((*console_device) == "console" ||
                (*console_device) == bsd::null_device::descriptor_kind)) {
            bytes.clear();
        } else if (const auto file = files_.get<&VnodeBackend::path>(fd);
            file != nullptr) {
            if (auto operation = prepare_file_io(cpu, fd, FileIoOperation::Kind::Read,
                    registers[1], size, std::nullopt, std::move(vectors)))
                wait_for_file_io(cpu, std::move(operation));
            return;
        } else {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        std::size_t transferred = 0;
        const auto copied = target.copy(memory_, bytes, &transferred);
        if (advance_vector_offset)
            files_.ensure<&FileGlob::offset>(fd) += transferred;
        if (!copied) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        bsd_success(cpu, static_cast<std::uint32_t>(bytes.size()));
        return;
    }
    case darwin::syscall::write: {
        auto fd = registers[0];

        if (const auto descriptor = files_.get<&FileGlob::kind>(fd);
            descriptor != nullptr &&
            (*descriptor) == "nexus") {
            if (!reject_guarded_descriptor(cpu, fd, DarwinFileGuard::write))
                bsd_error(cpu, darwin::error::no_such_device_or_address);
            return;
        }
        const auto address = registers[1];
        const auto size = static_cast<std::size_t>(registers[2]);
        if (const auto error = defunct_socket_send_error(fd, 0)) {
            bsd_socket_write_error(cpu, fd, size > bsd_support::maximum_io
                ? bsd_support::invalid_argument : *error);
            return;
        }
        if (files_.has<&SocketBackend::bpf>(fd)) {
            static_cast<void>(write_bpf_bytes(
                cpu, fd, address, static_cast<std::uint32_t>(size)));
            return;
        }
        if (files_.has<&SocketBackend::control>(fd)) {
            if (size > bsd_support::maximum_io) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            const auto bytes = memory_.read_bytes(address, size);
            if (!bytes) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            static_cast<void>(write_kernel_control_socket(cpu, fd, *bytes));
            return;
        }
        if (const auto descriptor = files_.get<&FileGlob::kind>(fd);
            descriptor != nullptr &&
            (*descriptor) == "route-socket") {
            if (size > bsd_support::maximum_io) {
                bsd_error(cpu, darwin::error::invalid_argument);
                return;
            }
            const auto bytes = memory_.read_bytes(address, size);
            if (!bytes) {
                bsd_error(cpu, darwin::error::bad_address);
                return;
            }
            const auto parsed = darwin::route::parse_message(*bytes);
            if (!parsed.message) {
                const auto parse_error =
                    parsed.error ==
                            darwin::route::ParseError::UnsupportedVersion
                        ? darwin::error::protocol_not_supported
                        : (parsed.error ==
                                      darwin::route::ParseError::UnsupportedType
                                  ? darwin::error::operation_not_supported
                                  : darwin::error::invalid_argument);
                bsd_error(cpu, parse_error);
                return;
            }
            auto entry = darwin::route::make_entry(*parsed.message);
            if (!entry) {
                bsd_error(cpu, darwin::error::invalid_argument);
                return;
            }

            const auto query =
                parsed.message->type == darwin::route::message_get ||
                parsed.message->type == darwin::route::message_get_silent;
            std::optional<darwin::route::Entry> queried_entry;
            std::uint32_t route_error =
                !query && process_.effective_uid != 0
                    ? darwin::error::operation_not_permitted
                    : 0U;
            if (query) {
                queried_entry = shared_state_->route_table.lookup(*entry);
                if (!queried_entry) {
                    route_error = darwin::error::no_such_process;
                }
            } else if (route_error == 0) {
                const auto add_or_change =
                    parsed.message->type == darwin::route::message_add ||
                    parsed.message->type == darwin::route::message_change;
                if (add_or_change && entry->interface_name.empty() &&
                    entry->interface_index == 0 &&
                    entry->gateway.size() >= 8U &&
                    std::to_integer<std::uint8_t>(entry->gateway[1]) ==
                        darwin::network::address_family_link) {
                    const auto link_index = static_cast<std::uint16_t>(
                        std::to_integer<std::uint8_t>(entry->gateway[2]) |
                        (static_cast<std::uint16_t>(
                             std::to_integer<std::uint8_t>(entry->gateway[3]))
                            << 8U));
                    const auto name_length = static_cast<std::size_t>(
                        std::to_integer<std::uint8_t>(entry->gateway[5]));
                    if (name_length <= entry->gateway.size() - 8U) {
                        entry->interface_index = link_index;
                        entry->interface_name.assign(
                            reinterpret_cast<const char*>(
                                entry->gateway.data() + 8U),
                            name_length);
                    }
                }

                if (!entry->interface_name.empty() ||
                    entry->interface_index != 0) {
                    std::lock_guard network_lock {
                        shared_state_->network_mutex
                    };
                    if (!entry->interface_name.empty()) {
                        const auto interface =
                            shared_state_->network_interfaces.find(
                                entry->interface_name);
                        if (interface ==
                            shared_state_->network_interfaces.end()) {
                            route_error =
                                darwin::error::no_such_device_or_address;
                        } else if (entry->interface_index != 0 &&
                                   entry->interface_index !=
                                       interface->second.index) {
                            route_error = darwin::error::invalid_argument;
                        } else {
                            entry->interface_index = interface->second.index;
                        }
                    } else {
                        const auto interface = std::find_if(
                            shared_state_->network_interfaces.begin(),
                            shared_state_->network_interfaces.end(),
                            [&](const auto& candidate) {
                                return candidate.second.index ==
                                       entry->interface_index;
                            });
                        if (interface ==
                            shared_state_->network_interfaces.end()) {
                            route_error =
                                darwin::error::no_such_device_or_address;
                        } else {
                            entry->interface_name = interface->first;
                        }
                    }
                }

                const auto gateway_family =
                    entry->gateway.size() >= 2U
                        ? std::to_integer<std::uint8_t>(entry->gateway[1])
                        : darwin::network::address_family_unspecified;
                if (route_error == 0 && add_or_change &&
                    entry->interface_name.empty() &&
                    entry->interface_index == 0 &&
                    (gateway_family == darwin::network::address_family_inet ||
                        gateway_family ==
                            darwin::network::address_family_inet6)) {
                    darwin::route::Entry gateway_query;
                    gateway_query.family =
                        static_cast<std::uint8_t>(gateway_family);
                    gateway_query.destination = entry->gateway;
                    if (const auto route =
                            shared_state_->route_table.lookup_bound_interface(
                                gateway_query)) {
                        entry->interface_name = route->interface_name;
                        entry->interface_index = route->interface_index;
                    }
                }
            }
            if (!query && route_error == 0) {
                switch (shared_state_->route_table.apply(
                    parsed.message->type, *entry)) {
                case darwin::route::ApplyResult::Applied:
                    break;
                case darwin::route::ApplyResult::AlreadyExists:
                    route_error = darwin::error::file_exists;
                    break;
                case darwin::route::ApplyResult::NotFound:
                    route_error = darwin::error::no_such_process;
                    break;
                }
            }

            const auto include_interface =
                (parsed.message->addresses &
                    darwin::route::address_interface) != 0;
            auto response =
                queried_entry
                    ? darwin::route::make_entry_message(*queried_entry,
                          process_.pid, parsed.message->sequence, true,
                          include_interface)
                    : darwin::route::make_response(*bytes, process_.pid,
                          route_error, entry->interface_index);
            if (parsed.message->type == darwin::route::message_get_silent &&
                response.size() >= darwin::route::message_header_size) {
                response[3] =
                    static_cast<std::byte>(darwin::route::message_get);
            }
            const auto silent =
                parsed.message->type == darwin::route::message_get_silent;
            const auto receiver_socket =
                silent && files_.has<&SocketBackend::route>(fd) &&
                        files_.require<&SocketBackend::route>(fd)
                    ? std::optional<std::uint64_t> { files_.require<&SocketBackend::route>(fd)
                              ->identifier }
                    : std::nullopt;
            post_route_message(
                std::move(response), entry->family, receiver_socket);
            output_.write(
                "[network] route pid=" + std::to_string(process_.pid) +
                " type=" + std::to_string(parsed.message->type) +
                " family=" + std::to_string(entry->family) +
                (entry->interface_name.empty()
                        ? std::string { }
                        : " if=" + entry->interface_name) +
                " error=" + std::to_string(route_error) + "\n");
            if (route_error != 0) {
                bsd_error(cpu, route_error);
            } else {
                bsd_success(cpu, static_cast<std::uint32_t>(bytes->size()));
            }
            return;
        }
        if (const auto host = files_.get<&SocketBackend::host>(fd);
            host != nullptr) {
            if (size > bsd_support::maximum_io) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            auto bytes = memory_.read_bytes(address, size);
            if (!bytes) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            const auto nonblocking =
                (files_.ensure<&FileGlob::status_flags>(fd) & darwin::open_flag::non_block) != 0;
            static_cast<void>(send_host_socket_bytes(
                cpu, fd, std::move(*bytes), { }, nonblocking));
            return;
        }
        if (const auto udp = files_.get<&SocketBackend::udp>(fd);
            udp != nullptr) {
            if (size > bsd_support::maximum_io) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            const auto bytes = memory_.read_bytes(address, size);
            if (!bytes) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            const auto sent = (*udp)->send(*bytes);
            if (sent != bsd::VirtualUdpStatus::Success) {
                bsd_socket_write_error(cpu, fd, virtual_udp_error(sent));
            } else {
                bsd_success(cpu, static_cast<std::uint32_t>(bytes->size()));
            }
            return;
        }
        if (const auto endpoint = files_.get<&SocketBackend::endpoint>(fd);
            endpoint != nullptr) {
            if (!(*endpoint).local_write_open() ||
                !(*endpoint).peer_read_open()) {
                bsd_socket_write_error(cpu, fd, darwin::error::broken_pipe);
                return;
            }
            if (size > bsd_support::maximum_io) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            const auto bytes = memory_.read_bytes(address, size);
            if (!bytes) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            if (socket_payload_trace_count_ < 32U) {
                output_.write(
                    "[network] write pid=" + std::to_string(process_.pid) +
                    " fd=" + std::to_string(fd) +
                    " pair=" + std::to_string((*endpoint).pair) +
                    " bytes=" + std::to_string(bytes->size()) + " hex=" +
                    bsd_support::format_payload_prefix(*bytes) + "\n");
                ++socket_payload_trace_count_;
            }
            std::unique_lock socket_lock { shared_state_->socket_mutex };
            const auto queue = (*endpoint).send_queue();
            if (!queue) {
                socket_lock.unlock();
                bsd_socket_write_error(cpu, fd, darwin::error::broken_pipe);
                return;
            }
            auto& destination = queue->bytes;
            destination.insert(destination.end(), bytes->begin(), bytes->end());
            (*endpoint).note_sender(process_.pid);
            if (!bytes->empty())
                queue->events.signal();
            bsd_success(cpu, static_cast<std::uint32_t>(bytes->size()));
            return;
        }
        if (const auto device = files_.get<&FileGlob::kind>(fd);
            device != nullptr &&
            (*device) == bsd::null_device::descriptor_kind) {
            if (size > bsd_support::maximum_io) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            bsd_success(cpu, static_cast<std::uint32_t>(size));
            return;
        }
        if (const auto device = files_.get<&FileGlob::kind>(fd);
            device != nullptr &&
            (*device) == "console") {
            if (size > bsd_support::maximum_io) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            const auto bytes = memory_.read_bytes(address, size);
            if (!bytes) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            output_.write(std::string_view {
                reinterpret_cast<const char*>(bytes->data()), bytes->size() });
            bsd_success(cpu, static_cast<std::uint32_t>(bytes->size()));
            return;
        }
        if (const auto device = files_.get<&FileGlob::kind>(fd);
            device != nullptr &&
            (*device) == bsd::offline_serial_device::descriptor_kind) {
            if (size > bsd_support::maximum_io) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            const auto bytes = memory_.read_bytes(address, size);
            if (!bytes) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            const auto written = offline_serial_state_.write(*bytes);
            bsd_success(cpu, static_cast<std::uint32_t>(written));
            return;
        }
        if (const auto device = files_.get<&FileGlob::kind>(fd);
            device != nullptr &&
            (*device) == bsd::baseband_device::descriptor_kind) {
            if (size > bsd_support::maximum_io) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            if (size == 0) {
                bsd_success(cpu, 0);
                return;
            }
            auto bytes = memory_.read_bytes(address, size);
            if (!bytes) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            if (baseband_io_trace_count_ < maximum_baseband_io_traces) {
                output_.write(
                    "[baseband] write pid=" + std::to_string(process_.pid) +
                    " fd=" + std::to_string(fd) +
                    " bytes=" + std::to_string(bytes->size()) + " hex=" +
                    bsd_support::format_payload_prefix(*bytes) + "\n");
                ++baseband_io_trace_count_;
            }
            const auto endpoint = baseband_open_description(fd);
            if (!endpoint || !endpoint->writable()) {
                if (endpoint && endpoint->transmit_sink_failed())
                    bsd_error(cpu, darwin::error::io);
                else
                    // A profile without a device node has no event that can
                    // make this queue writable.  Report the unavailable
                    // transport immediately.
                    bsd_error(cpu, darwin::error::no_such_device_or_address);
                return;
            }
            const auto written = endpoint->write(*bytes);
            if (written != bytes->size()) {
                bsd_error(cpu, darwin::error::io);
                return;
            }
            bsd_success(cpu, static_cast<std::uint32_t>(written));
            return;
        }
        if (const auto file = files_.get<&VnodeBackend::path>(fd);
            file != nullptr) {
            if (auto operation = prepare_file_io(cpu, fd, FileIoOperation::Kind::Write,
                    address, size))
                wait_for_file_io(cpu, std::move(operation));
            return;
        }
        bsd_error(cpu, bsd_support::bad_file_descriptor);
        return;
    }
    case 41: { // dup
        const auto source = registers[0];
        if (reject_guarded_descriptor(cpu, source, DarwinFileGuard::duplicate))
            return;
        const bool valid = descriptor_valid(source);
        if (!valid) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        const auto destination = allocate_file_descriptor();
        if (!destination) {
            bsd_error(cpu, 24); // EMFILE
            return;
        }
        const auto allocated = *destination;
        files_.duplicate(source, allocated);
        bsd_success(cpu, allocated);
        return;
    }
    case 42: { // pipe: Darwin returns the two descriptors in retval[0:1]
        const auto read_fd = allocate_file_descriptor();
        if (!read_fd) {
            bsd_error(cpu, 24); // EMFILE
            return;
        }
        files_.insert<&FileGlob::kind>(*read_fd, "pipe-read");
        files_.ensure<&FileGlob::status_flags>(*read_fd) = darwin::open_flag::read_only;
        files_.ensure<&FileProc::flags>(*read_fd) = 0;
        const auto write_fd = allocate_file_descriptor();
        if (!write_fd) {
            files_.release(*read_fd);
            bsd_error(cpu, 24);
            return;
        }
        files_.insert<&FileGlob::kind>(*write_fd, "pipe-write");
        files_.ensure<&FileGlob::status_flags>(*write_fd) = darwin::open_flag::write_only;
        files_.ensure<&FileProc::flags>(*write_fd) = 0;
        const auto pair = shared_state_->next_socket_pair++;
        auto endpoints = make_socket_pair_endpoints(pair);
        files_.ensure<&SocketBackend::endpoint>(*read_fd) = std::move(endpoints.first);
        files_.ensure<&SocketBackend::endpoint>(*write_fd) = std::move(endpoints.second);
        output_.write("[network] pipe pid=" + std::to_string(process_.pid) +
                      " pair=" + std::to_string(pair) +
                      " fds=" + std::to_string(*read_fd) + "," +
                      std::to_string(*write_fd) + "\n");
        bsd_success(cpu, *read_fd, *write_fd);
        return;
    }
    case darwin::syscall::memory_synchronize: {
        const auto address = registers[0];
        const auto size = registers[1];
        const auto flags = registers[2];
        constexpr auto sync_modes = darwin::memory_sync_flag::asynchronous |
                                    darwin::memory_sync_flag::synchronous;
        if (address % AddressSpace::page_size != 0 || size == 0 ||
            (flags & sync_modes) == sync_modes) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        // Reclamation and invalidation need a pager policy. Report an ordinary
        // unsupported operation until that policy exists, rather than claiming
        // those effects or routing a recognized syscall through nosys/SIGSYS.
        constexpr auto pager_flags = darwin::memory_sync_flag::invalidate |
                                     darwin::memory_sync_flag::kill_pages |
                                     darwin::memory_sync_flag::deactivate;
        if ((flags & pager_flags) != 0) {
            bsd_error(cpu, darwin::error::operation_not_supported);
            return;
        }
        const auto synchronous = (flags & darwin::memory_sync_flag::asynchronous) == 0;
        const auto request = memory_.prepare_file_mappings_sync(address, size, synchronous);
        if (!request) {
            bsd_error(cpu, darwin::error::no_memory);
        } else if (synchronous) {
            auto operation = std::make_shared<FileIoOperation>();
            operation->kind = FileIoOperation::Kind::MappingSync;
            operation->owner = process_.pid;
            operation->descriptor = 0;
            operation->mapping_sync = *request;
            wait_for_file_io(cpu, std::move(operation));
        } else {
            bsd_success(cpu, 0);
        }
        return;
    }
    case 73: // munmap
        if (registers[1] == 0 ||
            !unmap_memory(cpu, registers[0], registers[1])) {
            bsd_error(cpu, bsd_support::invalid_argument);
        } else {
            bsd_success(cpu, 0);
        }
        return;
    case darwin::syscall::get_descriptor_table_size:
        bsd_success(cpu, file_descriptor_limit());
        return;
    case darwin::syscall::file_descriptor_path_configuration: {
        const auto fd = registers[0];
        const auto virtual_descriptor = files_.get<&FileGlob::kind>(fd);
        const auto valid = descriptor_valid(fd);
        if (!valid) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        const auto terminal =
            (virtual_descriptor != nullptr &&
                ((*virtual_descriptor) == "console" ||
                    (*virtual_descriptor) ==
                        bsd::baseband_device::descriptor_kind ||
                    (*virtual_descriptor) ==
                        bsd::offline_serial_device::descriptor_kind));
        if (terminal &&
            registers[1] ==
                darwin::path_configuration::disabled_control_character) {
            bsd_success(cpu,
                darwin::path_configuration::disabled_control_character_value);
        } else if (files_.has<&VnodeBackend::path>(fd)) {
            if (const auto value = hfs::PathConfiguration::value(registers[1]))
                bsd_success(cpu, *value);
            else
                bsd_error(cpu, bsd_support::invalid_argument);
        } else {
            bsd_error(cpu, bsd_support::invalid_argument);
        }
        return;
    }
    case darwin::syscall::duplicate_to: {
        const auto source = registers[0];
        const auto destination = registers[1];
        if (reject_guarded_descriptor(cpu, source, DarwinFileGuard::duplicate) ||
            (source != destination && reject_guarded_descriptor(cpu, destination, DarwinFileGuard::close)))
            return;
        const bool valid = descriptor_valid(source);
        if (!valid || destination >= file_descriptor_limit()) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        if (source == destination) {
            bsd_success(cpu, destination);
            return;
        }
        // XNU attaches descriptor filters to an fd-table entry. Replacing the
        // destination closes that entry and detaches every associated knote.
        static_cast<void>(release_file_descriptor(destination));
        files_.duplicate(source, destination);
        bsd_success(cpu, destination);
        return;
    }
    case darwin::syscall::fcntl: {
        const auto fd = registers[0];
        const bool valid = descriptor_valid(fd);
        if (!valid) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        if (dispatch_bsd_record_locking(cpu, registers[1]))
            return;
        switch (registers[1]) {
        case darwin::fcntl_command::duplicate_descriptor:
        case darwin::fcntl_command::duplicate_descriptor_close_on_exec: {
            const auto command = registers[1];
            const auto minimum = registers[2];
            const auto limit = file_descriptor_limit();
            if (minimum >= limit) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            std::optional<std::uint32_t> destination;
            for (auto candidate = minimum; candidate < limit;
                 ++candidate) {
                if (!files_.contains(candidate)) {
                    destination = candidate;
                    break;
                }
            }
            if (!destination) {
                bsd_error(cpu, darwin::error::too_many_open_files);
                return;
            }
            // All descriptor types, including BPF and kqueues, already share
            // the dup2 state-copy path. The selected slot is empty here.
            registers[1] = *destination;
            dispatch_bsd_descriptor_memory(cpu, darwin::syscall::duplicate_to);
            registers[1] = command;
            if ((cpu.cpsr() & bsd_support::carry_flag) == 0U) {
                files_.ensure<&FileProc::flags>(*destination) =
                    command ==
                        darwin::fcntl_command::duplicate_descriptor_close_on_exec
                    ? DarwinFileGuard::descriptor_close_on_exec
                    : 0U;
            }
            return;
        }
        case darwin::fcntl_command::get_descriptor_flags:
            bsd_success(cpu, files_.ensure<&FileProc::flags>(fd));
            return;
        case darwin::fcntl_command::set_descriptor_flags:
            if ((registers[2] & 1U) == 0U &&
                reject_guarded_descriptor(cpu, fd, DarwinFileGuard::duplicate))
                return;
            files_.ensure<&FileProc::flags>(fd) = registers[2] &
                (DarwinFileGuard::descriptor_close_on_exec |
                    DarwinFileGuard::descriptor_close_on_fork);
            if (const auto guard = files_.get<&FileProc::guard>(fd);
                guard != nullptr &&
                ((*guard).flags & DarwinFileGuard::close) != 0U) {
                files_.ensure<&FileProc::flags>(fd) |=
                    DarwinFileGuard::descriptor_close_on_fork;
            }
            bsd_success(cpu, 0);
            return;
        case darwin::fcntl_command::get_status_flags:
            bsd_success(
                cpu, files_.has<&FileGlob::status_flags>(fd)
                         ? files_.require<&FileGlob::status_flags>(fd)
                         : (files_.has<&FileGlob::kind>(fd) ? 2U : 0U));
            return;
        case darwin::fcntl_command::set_status_flags:
            if (files_.has<&FileGlob::status_flags>(fd)) {
                const DarwinFileFlags flags { shared_state_->darwin_version };
                files_.ensure<&FileGlob::status_flags>(fd).replace(flags.mutable_status(), registers[2] + 1U);
            }
            bsd_success(cpu, 0);
            return;
        case darwin::fcntl_command::get_protection_class:
        case darwin::fcntl_command::set_protection_class: {
            const auto file = files_.get<&VnodeBackend::path>(fd);
            if (file == nullptr) {
                bsd_error(cpu, darwin::error::bad_file_descriptor);
                return;
            }
            const auto description = ensure_regular_file_open_description(fd);
            const auto metadata = query_hfs_metadata((*file), true, false,
                description ? description->host_descriptor() : -1);
            if (!metadata) {
                bsd_error(cpu, darwin::error::no_entry);
                return;
            }
            if (registers[1] == darwin::fcntl_command::set_protection_class) {
                const auto requested = registers[2];
                // The data volume stores the class as vnode metadata; its
                // bytes remain unencrypted in the host-backed VFS.
                if (requested > 6U && requested != UINT32_MAX) {
                    bsd_error(cpu, darwin::error::invalid_argument);
                    return;
                }
                // XNU authorizes writes to the vnode, not through this open
                // description. In particular, directories are opened read-only
                // even when their owner can change the data protection class.
                const auto write_permission =
                    process_.effective_uid == metadata->owner ? 0200U
                    : process_.effective_gid == metadata->group ? 0020U
                                                               : 0002U;
                if (process_.effective_uid != 0U &&
                    (metadata->mode & write_permission) == 0U) {
                    bsd_error(cpu, darwin::error::bad_file_descriptor);
                    return;
                }
                const std::lock_guard filesystem_lock {
                    shared_state_->filesystem_mutex
                };
                auto& update =
                    shared_state_
                        ->hfs_metadata_overrides[metadata->host_identity];
                update.data_protection_class =
                    requested == UINT32_MAX ? 0U : requested;
                persist_hfs_metadata(*metadata, update);
                bsd_success(cpu, 0);
                return;
            }
            const std::lock_guard filesystem_lock {
                shared_state_->filesystem_mutex
            };
            const auto found = shared_state_->hfs_metadata_overrides.find(
                metadata->host_identity);
            bsd_success(
                cpu, found != shared_state_->hfs_metadata_overrides.end()
                         ? found->second.data_protection_class.value_or(
                               metadata->data_protection_class)
                         : metadata->data_protection_class);
            return;
        }
        case darwin::fcntl_command::set_read_ahead:
        case darwin::fcntl_command::set_no_cache:
            // Host page-cache policy is deliberately not projected into guest
            // semantics. Both commands are advisory and have no visible
            // file-data effect, so accepting the requested Boolean policy is
            // sufficient.
            bsd_success(cpu, 0);
            return;
        case darwin::fcntl_command::add_detached_signatures:
            // F_ADDSIGS lets dyld attach a detached code-signature blob to a
            // vnode before validating mmap'ed pages. iLEmu does not model
            // AMFI/code-signing enforcement, but the kernel ABI still needs to
            // accept a readable fsignatures_t registration record so dyld can
            // continue loading images.
            if (registers[2] == 0 ||
                !memory_.accessible(registers[2], 16, MemoryPermission::Read)) {
                bsd_error(cpu, bsd_support::bad_address);
            } else {
                bsd_success(cpu, 0);
            }
            return;
        case darwin::fcntl_command::add_file_signatures:
            // F_ADDFILESIGS is the corresponding path for a signature stored
            // in the file itself. iOS 4 dyld uses it for the shared cache
            // before issuing shared_region_map_file(). Code-signing
            // enforcement is intentionally outside this compatibility layer;
            // accept the ABI record so the cache can be mapped by the normal
            // shared-region implementation.
            if (registers[2] == 0 ||
                !memory_.accessible(registers[2], 16, MemoryPermission::Read)) {
                bsd_error(cpu, bsd_support::bad_address);
            } else {
                bsd_success(cpu, 0);
            }
            return;
        case darwin::fcntl_command::add_file_signatures_return: {
            if (!(shared_state_->darwin_version >= DarwinGeneration::Ios10)) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            // XNU F_ADDFILESIGS_RETURN consumes a 32-bit fsignatures_t and
            // replaces its first off_t with the CodeDirectory's covered end.
            const auto record = registers[2];
            if (record > std::numeric_limits<std::uint32_t>::max() - 16U) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            const auto file_start = memory_.read64(record);
            const auto blob_start = memory_.read32(record + 8U);
            const auto blob_size = memory_.read32(record + 12U);
            if (!file_start || !blob_start || !blob_size) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            auto descriptor = fd;

            const auto file = files_.get<&VnodeBackend::path>(descriptor);
            if (file == nullptr) {
                bsd_error(cpu, bsd_support::bad_file_descriptor);
                return;
            }
            constexpr std::uint32_t maximum_signature_size = 40U * 1024U * 1024U;
            if (*blob_size > maximum_signature_size) {
                bsd_error(cpu, 7U); // E2BIG
                return;
            }
            std::error_code error;
            const auto file_size = std::filesystem::file_size((*file), error);
            if (error || *file_start > file_size ||
                *blob_start > file_size - *file_start ||
                *blob_size > file_size - *file_start - *blob_start) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            std::vector<std::byte> signature(*blob_size);
            std::ifstream input { (*file), std::ios::binary };
            input.seekg(static_cast<std::streamoff>(*file_start + *blob_start));
            if (!input.read(reinterpret_cast<char*>(signature.data()),
                    static_cast<std::streamsize>(signature.size()))) {
                bsd_error(cpu, 5U); // EIO
                return;
            }
            const auto covered = CodeSignature::covered_end_offset(signature);
            if (!covered || *covered > file_size - *file_start) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            std::array<std::byte, 8> result { };
            for (unsigned i = 0U; i < result.size(); ++i)
                result[i] = static_cast<std::byte>((*covered >> (i * 8U)) & 0xffU);
            if (!memory_.copy_to_user(record, result)) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            bsd_success(cpu, 0);
            return;
        }
        case darwin::fcntl_command::get_path: {
            auto descriptor = fd;

            const auto file = files_.get<&VnodeBackend::path>(descriptor);
            if (file == nullptr || rootfs_.empty()) {
                bsd_error(cpu, bsd_support::bad_file_descriptor);
                return;
            }
            const auto root = rootfs_.lexically_normal();
            const auto host = (*file).lexically_normal();
            std::string guest_path;
            if (host == root) {
                guest_path = "/";
            } else {
                const auto relative = host.lexically_relative(root);
                if (relative.empty() || relative == "." ||
                    *relative.begin() == "..") {
                    bsd_error(cpu, darwin::error::no_entry);
                    return;
                }
                guest_path = "/" + relative.generic_string();
            }
            std::vector<std::byte> bytes(guest_path.size() + 1U);
            std::transform(guest_path.begin(), guest_path.end(), bytes.begin(),
                [](char character) {
                    return static_cast<std::byte>(character);
                });
            if (!memory_.copy_to_user(registers[2], bytes)) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            bsd_success(cpu, 0);
            return;
        }
        default:
            output_.write(
                "[vfs] unsupported fcntl pid=" + std::to_string(process_.pid) +
                " fd=" + std::to_string(fd) +
                " command=" + std::to_string(registers[1]) + "\n");
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
    }
    case darwin::syscall::memory_protect: { // mprotect
        const auto address = registers[0];
        const auto size = registers[1];
        const auto protection = registers[2];
        if ((address & (AddressSpace::page_size - 1U)) != 0 ||
            (size != 0 &&
                size - 1U >
                    std::numeric_limits<std::uint32_t>::max() - address) ||
            (protection & ~7U) != 0) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
        if (size == 0) {
            // XNU passes a zero-length request through mach_vm_protect,
            // which returns KERN_SUCCESS without touching the address space.
            bsd_success(cpu, 0);
            return;
        }
        const bsd_vm::Protection contract { shared_state_->darwin_version };
        const auto result = vm_mig::Protection::execute(memory_, cpu, address,
            size, true, false, contract.normalized_bits(protection));
        if (result != 0U) {
            bsd_error(cpu, result == 2U ? 13U : darwin::error::no_memory);
            return;
        }
        bsd_success(cpu, 0);
        return;
    }
    case darwin::syscall::memory_inherit: { // minherit
        const auto address = registers[0];
        const auto size = registers[1];
        const auto inheritance = registers[2];
        // kern_mman.c delegates to mach_vm_inherit: validate the unsigned
        // policy even for zero length, then clip the wide endpoint to the
        // map bounds (VM_MAP_RANGE_CHECK) without wrapping at 32 bits.
        if (inheritance > static_cast<std::uint32_t>(VmInheritance::None)) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
        const auto clipped_size = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(size, (std::uint64_t { 1 } << 32U) - address));
        if (!memory_.inherit(address, clipped_size,
                static_cast<VmInheritance>(inheritance))) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
        bsd_success(cpu, 0);
        return;
    }
    case darwin::syscall::memory_advise: { // madvise
        const auto address = registers[0];
        const auto size = registers[1];
        const auto advice = registers[2];
        if (advice > darwin::memory_advice::can_reuse) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
        if (size != 0 && !memory_.mapped(address, size)) {
            bsd_error(cpu, darwin::error::no_memory);
            return;
        }
        // XNU's madvise contract is advisory. Keeping resident data is a valid
        // conservative implementation for every supported behavior, including
        // MADV_FREE: its contents may be discarded under pressure, but need not
        // be discarded immediately and the mapping must remain intact.
        bsd_success(cpu, 0);
        return;
    }
    case darwin::syscall::memory_lock:
    case darwin::syscall::memory_unlock: {
        const auto address = registers[0];
        const auto size = registers[1];
        if (size == 0U) {
            bsd_success(cpu, 0);
            return;
        }
        if (size - 1U > std::numeric_limits<std::uint32_t>::max() - address) {
            bsd_error(cpu, number == darwin::syscall::memory_lock
                               ? darwin::error::invalid_argument
                               : darwin::error::no_memory);
            return;
        }
        if (!memory_.mapped(address, size)) {
            bsd_error(cpu, darwin::error::no_memory);
            return;
        }
        // Guest pages are already retained by AddressSpace; wiring and
        // unwiring therefore have no additional address-space side effect.
        bsd_success(cpu, 0);
        return;
    }
    case 197: // mmap
        dispatch_bsd_mmap(cpu);
        return;
    case 266: { // shm_open
        const auto name = memory_.read_c_string(registers[0], 256);
        if (!name) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        auto object_name = *name;
        if (!object_name.empty() && object_name.front() == '/') {
            object_name.erase(object_name.begin());
        }
        // Darwin 8's own notifyd uses "apple.shm.notification_center"
        // without the POSIX-leading slash, so accept both spellings while
        // still rejecting path traversal and hierarchical names.
        if (object_name.empty() || object_name.find('/') != std::string::npos) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        if ((registers[1] & darwin::open_flag::access_mode) ==
            darwin::open_flag::access_mode) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
        constexpr std::uint32_t o_creat = 0x0200U;
        constexpr std::uint32_t o_trunc = 0x0400U;
        constexpr std::uint32_t o_excl = 0x0800U;
        const auto seed_capabilities = object_name ==
                graphics_services_capability_object_name &&
            (registers[1] & o_creat) == 0 &&
            !shared_state_->graphics_services_capability_memory.empty();
        std::filesystem::path backing;
        bool created = false;
        {
            std::lock_guard filesystem_lock { shared_state_->filesystem_mutex };
            const auto existing =
                shared_state_->shared_memory_objects.find(object_name);
            if (existing != shared_state_->shared_memory_objects.end()) {
                if ((registers[1] & (o_creat | o_excl)) == (o_creat | o_excl)) {
                    bsd_error(cpu, 17); // EEXIST
                    return;
                }
                backing = existing->second;
            } else {
                if (((registers[1] & o_creat) == 0 && !seed_capabilities) ||
                    rootfs_.empty()) {
                    bsd_error(cpu, 2); // ENOENT
                    return;
                }
                const auto directory =
                    rootfs_.parent_path() / "runtime" / "shm";
                std::error_code error;
                std::filesystem::create_directories(directory, error);
                if (error) {
                    bsd_error(
                        cpu, error == std::errc::permission_denied ? 13U : 5U);
                    return;
                }
                backing = directory /
                          (std::to_string(
                               shared_state_->next_shared_memory_object++) +
                              ".shm");
                std::ofstream create { backing,
                    std::ios::binary | std::ios::trunc };
                if (!create ||
                    (seed_capabilities &&
                        !create.write(
                            reinterpret_cast<const char*>(
                                shared_state_->graphics_services_capability_memory
                                    .data()),
                            static_cast<std::streamsize>(
                                shared_state_->graphics_services_capability_memory
                                    .size())))) {
                    bsd_error(cpu, 5); // EIO
                    return;
                }
                shared_state_->shared_memory_objects.emplace(
                    object_name, backing);
                shared_state_->volatile_shared_memory_backings.insert(backing);
                created = true;
            }
        }
        if (!created && (registers[1] & o_trunc) != 0) {
            std::error_code error;
            std::filesystem::resize_file(backing, 0, error);
            if (error) {
                bsd_error(cpu, 5);
                return;
            }
        }
        const auto fd = allocate_file_descriptor();
        if (!fd) {
            bsd_error(cpu, 24); // EMFILE
            return;
        }
        files_.ensure<&VnodeBackend::path>(*fd) = backing;
        files_.ensure<&FileGlob::offset>(*fd) = 0;
        const DarwinFileFlags flags { shared_state_->darwin_version };
        files_.ensure<&FileGlob::status_flags>(*fd) = flags.status(registers[1]);
        files_.ensure<&FileProc::flags>(*fd) = 1U; // shm_open always sets UF_EXCLOSE.
        static_cast<void>(ensure_regular_file_open_description(*fd));
        output_.write("[vfs] shm_open " + object_name +
                      " fd=" + std::to_string(*fd) + "\n");
        bsd_success(cpu, *fd);
        return;
    }
    case 267: { // shm_unlink
        const auto name = memory_.read_c_string(registers[0], 256);
        if (!name) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        auto object_name = *name;
        if (!object_name.empty() && object_name.front() == '/') {
            object_name.erase(object_name.begin());
        }
        if (object_name.empty() || object_name.find('/') != std::string::npos) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        bool erased = false;
        {
            std::lock_guard filesystem_lock { shared_state_->filesystem_mutex };
            erased =
                shared_state_->shared_memory_objects.erase(object_name) != 0;
        }
        if (!erased) {
            bsd_error(cpu, 2); // ENOENT
            return;
        }
        // Keep the backing inode until process teardown so descriptors and
        // mappings opened before unlink remain valid, as POSIX requires.
        output_.write("[vfs] shm_unlink " + object_name + "\n");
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
