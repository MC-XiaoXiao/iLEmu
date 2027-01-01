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
#include "posix_shared_memory.hpp"
#include "../mach/vm/protect.hpp"
#include "vm/protection.hpp"
#include "filesystem/hfs_path_configuration.hpp"
#include "filesystem/fsevent_info.hpp"

#include "kernel/baseband_device.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_file_flags.hpp"
#include "foundation/code_signature.hpp"
#include "foundation/file_page_cache.hpp"
#include <kernel/virtual_udp_error.hpp>
#include "kernel/darwin_kqueue_abi.hpp"
#include "network/darwin_network_abi.hpp"
#include "kernel/darwin_resource_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "kernel/kernel_network.hpp"
#include "kernel/null_device.hpp"
#include "kernel/offline_serial_device.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iterator>
#include <limits>
#include <map>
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

    struct SignatureKey {
        GuestFileGeneration generation;
        std::uint64_t offset;
        std::uint32_t length;
        auto operator<=>(const SignatureKey&) const = default;
    };

    struct SignatureResult {
        std::optional<std::uint64_t> covered;
        bool io_error {};
    };

    std::optional<SignatureResult> signature_coverage(int fd, const SignatureKey& key, bool cache_only)
    {
        // Serialize cold reads of the same blob. Unrelated vnodes can progress
        // independently. Bound both positive and malformed-directory entries.
        struct Shard {
            std::mutex mutex;
            std::map<SignatureKey, SignatureResult> results;
            std::deque<decltype(results)::iterator> order;
        };
        static std::array<Shard, 16> shards;
        auto& shard = shards[key.generation.inode % shards.size()];
        std::unique_lock lock { shard.mutex, std::defer_lock };
        if (cache_only) {
            if (!lock.try_lock())
                return std::nullopt;
        } else {
            lock.lock();
        }
        if (const auto it = shard.results.find(key); it != shard.results.end())
            return it->second;
        if (cache_only)
            return std::nullopt;

        std::vector<std::byte> bytes(key.length);
        for (std::size_t done = 0; done < bytes.size();) {
            const auto n = ::pread(fd, bytes.data() + done, bytes.size() - done,
                static_cast<off_t>(key.offset + done));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return SignatureResult { {}, true };
            done += static_cast<std::size_t>(n);
        }
        // Never publish a partial read or a result spanning two generations.
        if (file_descriptor_generation(fd) != key.generation)
            return SignatureResult { {}, true };
        const SignatureResult result { CodeSignature::covered_end_offset(bytes) };
        if (shard.order.size() == 256) {
            shard.results.erase(shard.order.front());
            shard.order.pop_front();
        }
        shard.order.push_back(shard.results.emplace(key, result).first);
        return result;
    }

} // namespace

bool CompatibilityKernel::dispatch_file_signature_coverage(Cpu& cpu, bool cache_only)
{
    const auto& registers = cpu.registers();
    const auto fd = registers[0];
    if (!(shared_state_->darwin_version >= DarwinGeneration::Ios10)) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }
    // XNU F_ADDFILESIGS_RETURN consumes a 32-bit fsignatures_t and
    // replaces its first off_t with the CodeDirectory's covered end.
    const auto record = registers[2];
    if (record > std::numeric_limits<std::uint32_t>::max() - 16U) {
        bsd_error(cpu, bsd_support::bad_address);
        return true;
    }
    const auto file_start = memory_.read64(record);
    const auto blob_start = memory_.read32(record + 8U);
    const auto blob_size = memory_.read32(record + 12U);
    if (!file_start || !blob_start || !blob_size) {
        bsd_error(cpu, bsd_support::bad_address);
        return true;
    }
    auto descriptor = fd;
    if (const auto duplicate = duplicated_descriptors_.find(fd);
        duplicate != duplicated_descriptors_.end())
        descriptor = duplicate->second;
    const auto file = file_descriptors_.find(descriptor);
    if (file == file_descriptors_.end()) {
        bsd_error(cpu, bsd_support::bad_file_descriptor);
        return true;
    }
    constexpr std::uint32_t maximum_signature_size = 40U * 1024U * 1024U;
    if (*blob_size > maximum_signature_size) {
        bsd_error(cpu, 7U); // E2BIG
        return true;
    }
    // Use the open vnode across dup, rename and replacement. Positional
    // reads leave the guest's shared file position untouched.
    if (cache_only && !regular_file_open_descriptions_.contains(descriptor))
        return false;
    const auto description = ensure_regular_file_open_description(descriptor);
    const auto host = description && description->is_regular_file()
        ? description->host_descriptor() : -1;
    const auto generation = file_descriptor_generation(host);
    const auto file_size = generation ? generation->file_size : 0;
    if (!generation || *file_start > file_size ||
        *blob_start > file_size - *file_start ||
        *blob_size > file_size - *file_start - *blob_start) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }
    const auto coverage = signature_coverage(host,
        { *generation, *file_start + *blob_start, *blob_size }, cache_only);
    if (!coverage)
        return false;
    const auto& [covered, io_error] = *coverage;
    if (io_error) {
        bsd_error(cpu, 5U); // EIO
        return true;
    }
    if (!covered || *covered > file_size - *file_start) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return true;
    }
    std::array<std::byte, 8> result { };
    for (unsigned i = 0U; i < result.size(); ++i)
        result[i] = static_cast<std::byte>((*covered >> (i * 8U)) & 0xffU);
    if (!memory_.copy_to_user(record, result)) {
        bsd_error(cpu, bsd_support::bad_address);
        return true;
    }
    bsd_success(cpu, 0);
    return true;
}

