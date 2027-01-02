/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "kernel/arm64_darwin_kernel.hpp"

#include "arm64_network_socket.hpp"
#include "bsd/support.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "foundation/output.hpp"
#include "kernel/darwin_file_guard.hpp"
#include "kernel/local_socket_control.hpp"
#include "kernel/local_socket_receive.hpp"
#include "kernel/socket_rights_control.hpp"
#include "mach/support.hpp"
#include "network/darwin_socket_abi.hpp"

#include <algorithm>
#include <bit>
#include <span>
#include <vector>

namespace ilemu {
namespace {
    namespace error = darwin::error;
    namespace abi = darwin::socket;
    namespace header = abi::arm64_message;
    namespace iovec = abi::arm64_iovec;
    constexpr std::uint32_t not_socket = 38;
    constexpr std::uint32_t message_too_large = 40;
    constexpr std::uint32_t already_connected = 56;

    int message_descriptor(std::uint64_t raw)
    {
        return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(raw));
    }
}

struct Arm64DarwinKernel::DescriptorTransfer {
    using Shared = KernelSharedState::DescriptorTransfer;

    static std::optional<Shared> capture(const Arm64DarwinKernel& kernel, int fd)
    {
        Shared transfer;
        if (const auto file = kernel.files_.find(fd); file != kernel.files_.end()) {
            if (file->second.confined || file->second.description->posix_semaphore ||
                file->second.description->fsevent_watch())
                return std::nullopt;
            transfer.kind = Shared::Kind::File;
            transfer.file_path = file->second.path;
            transfer.guest_file_path = file->second.guest_path;
            transfer.file_status_flags = file->second.status_flags;
            transfer.regular_file_open_description = file->second.description;
        } else if (const auto socket = kernel.sockets_.find(fd);
                   socket != kernel.sockets_.end()) {
            const auto& description = socket->second.socket;
            transfer.arm64_socket = description;
            if (description->pipe) {
                transfer.socket_endpoint = description->local_endpoint;
                transfer.file_status_flags = description->status;
                transfer.virtual_type = (description->status & darwin::open_flag::access_mode) ==
                        darwin::open_flag::read_only ? "pipe-read" : "pipe-write";
            }
        } else if (const auto stream = kernel.console_fds_.find(fd);
                   stream != kernel.console_fds_.end()) {
            transfer.arm64_console = stream->second;
        } else {
            return std::nullopt;
        }
        return transfer;
    }

    static bool stage(PreparedFiles& pending, int fd, const Shared& transfer,
        bool close_on_exec)
    {
        if (transfer.arm64_socket) {
            pending.sockets.emplace(fd, OpenSocket { transfer.arm64_socket, close_on_exec });
        } else if (transfer.socket_endpoint &&
                   (transfer.virtual_type == "pipe-read" || transfer.virtual_type == "pipe-write")) {
            auto socket = std::make_shared<NetworkSocket>();
            socket->family = abi::local;
            socket->type = abi::stream;
            socket->pipe = true;
            socket->status = transfer.file_status_flags;
            socket->local_endpoint = transfer.socket_endpoint;
            pending.sockets.emplace(fd, OpenSocket { std::move(socket), close_on_exec });
        } else if (transfer.arm64_console) {
            pending.console.emplace(fd, *transfer.arm64_console);
            if (close_on_exec)
                pending.extra_descriptor_flags.emplace(fd,
                    DarwinFileGuard::descriptor_close_on_exec);
        } else if (transfer.regular_file_open_description) {
            pending.files.emplace(fd, OpenFile { transfer.regular_file_open_description,
                transfer.file_path, transfer.guest_file_path,
                transfer.file_status_flags, close_on_exec });
        } else {
            return false;
        }
        return true;
    }

    static void publish(Arm64DarwinKernel& kernel, PreparedFiles& pending)
    {
        kernel.files_.merge(pending.files);
        kernel.sockets_.merge(pending.sockets);
        kernel.console_fds_.merge(pending.console);
        kernel.extra_descriptor_flags_.merge(pending.extra_descriptor_flags);
    }
};

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::fileport(
    std::uint32_t number, const Arguments& args)
{
    constexpr auto send_right = xnu::ipc::type_mask(xnu::ipc::Right::Send);
    if (number == darwin::syscall::fileport_makeport) {
        const auto fd = message_descriptor(args[0]);
        auto transfer = DescriptorTransfer::capture(*this, fd);
        if (!transfer)
            return ReturnValue::failure(valid_descriptor(fd)
                    ? error::invalid_argument : error::bad_file_descriptor);
        if (!transfer->sendable_file_type())
            return ReturnValue::failure(error::invalid_argument);
        if (reject_guarded_descriptor(fd, DarwinFileGuard::fileport))
            return ReturnValue::failure(error::operation_not_permitted);
        if (!memory_.accessible(args[1], sizeof(std::uint32_t), MemoryPermission::Write))
            return ReturnValue::failure(error::bad_address);

        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto object = shared_state_->allocate_mach_object();
        const auto remove = [&] {
            mach_support::remove_port_object_locked(*shared_state_, object);
        };
        try {
            if (!shared_state_->mach_port_objects.create(object))
                return ReturnValue::failure(error::would_block);
            shared_state_->mach_fileports.emplace(object, std::move(*transfer));
        } catch (const std::bad_alloc&) {
            remove();
            return ReturnValue::failure(error::would_block);
        }
        const auto name =
            shared_state_->mach_namespaces.copyout(pid(), object, send_right);
        if (!name) {
            remove();
            return ReturnValue::failure(error::invalid_argument);
        }
        if (!memory_.write32(args[1], *name)) {
            static_cast<void>(mach_support::destroy_port_name_locked(
                *shared_state_, pid(), *name));
            return ReturnValue::failure(error::bad_address);
        }
        return { };
    }

    const std::lock_guard lock { shared_state_->mach_mutex };
    const auto entry = shared_state_->mach_namespaces.lookup(
        pid(), static_cast<std::uint32_t>(args[0]));
    if (!entry || (entry->type & send_right) == 0)
        return ReturnValue::failure(error::invalid_argument);
    const auto port = shared_state_->mach_fileports.find(entry->object);
    if (port == shared_state_->mach_fileports.end())
        return ReturnValue::failure(error::invalid_argument);
    const auto fd = available_descriptor();
    if (fd < 0)
        return ReturnValue::failure(error::too_many_open_files);
    try {
        PreparedFiles pending;
        if (!DescriptorTransfer::stage(pending, fd, port->second, true))
            return ReturnValue::failure(error::invalid_argument);
        DescriptorTransfer::publish(*this, pending);
    } catch (const std::bad_alloc&) {
        return ReturnValue::failure(error::no_memory);
    }
    return { static_cast<std::uint64_t>(fd) };
}

struct Arm64DarwinKernel::SocketMessage {
    std::uint64_t address {};
    std::uint64_t name {};
    std::uint64_t control {};
    std::uint32_t control_length {};
    std::vector<WriteVector> vectors;
    std::size_t length {};

    std::uint32_t read(AddressSpace64& memory, std::uint64_t pointer)
    {
        if (!memory.accessible(pointer, header::size, MemoryPermission::Read))
            return error::bad_address;
        const auto name_pointer = memory.read64(pointer + header::name_offset);
        const auto vectors_pointer = memory.read64(pointer + header::iov_offset);
        const auto vector_count = memory.read32(pointer + header::iov_count_offset);
        const auto control_pointer = memory.read64(pointer + header::control_offset);
        const auto capacity = memory.read32(pointer + header::control_length_offset);
        if (!name_pointer || !vectors_pointer || !vector_count ||
            !control_pointer || !capacity)
            return error::bad_address;
        if (*vector_count > darwin::io::maximum_vector_count)
            return error::invalid_argument;
        if (*vector_count != 0 && !memory.accessible(*vectors_pointer,
                *vector_count * iovec::size, MemoryPermission::Read))
            return error::bad_address;
        address = pointer;
        name = *name_pointer;
        control = *control_pointer;
        control_length = control != 0 ? *capacity : 0;
        vectors.reserve(*vector_count);
        for (std::uint32_t index = 0; index < *vector_count; ++index) {
            const auto entry = *vectors_pointer + index * iovec::size;
            const auto base = memory.read64(entry + iovec::base_offset);
            const auto size = memory.read64(entry + iovec::length_offset);
            if (!base || !size)
                return error::bad_address;
            if (*size > bsd_support::maximum_io - length)
                return error::invalid_argument;
            if (*size != 0)
                vectors.push_back({ *base, *size });
            length += static_cast<std::size_t>(*size);
        }
        return 0;
    }