void CompatibilityKernel::dispatch_bsd_descriptor_memory(
    Cpu& cpu, std::uint32_t number, bool thread_only)
{
    const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
    if (!thread_only)
        service_completed_file_renames();
    if (!thread_only && !shared_state_->file_io.empty()) {
        switch (number) {
        case darwin::syscall::read:
        case darwin::syscall::read_vector:
        case 197: // mmap checks the pinned vnode and replacement mode.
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
    if (!thread_only && shared_state_->filesystem_renames_pending.load(std::memory_order_acquire) != 0) {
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
                if (const auto duplicate = duplicated_descriptors_.find(fd);
                    duplicate != duplicated_descriptors_.end())
                    fd = duplicate->second;
                return file_descriptors_.contains(fd) &&
                       !regular_file_open_descriptions_.contains(fd);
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
        if (const auto duplicate = duplicated_descriptors_.find(fd);
            duplicate != duplicated_descriptors_.end()) {
            fd = duplicate->second;
        }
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
            const auto flags = file_status_flags_.find(fd);
            if ((!file_descriptors_.contains(fd) && !virtual_descriptors_.contains(fd) && fd != 0) ||
                (flags != file_status_flags_.end() && (flags->second & 3U) == darwin::open_flag::write_only)) {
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
        const auto virtual_descriptor = virtual_descriptors_.find(fd);
        if (const auto subscription = fsevent_descriptors_.find(fd);
            subscription != fsevent_descriptors_.end()) {
            auto read = subscription->second->begin_read();
            if (!read) {
                bsd_error(cpu, bsd_support::would_block);
                return;
            }
            if (read_fsevents(cpu, read, registers[1],
                    static_cast<std::uint32_t>(size), vectors))
                return;
            // fmod_watch sleeps even with FNONBLOCK; FIONBIO is a no-op in
            // XNU's fseventsf_ioctl. Keep the real blocking device contract.
            record_bsd_sleep();
            pending_socket_reads_[cpu.processor_id()] = PendingSocketRead {fd,
                registers[1], static_cast<std::uint32_t>(size), {},
                cpu.processor_id(), {}, std::move(vectors), std::move(read)};
            process_.waiting_for_events = true;
            cpu.halt(Dynarmic::HaltReason::UserDefined5);
            return;
        }
        if (virtual_descriptor != virtual_descriptors_.end() &&
            virtual_descriptor->second == "fsevents-device") {
            bsd_error(cpu, (file_status_flags_[fd] &
                darwin::open_flag::access_mode) == darwin::open_flag::write_only
                ? darwin::error::bad_file_descriptor : darwin::error::io);
            return;
        }
        if (virtual_descriptor != virtual_descriptors_.end() &&
            virtual_descriptor->second == "nexus") {
            bsd_error(cpu, darwin::error::no_such_device_or_address);
            return;
        }
        const auto offline_serial_descriptor =
            virtual_descriptor != virtual_descriptors_.end() &&
            virtual_descriptor->second ==
                bsd::offline_serial_device::descriptor_kind;
        if (offline_serial_descriptor) {
            if (size == 0) {
                bsd_success(cpu, 0);
                return;
            }
            if (auto bytes = shared_state_->offline_serial->read(size); !bytes.empty()) {
                if (!target.copy(memory_, bytes)) {
                    bsd_error(cpu, bsd_support::bad_address);
                } else {
                    bsd_success(cpu, static_cast<std::uint32_t>(bytes.size()));
                }
                return;
            }
            if ((file_status_flags_[fd] & darwin::open_flag::non_block) != 0) {
                bsd_error(cpu, bsd_support::would_block);
                return;
            }
            const auto attributes = shared_state_->offline_serial->attributes();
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
            pending_socket_reads_[cpu.processor_id()] = PendingSocketRead { fd,
                registers[1], static_cast<std::uint32_t>(size), {},
                cpu.processor_id(), deadline, std::move(vectors) };
            process_.waiting_for_events = true;
            cpu.halt(Dynarmic::HaltReason::UserDefined5);
            return;
        }
        const auto baseband_descriptor =
            virtual_descriptor != virtual_descriptors_.end() &&
            virtual_descriptor->second == bsd::baseband_device::descriptor_kind;
        const auto readable_socket =
            host_sockets_.contains(fd) || virtual_udp_sockets_.contains(fd) ||
            bpf_descriptors_.contains(fd) ||
            kernel_control_endpoints_.contains(fd) ||
            socket_pair_endpoints_.contains(fd) || baseband_descriptor ||
            socket_defunct(fd) ||
            (virtual_descriptor != virtual_descriptors_.end() &&
                (virtual_descriptor->second == "system-event-socket" ||
                    virtual_descriptor->second == CompassDevice::descriptor_kind ||
                    virtual_descriptor->second == "route-socket" ||
                    virtual_descriptor->second ==
                        darwin::network::apple80211_driver::
                            event_descriptor_kind));
        if (readable_socket) {
            if (receive_socket_bytes(
                    cpu, fd, registers[1], static_cast<std::uint32_t>(size), {}, vectors)) {
                return;
            }
            if ((file_status_flags_[fd] & darwin::open_flag::non_block) != 0) {
                bsd_error(cpu, bsd_support::would_block);
                return;
            }
            // Socket sbwait and BPF reads enter BSD _sleep. Device-specific
            // IOKit waits need their own verified accounting source.
            if (!baseband_descriptor &&
                (virtual_descriptor == virtual_descriptors_.end() ||
                    virtual_descriptor->second != darwin::network::
                        apple80211_driver::event_descriptor_kind))
                record_bsd_sleep();
            pending_socket_reads_[cpu.processor_id()] = PendingSocketRead { fd,
                registers[1], static_cast<std::uint32_t>(size), {},
                cpu.processor_id(), std::nullopt, std::move(vectors) };
            process_.waiting_for_events = true;
            output_.write(std::string { baseband_descriptor ? "[baseband]"
                                                            : "[network]" } +
                          " read wait pid=" + std::to_string(process_.pid) +
                          " fd=" + std::to_string(fd) +
                          " bytes=" + std::to_string(size) + "\n");
            cpu.halt(Dynarmic::HaltReason::UserDefined5);
            return;
        }
        std::vector<std::byte> bytes(size);
        if (const auto device = virtual_descriptors_.find(fd);
            device != virtual_descriptors_.end() &&
            device->second == "random") {
            for (auto& byte : bytes) {
                random_state_ ^= random_state_ << 13U;
                random_state_ ^= random_state_ >> 7U;
                random_state_ ^= random_state_ << 17U;
                byte = static_cast<std::byte>(random_state_ & 0xffU);
            }
        } else if (const auto resolver = virtual_descriptors_.find(fd);
            resolver != virtual_descriptors_.end() &&
            resolver->second == "resolver-config") {
            constexpr std::string_view configuration {
                "nameserver 10.0.2.3\n"
            };
            read_offset_lock = file_offsets_[fd].lock();
            const auto offset =
                std::min<std::size_t>(file_offsets_[fd], configuration.size());
            const auto count =
                std::min<std::size_t>(size, configuration.size() - offset);
            bytes.resize(count);
            const auto begin =
                configuration.begin() + static_cast<std::ptrdiff_t>(offset);
            std::transform(begin, begin + static_cast<std::ptrdiff_t>(count),
                bytes.begin(),
                [](char value) { return static_cast<std::byte>(value); });
            if (vectors.empty())
                file_offsets_[fd] = offset + count;
            else
                advance_vector_offset = true;
        } else if (const auto console_device = virtual_descriptors_.find(fd);
            console_device != virtual_descriptors_.end() &&
            (console_device->second == "console" ||
                console_device->second == bsd::null_device::descriptor_kind)) {
            bytes.clear();
        } else if (const auto file = file_descriptors_.find(fd);
            file != file_descriptors_.end()) {
            const auto description = regular_file_open_descriptions_.find(fd);
            if (description != regular_file_open_descriptions_.end() &&
                description->second->posix_shared_memory) {
                bsd_error(cpu, darwin::error::not_supported);
                return;
            }
            if (auto operation = prepare_file_io(cpu, fd, FileIoOperation::Kind::Read,
                    registers[1], size, std::nullopt, std::move(vectors)))
                wait_for_file_io(cpu, std::move(operation));
            return;
        } else if (fd == 0) {
            bytes.clear(); // terminal input currently presents non-blocking EOF
        } else {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        std::size_t transferred = 0;
        const auto copied = target.copy(memory_, bytes, &transferred);
        if (advance_vector_offset)
            file_offsets_[fd] += transferred;
        if (!copied) {
            bsd_error(cpu, bsd_support::bad_address);
            return;
        }
        bsd_success(cpu, static_cast<std::uint32_t>(bytes.size()));
        return;
    }
    case darwin::syscall::write: {
        auto fd = registers[0];
        if (const auto duplicate = duplicated_descriptors_.find(fd);
            duplicate != duplicated_descriptors_.end()) {
            fd = duplicate->second;
        }
        if (const auto descriptor = virtual_descriptors_.find(fd);
            descriptor != virtual_descriptors_.end() &&
            (descriptor->second == "fsevents-device" ||
                descriptor->second == "fsevents-stream")) {
            bsd_error(cpu, (file_status_flags_[fd] &
                darwin::open_flag::access_mode) == darwin::open_flag::read_only
                ? darwin::error::bad_file_descriptor
                : descriptor->second == "fsevents-stream"
                ? darwin::error::io : darwin::error::not_supported);
            return;
        }
        if (const auto descriptor = virtual_descriptors_.find(fd);
            descriptor != virtual_descriptors_.end() &&
            descriptor->second == "nexus") {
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
        if (bpf_descriptors_.contains(fd)) {
            static_cast<void>(write_bpf_bytes(
                cpu, fd, address, static_cast<std::uint32_t>(size)));
            return;
        }
        if (kernel_control_endpoints_.contains(fd)) {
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
        if (const auto descriptor = virtual_descriptors_.find(fd);
            descriptor != virtual_descriptors_.end() &&
            descriptor->second == "route-socket") {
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

            // XNU returns both RTAX_IFP and RTAX_IFA when either is
            // requested. Use the selected route's interface, not the
            // (usually empty) sockaddr_dl in the reachability query.
            constexpr auto interface_fields =
                darwin::route::address_interface |
                darwin::route::address_interface_address;
            const auto interface =
                queried_entry && (parsed.message->addresses & interface_fields)
                    ? network_interface_snapshot(queried_entry->interface_name)
                    : std::nullopt;
            auto response =
                queried_entry
                    ? darwin::route::make_entry_message(*queried_entry,
                          process_.pid, parsed.message->sequence, true,
                          interface ? &*interface : nullptr)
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
                silent && route_socket_states_.contains(fd) &&
                        route_socket_states_.at(fd)
                    ? std::optional<std::uint64_t> { route_socket_states_
                              .at(fd)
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
            // rtsock.c queues silent lookup errors in rtm_errno. The
            // write itself succeeded once the reply reached this socket.
            if (route_error != 0 && !silent) {
                bsd_error(cpu, route_error);
            } else {
                bsd_success(cpu, static_cast<std::uint32_t>(bytes->size()));
            }
            return;
        }
        if (const auto host = host_sockets_.find(fd);
            host != host_sockets_.end()) {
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
                (file_status_flags_[fd] & darwin::open_flag::non_block) != 0;
            static_cast<void>(send_host_socket_bytes(
                cpu, fd, std::move(*bytes), { }, nonblocking));
            return;
        }
        if (const auto udp = virtual_udp_sockets_.find(fd);
            udp != virtual_udp_sockets_.end()) {
            if (size > bsd_support::maximum_io) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            const auto bytes = memory_.read_bytes(address, size);
            if (!bytes) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            const auto sent = udp->second->send(*bytes);
            if (sent != bsd::VirtualUdpStatus::Success) {
                bsd_socket_write_error(cpu, fd, virtual_udp_error(sent));
            } else {
                shared_state_->note_io_event_transition();
                bsd_success(cpu, static_cast<std::uint32_t>(bytes->size()));
            }
            return;
        }
        if (const auto endpoint = socket_pair_endpoints_.find(fd);
            endpoint != socket_pair_endpoints_.end()) {
            if (!endpoint->second.local_write_open() ||
                !endpoint->second.peer_read_open()) {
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
                    " pair=" + std::to_string(endpoint->second.pair) +
                    " bytes=" + std::to_string(bytes->size()) + " hex=" +
                    bsd_support::format_payload_prefix(*bytes) + "\n");
                ++socket_payload_trace_count_;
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
        if (const auto device = virtual_descriptors_.find(fd);
            device != virtual_descriptors_.end() &&
            device->second == bsd::null_device::descriptor_kind) {
            if (size > bsd_support::maximum_io) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            bsd_success(cpu, static_cast<std::uint32_t>(size));
            return;
        }
        if (const auto device = virtual_descriptors_.find(fd);
            device != virtual_descriptors_.end() &&
            device->second == "console") {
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
        if (const auto device = virtual_descriptors_.find(fd);
            device != virtual_descriptors_.end() &&
            device->second == bsd::offline_serial_device::descriptor_kind) {
            if (size > bsd_support::maximum_io) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            const auto bytes = memory_.read_bytes(address, size);
            if (!bytes) {
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            const auto written = shared_state_->offline_serial->write(*bytes);
            if (shared_state_->offline_serial->pending_bytes() != 0)
                shared_state_->note_io_event_transition();
            bsd_success(cpu, static_cast<std::uint32_t>(written));
            return;
        }
        if (const auto device = virtual_descriptors_.find(fd);
            device != virtual_descriptors_.end() &&
            device->second == bsd::baseband_device::descriptor_kind) {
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
            // An offline response may have a future ready time. Readers in
            // other tasks must re-arm their deadline even before it matures.
            shared_state_->note_io_event_transition();
            bsd_success(cpu, static_cast<std::uint32_t>(written));
            return;
        }
        if (const auto file = file_descriptors_.find(fd);
            file != file_descriptors_.end()) {
            const auto description = regular_file_open_descriptions_.find(fd);
            if (description != regular_file_open_descriptions_.end() &&
                description->second->posix_shared_memory) {
                bsd_error(cpu, darwin::error::not_supported);
                return;
            }
            if (auto operation = prepare_file_io(cpu, fd, FileIoOperation::Kind::Write,
                    address, size))
                wait_for_file_io(cpu, std::move(operation));
            return;
        }
        if (fd != 1 && fd != 2) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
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
        output_.write(std::string_view {
            reinterpret_cast<const char*>(bytes->data()), bytes->size() });
        bsd_success(cpu, static_cast<std::uint32_t>(bytes->size()));
        return;
    }
    case 41: { // dup
        const auto source = registers[0];
        if (reject_guarded_descriptor(cpu, source, DarwinFileGuard::duplicate))
            return;
        const bool valid = source <= 2 || file_descriptors_.contains(source) ||
                           virtual_descriptors_.contains(source) ||
                           duplicated_descriptors_.contains(source);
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
        if (const auto file = file_descriptors_.find(source);
            file != file_descriptors_.end()) {
            file_descriptors_.emplace(allocated, file->second);
            file_offsets_[allocated] = file_offsets_[source];
            file_status_flags_[allocated] = file_status_flags_[source];
            if (const auto description =
                    regular_file_open_descriptions_.find(source);
                description != regular_file_open_descriptions_.end()) {
                regular_file_open_descriptions_[allocated] =
                    description->second;
            }
            if (const auto block = virtual_block_descriptors_.find(source);
                block != virtual_block_descriptors_.end()) {
                virtual_block_descriptors_[allocated] = block->second;
            }
        } else if (const auto device = virtual_descriptors_.find(source);
            device != virtual_descriptors_.end()) {
            virtual_descriptors_.emplace(allocated, device->second);
            if (const auto offset = file_offsets_.find(source);
                offset != file_offsets_.end()) {
                file_offsets_[allocated] = offset->second;
            }
            if (const auto host = host_sockets_.find(source);
                host != host_sockets_.end()) {
                auto copied = host->second;
                host_sockets_[allocated] = std::move(copied);
                ++host_sockets_generation_;
            }
            if (const auto socket = virtual_udp_sockets_.find(source);
                socket != virtual_udp_sockets_.end()) {
                auto copied = socket->second;
                virtual_udp_sockets_[allocated] = std::move(copied);
            }
            if (const auto socket = isolated_stream_sockets_.find(source);
                socket != isolated_stream_sockets_.end()) {
                auto copied = socket->second;
                isolated_stream_sockets_[allocated] = std::move(copied);
            }
            if (const auto control = kernel_control_endpoints_.find(source);
                control != kernel_control_endpoints_.end()) {
                auto copied = control->second;
                kernel_control_endpoints_[allocated] = std::move(copied);
            }
            if (const auto flags = file_status_flags_.find(source);
                flags != file_status_flags_.end()) {
                file_status_flags_[allocated] = flags->second;
            }
            if (const auto options = socket_options_.find(source);
                options != socket_options_.end()) {
                auto copied = options->second;
                socket_options_[allocated] = std::move(copied);
            }
            if (const auto bound = bound_socket_names_.find(source);
                bound != bound_socket_names_.end()) {
                bound_socket_names_[allocated] = bound->second;
            }
            if (listening_sockets_.contains(source)) {
                listening_sockets_.insert(allocated);
            }
            if (const auto endpoint = socket_pair_endpoints_.find(source);
                endpoint != socket_pair_endpoints_.end()) {
                auto copied = endpoint->second;
                socket_pair_endpoints_[allocated] = std::move(copied);
            }
            if (const auto listener = unix_listener_states_.find(source);
                listener != unix_listener_states_.end()) {
                auto copied = listener->second;
                unix_listener_states_[allocated] = std::move(copied);
            }
            if (const auto socket = system_event_sockets_.find(source);
                socket != system_event_sockets_.end()) {
                system_event_sockets_[allocated] = socket->second;
            }
            if (const auto stream = wifi_driver_event_streams_.find(source);
                stream != wifi_driver_event_streams_.end()) {
                auto copied = stream->second;
                wifi_driver_event_streams_[allocated] = std::move(copied);
            }
            if (const auto state = route_socket_states_.find(source);
                state != route_socket_states_.end()) {
                route_socket_states_[allocated] = state->second;
            }
            if (const auto bpf = bpf_descriptors_.find(source);
                bpf != bpf_descriptors_.end()) {
                bpf_descriptors_[allocated] = bpf->second;
            }
            if (const auto policy = network_policy_descriptors_.find(source);
                policy != network_policy_descriptors_.end()) {
                auto copied = policy->second;
                network_policy_descriptors_[allocated] = std::move(copied);
            }
            if (const auto stream = fsevent_descriptors_.find(source);
                stream != fsevent_descriptors_.end()) {
                auto copied = stream->second;
                fsevent_descriptors_[allocated] = std::move(copied);
            }
            if (const auto nexus = nexus_controllers_.find(source);
                nexus != nexus_controllers_.end())
                nexus_controllers_[allocated] = nexus->second;
        } else {
            const auto original = duplicated_descriptors_.contains(source)
                                      ? duplicated_descriptors_.at(source)
                                      : source;
            duplicated_descriptors_.emplace(allocated, original);
        }
        if (const auto reset = bluetooth_reset_open_descriptions_.find(source);
            reset != bluetooth_reset_open_descriptions_.end())
            bluetooth_reset_open_descriptions_[allocated] = reset->second;
        if (const auto baseband = baseband_open_description(source)) {
            // A dup retains the same open description. Keep a direct descriptor
            // entry as well so poll/select and later descriptor passing do not
            // need to interpret a string kind as a transport session.
            baseband_open_descriptions_[allocated] = baseband;
            virtual_descriptors_[allocated] =
                bsd::baseband_device::descriptor_kind;
            if (!file_status_flags_.contains(source))
                file_status_flags_[source] = darwin::open_flag::read_write;
            file_status_flags_[allocated] = file_status_flags_[source];
            duplicated_descriptors_.erase(allocated);
        }
        if (const auto semaphore = posix_semaphore_descriptors_.find(source);
            semaphore != posix_semaphore_descriptors_.end()) {
            posix_semaphore_descriptors_[allocated] = semaphore->second;
        }
        copy_kqueue_descriptor_state(source, allocated);
        bsd_success(cpu, allocated);
        return;
    }
    case 42: { // pipe: Darwin returns the two descriptors in retval[0:1]
        const auto read_fd = allocate_file_descriptor();
        if (!read_fd) {
            bsd_error(cpu, 24); // EMFILE
            return;
        }
        virtual_descriptors_.emplace(*read_fd, "pipe-read");
        file_status_flags_[*read_fd] = darwin::open_flag::read_only;
        descriptor_flags_[*read_fd] = 0;
        const auto write_fd = allocate_file_descriptor();
        if (!write_fd) {
            virtual_descriptors_.erase(*read_fd);
            file_status_flags_.erase(*read_fd);
            descriptor_flags_.erase(*read_fd);
            bsd_error(cpu, 24);
            return;
        }
        virtual_descriptors_.emplace(*write_fd, "pipe-write");
        file_status_flags_[*write_fd] = darwin::open_flag::write_only;
        descriptor_flags_[*write_fd] = 0;
        const auto pair = shared_state_->next_socket_pair++;
        auto endpoints = make_socket_pair_endpoints(pair, darwin::socket::stream,
            shared_state_->io_object_generation);
        socket_pair_endpoints_[*read_fd] = std::move(endpoints.first);
        socket_pair_endpoints_[*write_fd] = std::move(endpoints.second);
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
        const auto virtual_descriptor = virtual_descriptors_.find(fd);
        const auto valid = fd <= 2 || file_descriptors_.contains(fd) ||
                           virtual_descriptor != virtual_descriptors_.end() ||
                           duplicated_descriptors_.contains(fd);
        if (!valid) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        const auto terminal =
            fd <= 2 ||
            (virtual_descriptor != virtual_descriptors_.end() &&
                (virtual_descriptor->second == "console" ||
                    virtual_descriptor->second ==
                        bsd::baseband_device::descriptor_kind ||
                    virtual_descriptor->second ==
                        bsd::offline_serial_device::descriptor_kind));
        if (terminal &&
            registers[1] ==
                darwin::path_configuration::disabled_control_character) {
            bsd_success(cpu,
                darwin::path_configuration::disabled_control_character_value);
        } else if (file_descriptors_.contains(fd)) {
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
        const bool valid = source <= 2 || file_descriptors_.contains(source) ||
                           virtual_descriptors_.contains(source) ||
                           duplicated_descriptors_.contains(source);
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
        // Inline admission pins an empty destination under the task lock.
        if (!thread_only)
            static_cast<void>(release_file_descriptor(destination));
        if (const auto file = file_descriptors_.find(source);
            file != file_descriptors_.end()) {
            file_descriptors_[destination] = file->second;
            file_offsets_[destination] = file_offsets_[source];
            file_status_flags_[destination] = file_status_flags_[source];
            if (const auto description =
                    regular_file_open_descriptions_.find(source);
                description != regular_file_open_descriptions_.end()) {
                regular_file_open_descriptions_[destination] =
                    description->second;
            }
            if (const auto block = virtual_block_descriptors_.find(source);
                block != virtual_block_descriptors_.end()) {
                virtual_block_descriptors_[destination] = block->second;
            }
        } else if (const auto device = virtual_descriptors_.find(source);
            device != virtual_descriptors_.end()) {
            virtual_descriptors_[destination] = device->second;
            if (const auto offset = file_offsets_.find(source);
                offset != file_offsets_.end()) {
                file_offsets_[destination] = offset->second;
            }
            if (const auto host = host_sockets_.find(source);
                host != host_sockets_.end()) {
                auto copied = host->second;
                host_sockets_[destination] = std::move(copied);
                ++host_sockets_generation_;
            }
            if (const auto socket = virtual_udp_sockets_.find(source);
                socket != virtual_udp_sockets_.end()) {
                auto copied = socket->second;
                virtual_udp_sockets_[destination] = std::move(copied);
            }
            if (const auto socket = isolated_stream_sockets_.find(source);
                socket != isolated_stream_sockets_.end()) {
                auto copied = socket->second;
                isolated_stream_sockets_[destination] = std::move(copied);
            }
            if (const auto control = kernel_control_endpoints_.find(source);
                control != kernel_control_endpoints_.end()) {
                auto copied = control->second;
                kernel_control_endpoints_[destination] = std::move(copied);
            }
            if (const auto flags = file_status_flags_.find(source);
                flags != file_status_flags_.end()) {
                file_status_flags_[destination] = flags->second;
            }
            if (const auto options = socket_options_.find(source);
                options != socket_options_.end()) {
                auto copied = options->second;
                socket_options_[destination] = std::move(copied);
            }
            if (const auto bound = bound_socket_names_.find(source);
                bound != bound_socket_names_.end()) {
                bound_socket_names_[destination] = bound->second;
            }
            if (listening_sockets_.contains(source)) {
                listening_sockets_.insert(destination);
            }
            if (const auto endpoint = socket_pair_endpoints_.find(source);
                endpoint != socket_pair_endpoints_.end()) {
                auto copied = endpoint->second;
                socket_pair_endpoints_[destination] = std::move(copied);
            }
            if (const auto listener = unix_listener_states_.find(source);
                listener != unix_listener_states_.end()) {
                auto copied = listener->second;
                unix_listener_states_[destination] = std::move(copied);
            }
            if (const auto socket = system_event_sockets_.find(source);
                socket != system_event_sockets_.end()) {
                system_event_sockets_[destination] = socket->second;
            }
            if (const auto state = route_socket_states_.find(source);
                state != route_socket_states_.end()) {
                route_socket_states_[destination] = state->second;
            }
            if (const auto bpf = bpf_descriptors_.find(source);
                bpf != bpf_descriptors_.end()) {
                bpf_descriptors_[destination] = bpf->second;
            }
            if (const auto policy = network_policy_descriptors_.find(source);
                policy != network_policy_descriptors_.end()) {
                auto copied = policy->second;
                network_policy_descriptors_[destination] = std::move(copied);
            }
            if (const auto stream = fsevent_descriptors_.find(source);
                stream != fsevent_descriptors_.end()) {
                auto copied = stream->second;
                fsevent_descriptors_[destination] = std::move(copied);
            }
            if (const auto nexus = nexus_controllers_.find(source);
                nexus != nexus_controllers_.end())
                nexus_controllers_[destination] = nexus->second;
            if (const auto event_stream =
                    wifi_driver_event_streams_.find(source);
                event_stream != wifi_driver_event_streams_.end()) {
                auto copied = event_stream->second;
                wifi_driver_event_streams_[destination] = std::move(copied);
            }
        } else {
            const auto original = duplicated_descriptors_.contains(source)
                ? duplicated_descriptors_.at(source)
                : source;
            duplicated_descriptors_[destination] = original;
        }
        if (const auto reset = bluetooth_reset_open_descriptions_.find(source);
            reset != bluetooth_reset_open_descriptions_.end())
            bluetooth_reset_open_descriptions_[destination] = reset->second;
        if (const auto baseband = baseband_open_description(source)) {
            baseband_open_descriptions_[destination] = baseband;
            virtual_descriptors_[destination] =
                bsd::baseband_device::descriptor_kind;
            if (!file_status_flags_.contains(source))
                file_status_flags_[source] = darwin::open_flag::read_write;
            file_status_flags_[destination] = file_status_flags_[source];
            duplicated_descriptors_.erase(destination);
        }
        if (const auto semaphore = posix_semaphore_descriptors_.find(source);
            semaphore != posix_semaphore_descriptors_.end()) {
            posix_semaphore_descriptors_[destination] = semaphore->second;
        }
        copy_kqueue_descriptor_state(source, destination);
        bsd_success(cpu, destination);
        return;
    }
    case darwin::syscall::fcntl: {
        const auto fd = registers[0];
        const bool valid = fd <= 2 || file_descriptors_.contains(fd) ||
                           virtual_descriptors_.contains(fd) ||
                           duplicated_descriptors_.contains(fd);
        if (!valid) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }
        if (!thread_only && dispatch_bsd_record_locking(cpu, registers[1]))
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
            for (auto candidate = std::max(minimum, 3U); candidate < limit;
                 ++candidate) {
                if (!file_descriptors_.contains(candidate) &&
                    !virtual_descriptors_.contains(candidate) &&
                    !duplicated_descriptors_.contains(candidate)) {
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
            dispatch_bsd_descriptor_memory(cpu, darwin::syscall::duplicate_to, thread_only);
            registers[1] = command;
            if ((cpu.cpsr() & bsd_support::carry_flag) == 0U) {
                descriptor_flags_[*destination] =
                    command ==
                        darwin::fcntl_command::duplicate_descriptor_close_on_exec
                    ? DarwinFileGuard::descriptor_close_on_exec
                    : 0U;
            }
            return;
        }
        case darwin::fcntl_command::get_descriptor_flags:
            bsd_success(cpu, descriptor_flags_[fd]);
            return;
        case darwin::fcntl_command::set_descriptor_flags:
            if ((registers[2] & 1U) == 0U &&
                reject_guarded_descriptor(cpu, fd, DarwinFileGuard::duplicate))
                return;
            descriptor_flags_[fd] = registers[2] &
                (DarwinFileGuard::descriptor_close_on_exec |
                    DarwinFileGuard::descriptor_close_on_fork);
            if (const auto guard = descriptor_guards_.find(fd);
                guard != descriptor_guards_.end() &&
                (guard->second.flags & DarwinFileGuard::close) != 0U) {
                descriptor_flags_[fd] |=
                    DarwinFileGuard::descriptor_close_on_fork;
            }
            bsd_success(cpu, 0);
            return;
        case darwin::fcntl_command::get_status_flags:
            bsd_success(
                cpu, file_status_flags_.contains(fd)
                         ? file_status_flags_.at(fd)
                         : (virtual_descriptors_.contains(fd) ? 2U : 0U));
            return;
        case darwin::fcntl_command::set_status_flags:
            if (const auto status = file_status_flags_.find(fd); status != file_status_flags_.end()) {
                const DarwinFileFlags flags { shared_state_->darwin_version };
                status->second.replace(flags.mutable_status(), registers[2] + 1U);
            }
            bsd_success(cpu, 0);
            return;
        case darwin::fcntl_command::set_no_sigpipe:
        case darwin::fcntl_command::get_no_sigpipe: {
            if (shared_state_->darwin_version < DarwinGeneration::Ios5) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            // The flag follows the open description through dup and fileports.
            // On a socket XNU aliases these commands to SO_NOSIGPIPE.
            const auto duplicate = duplicated_descriptors_.find(fd);
            const auto target = duplicate == duplicated_descriptors_.end()
                                    ? fd
                                    : duplicate->second;
            const bool set =
                registers[1] == darwin::fcntl_command::set_no_sigpipe;
            const bool enabled = registers[2] != 0;
            if (const auto socket = socket_options_.find(target);
                socket != socket_options_.end()) {
                constexpr auto level = darwin::socket::option_level;
                constexpr auto option = darwin::socket::option_no_sigpipe;
                if (set) {
                    SocketOptions::Value value(sizeof(std::uint32_t));
                    value.front() = enabled ? std::byte { 1 } : std::byte { 0 };
                    socket->second->update(level, option, std::move(value),
                        [](const auto&) { return 0U; });
                }
                bsd_success(
                    cpu, !set && socket->second->enabled(level, option));
            } else if (set) {
                const auto defaults = virtual_descriptors_.contains(target)
                                          ? darwin::open_flag::read_write
                                          : darwin::open_flag::read_only;
                auto flags =
                    file_status_flags_.try_emplace(target, defaults).first;
                flags->second.set_no_sigpipe(enabled);
                bsd_success(cpu, 0);
            } else {
                const auto flags = file_status_flags_.find(target);
                bsd_success(cpu, flags != file_status_flags_.end() &&
                                     flags->second.no_sigpipe());
            }
            return;
        }
        case darwin::fcntl_command::get_protection_class_ios4:
        case darwin::fcntl_command::get_protection_class:
        case darwin::fcntl_command::set_protection_class: {
            // Generation 8 spans both command layouts. Its coarse kernel
            // identity reports Darwin 11 even for 4.2, so resolve this wire-ID
            // collision from the retained firmware build (4.3 starts at 8F).
            const auto& build =
                shared_state_->darwin_kernel_identity.build_version;
            const auto train = build.find_first_not_of("0123456789");
            const auto legacy =
                shared_state_->darwin_version == DarwinGeneration::Ios4 &&
                train != std::string::npos && build[train] >= 'A' &&
                build[train] < 'F';
            const auto get_command = legacy
                ? darwin::fcntl_command::get_protection_class_ios4
                : darwin::fcntl_command::get_protection_class;
            const auto set_command = legacy
                ? darwin::fcntl_command::set_protection_class_ios4
                : darwin::fcntl_command::set_protection_class;
            if (registers[1] != get_command && registers[1] != set_command) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            const auto file = file_descriptors_.find(fd);
            if (file == file_descriptors_.end()) {
                bsd_error(cpu, darwin::error::bad_file_descriptor);
                return;
            }
            const auto description = ensure_regular_file_open_description(fd);
            const auto metadata = query_hfs_metadata(file->second, true, false,
                description ? description->host_descriptor() : -1);
            if (!metadata) {
                bsd_error(cpu, darwin::error::no_entry);
                return;
            }
            if (registers[1] == set_command) {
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
                std::unique_lock filesystem_lock {
                    shared_state_->filesystem_mutex
                };
                auto& update =
                    shared_state_
                        ->hfs_metadata_overrides[metadata->host_identity];
                update.data_protection_class =
                    requested == UINT32_MAX ? 0U : requested;
                persist_hfs_metadata(*metadata, update);
                const auto event_info = make_fsevent_file_info(*metadata, &update);
                filesystem_lock.unlock();
                publish_fsevent(FseventType::StatChanged, file->second, {}, event_info);
                bsd_success(cpu, 0);
                return;
            }
            const std::shared_lock filesystem_lock {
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
            // Only the guest pointer is validated here. Its accessibility
            // can change between calls, even for the same file generation.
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
        case darwin::fcntl_command::add_file_signatures_return:
            static_cast<void>(dispatch_file_signature_coverage(cpu, false));
            return;
        case darwin::fcntl_command::get_path: {
            auto descriptor = fd;
            if (const auto duplicate = duplicated_descriptors_.find(descriptor);
                duplicate != duplicated_descriptors_.end()) {
                descriptor = duplicate->second;
            }
            const auto file = file_descriptors_.find(descriptor);
            if (file == file_descriptors_.end() || rootfs_.empty()) {
                bsd_error(cpu, bsd_support::bad_file_descriptor);
                return;
            }
            const auto root = rootfs_.lexically_normal();
            const auto host = file->second.lexically_normal();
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
            const auto bytes = std::as_bytes(std::span { guest_path.c_str(), guest_path.size() + 1U });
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
        // Darwin MADV_DONTNEED is strictly a paging hint and must preserve
        // guest data; only MADV_FREE / MADV_FREE_REUSABLE may discard pages.
        if (advice == darwin::memory_advice::free ||
            advice == darwin::memory_advice::free_reusable)
            memory_.discard_private_pages(address, size);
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
    case 266: // shm_open
    case 267: { // shm_unlink
        const auto name = memory_.read_c_string(registers[0], 256);
        if (!name) {
            bsd_error(cpu, darwin::error::bad_address);
            return;
        }
        if (number == 267) {
            if (const auto error = bsd::posix_shm::unlink(
                    *shared_state_, process_, *name))
                bsd_error(cpu, error);
            else
                bsd_success(cpu, 0);
            return;
        }
        const auto fd = allocate_file_descriptor();
        if (!fd) {
            bsd_error(cpu, darwin::error::too_many_open_files);
            return;
        }
        auto description = shared_state_->advisory_file_locks->open(0, -1);
        const auto handle = bsd::posix_shm::open(*shared_state_, process_,
            *name, registers[1], registers[2]);
        if (handle.error) {
            bsd_error(cpu, handle.error);
            return;
        }
        description->posix_shared_memory = handle.object;
        file_descriptors_[*fd] = std::filesystem::path { };
        file_offsets_[*fd] = 0;
        const DarwinFileFlags flags { shared_state_->darwin_version };
        file_status_flags_[*fd] = flags.status(registers[1]);
        descriptor_flags_[*fd] = 1U; // shm_open always sets UF_EXCLOSE.
        regular_file_open_descriptions_[*fd] = std::move(description);
        output_.write("[vfs] shm_open " + *name +
                      " fd=" + std::to_string(*fd) + "\n");
        bsd_success(cpu, *fd);
        return;
    }
    default:
        trace_unknown(cpu, "BSD syscall", number);
        bsd_error(cpu, bsd_support::not_implemented);
        return;
    }
}

} // namespace ilemu