    bool scatter(AddressSpace64& memory, std::span<const std::byte> bytes,
        std::size_t offset) const
    {
        const auto visit = [&](bool copy) {
            auto pending = bytes;
            auto skip = offset;
            for (const auto& vector : vectors) {
                const auto vector_length = static_cast<std::size_t>(vector.length);
                if (pending.empty())
                    break;
                if (skip >= vector_length) {
                    skip -= vector_length;
                    continue;
                }
                const auto count = std::min(pending.size(), vector_length - skip);
                if (skip > UINT64_MAX - vector.address)
                    return false;
                const auto destination = vector.address + skip;
                if (copy ? !memory.copy_to_user(destination, pending.first(count))
                         : !memory.accessible(destination, count, MemoryPermission::Write))
                    return false;
                pending = pending.subspan(count);
                skip = 0;
            }
            return pending.empty();
        };
        return visit(false) && visit(true);
    }
};

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::socket_message(
    std::uint32_t number, const Arguments& args)
{
    const int fd = message_descriptor(args[0]);
    const auto found = sockets_.find(fd);
    if (found == sockets_.end()) {
        const auto open = files_.contains(fd) || console_fds_.contains(fd) ||
                          kqueues_.contains(fd);
        return ReturnValue::failure(open ? not_socket : error::bad_file_descriptor);
    }
    const auto socket = found->second.socket;
    if (socket->pipe)
        return ReturnValue::failure(not_socket);
    if (socket->family != abi::local || socket->type != abi::stream)
        return ReturnValue::failure(error::not_supported);
    if (!socket->local_endpoint)
        return ReturnValue::failure(error::not_connected);
    const auto flags = static_cast<std::uint32_t>(args[2]);
    if ((flags & ~abi::message_dont_wait) != 0)
        return ReturnValue::failure(error::not_supported);
    SocketMessage message;
    if (const auto failure = message.read(memory_, args[1]))
        return ReturnValue::failure(failure);
    if (number == 28 || number == 402)
        return send_socket_message(*socket, message);
    const std::lock_guard lock { shared_state_->mach_mutex };
    if (const auto result = receive_socket_message_locked(*socket, message))
        return *result;
    if ((flags & abi::message_dont_wait) != 0 ||
        (socket->status & darwin::open_flag::non_block) != 0)
        return ReturnValue::failure(error::would_block);
    invalidate_wait_sources();
    socket_message_waits_.emplace(current_thread_slot_, SocketMessageWait {
        socket, std::make_shared<SocketMessage>(std::move(message)) });
    thread_blocked_ = true;
    return {};
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::send_socket_message(
    NetworkSocket& socket, const SocketMessage& message)
{
    if (message.name != 0)
        return ReturnValue::failure(already_connected);
    if (const auto denied = check_socket_endpoint(socket, "network-outbound", true))
        return ReturnValue::failure(denied);
    LocalSocketControl control;
    if (const auto failure = control.copy_from(memory_, message.control,
            message.control_length))
        return ReturnValue::failure(failure);

    std::vector<std::byte> bytes(message.length);
    auto remaining = std::span {bytes};
    for (const auto& vector : message.vectors) {
        const auto size = static_cast<std::size_t>(vector.length);
        if (!memory_.copy_out(vector.address, remaining.first(size)))
            return ReturnValue::failure(error::bad_address);
        remaining = remaining.subspan(size);
    }
    if (const auto failure = control.validate())
        return ReturnValue::failure(failure);

    using Transfer = DescriptorTransfer::Shared;
    std::vector<Transfer> transfers;
    transfers.reserve(control.descriptor_count());
    for (std::size_t index = 0; index < control.descriptor_count(); ++index) {
        const auto fd = message_descriptor(control.descriptor(index));
        if (reject_guarded_descriptor(fd, DarwinFileGuard::socket_ipc))
            return ReturnValue::failure(error::operation_not_permitted);
        auto transfer = DescriptorTransfer::capture(*this, fd);
        if (!transfer) {
            return ReturnValue::failure(valid_descriptor(fd)
                ? error::invalid_argument : error::bad_file_descriptor);
        }
        transfers.push_back(std::move(*transfer));
    }

    const auto& endpoint = *socket.local_endpoint;
    const auto rights = transfers.size();
    {
        const std::lock_guard lock { shared_state_->socket_mutex };
        const auto queue = endpoint.send_queue();
        if (!endpoint.local_write_open() || !queue)
            return ReturnValue::failure(error::broken_pipe);
        const auto prefix = queue->bytes.size();
        if (control.present()) {
            queue->ancillary.push_back(
                { queue->read_offset + prefix, std::move(transfers) });
        }
        try {
            queue->bytes.insert(queue->bytes.end(), bytes.begin(), bytes.end());
        } catch (...) {
            queue->bytes.resize(prefix);
            if (control.present())
                queue->ancillary.pop_back();
            throw;
        }
        endpoint.note_sender(process_->pid);
        ++endpoint.description->lifetime->readiness_generation;
        shared_state_->note_io_event_transition();
    }
    output_.write("[network] arm64 sendmsg pid=" + std::to_string(process_->pid) +
        " bytes=" + std::to_string(bytes.size()) + " rights=" + std::to_string(rights) + "\n");
    return { .first = bytes.size() };
}

std::optional<Arm64DarwinKernel::ReturnValue>
Arm64DarwinKernel::receive_socket_message_locked(NetworkSocket& socket,
    const SocketMessage& message)
{
    if (const auto denied = check_socket_endpoint_locked(socket, "network-inbound", false))
        return ReturnValue::failure(denied);
    auto& endpoint = *socket.local_endpoint;
    const std::lock_guard lock { shared_state_->socket_mutex };
    auto& queue = endpoint.receive_queue();
    SocketRightsControl control;
    const auto received = LocalSocketReceive::read(queue.bytes, queue.ancillary,
        queue.read_offset, message.length,
        !endpoint.local_read_open() || !endpoint.peer_write_open(),
        [&](auto bytes, auto offset) { return message.scatter(memory_, bytes, offset); },
        [&](const auto& transfers) -> std::uint32_t {
            if (!SocketRightsControl::externalizes(shared_state_->darwin_version,
                    message.control != 0))
                return 0;
            PreparedFiles pending;
            std::vector<std::uint32_t> descriptors;
            descriptors.reserve(transfers.size());
            int minimum = 0;
            for (const auto& transfer : transfers) {
                const auto fd = available_descriptor(minimum);
                if (fd < 0)
                    return message_too_large;
                minimum = fd + 1;
                if (!DescriptorTransfer::stage(pending, fd, transfer, false))
                    return error::not_supported;
                descriptors.push_back(static_cast<std::uint32_t>(fd));
            }
            if (message.control != 0) {
                control.begin(descriptors.size());
                for (const auto fd : descriptors)
                    control.append(fd);
            }
            DescriptorTransfer::publish(*this, pending);
            return 0;
        });
    if (!received.ready)
        return std::nullopt;
    ++endpoint.description->lifetime->readiness_generation;
    if (received.error != 0)
        return ReturnValue::failure(received.error);

    const auto bytes = control.prefix(message.control_length);
    const auto flags = control.flags(message.control_length);
    if ((!bytes.empty() && !memory_.copy_to_user(message.control, bytes)) ||
        !memory_.write32(message.address + header::name_length_offset, 0) ||
        !memory_.write32(message.address + header::control_length_offset,
            static_cast<std::uint32_t>(bytes.size())) ||
        !memory_.write32(message.address + header::flags_offset, flags))
        return ReturnValue::failure(error::bad_address);
    output_.write("[network] arm64 recvmsg pid=" + std::to_string(process_->pid) +
        " bytes=" + std::to_string(received.transferred) +
        " control=" + std::to_string(bytes.size()) + "\n");
    return ReturnValue { .first = received.transferred };
}

void Arm64DarwinKernel::collect_ready_socket_messages(
    std::vector<Arm64ThreadWake>& ready)
{
    for (auto entry = socket_message_waits_.begin(); entry != socket_message_waits_.end();) {
        const auto result = receive_socket_message_locked(*entry->second.socket,
            *entry->second.message);
        if (!result) {
            ++entry;
            continue;
        }
        ready.push_back({ entry->first,
            result->error != 0 ? result->error : result->first, result->error != 0 });
        invalidate_wait_sources();
        entry = socket_message_waits_.erase(entry);
    }
}

} // namespace ilemu
