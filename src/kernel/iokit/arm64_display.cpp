// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_display.hpp"
#include "connect_method.hpp"
#include "../mach/transport/kernel_reply.hpp"

#include "foundation/address_space64.hpp"
#include "kernel/kernel_iokit_display.hpp"
#include "kernel/kernel_mach_task_identity.hpp"

#include <array>

namespace ilemu::kernel_iokit {
namespace {

    using Message = KernelSharedState::MachMessage;
    using Routine = iokit_abi::Message;
    using mach_support::read_little_word;
    using namespace darwin::mig_wire;

    void status_reply(KernelSharedState& state, Message& request,
        std::uint32_t id, std::uint32_t error)
    {
        const std::array payload { 0U, 1U, error };
        static_cast<void>(
            mach_ipc::enqueue_kernel_reply_locked(state, request, id, payload));
    }

    void port_reply(KernelSharedState& state, Message& request,
        std::uint32_t id, std::uint32_t object,
        std::optional<std::uint32_t> open_result = { })
    {
        std::array payload { 1U, object, 0U, 0x00110000U, 0U, 1U,
            open_result.value_or(0) };
        const Message::PortTransfer port { complex_descriptor_base, object,
            std::nullopt, object, xnu::ipc::Right::Send,
            disposition_move_send };
        static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(state, request,
            id, std::span { payload }.first(open_result ? payload.size() : 4U),
            object != 0 ? std::span<const Message::PortTransfer> { &port, 1 }
                        : std::span<const Message::PortTransfer> { },
            { }, true));
    }

    // Both variants are present in the stock 11A470a IOKit arm64 image.
    // The long dictionary is already copied by the common LP64 Mach transport.
    std::span<const std::byte> matching_dictionary(
        const Message& request, bool out_of_line)
    {
        if (out_of_line) {
            return request.ool_payloads.size() == 1
                       ? std::span<const std::byte> { request.ool_payloads
                                 .front()
                                 .bytes }
                       : std::span<const std::byte> { };
        }
        using namespace iokit_abi::service_get_matching_service_v1;
        if (request.bytes.size() < matching_offset)
            return { };
        const auto size =
            read_little_word(request.bytes, matching_count_offset);
        if (size > maximum_matching_size ||
            size > request.bytes.size() - matching_offset)
            return { };
        return std::span { request.bytes }.subspan(matching_offset, size);
    }

    bool display_connection(KernelSharedState& state,
        const ProcessContext& process, std::uint32_t object)
    {
        const auto connection = state.iokit_connections.find(object);
        if (connection == state.iokit_connections.end() ||
            connection->second.owner_pid != process.pid)
            return false;
        const auto service =
            state.iokit_services.find(connection->second.service_port);
        return service != state.iokit_services.end() &&
               service->second.user_client_kind ==
                   KernelSharedState::IOKitUserClientKind::Display;
    }

    void registry_property(KernelSharedState& state, Message& request,
        const KernelSharedState::IOKitService& service, std::uint32_t id)
    {
        constexpr std::size_t name_count_offset = 36;
        constexpr std::size_t name_offset = 40;
        constexpr std::uint32_t maximum_name = 128;
        if (request.bytes.size() < name_offset) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
            return;
        }
        const auto size = read_little_word(request.bytes, name_count_offset);
        if (size == 0 || size > maximum_name ||
            name_offset + ((size + 3U) & ~3U) != request.bytes.size() ||
            request.bytes[name_offset + size - 1U] != std::byte { }) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
            return;
        }
        const std::string_view name {
            reinterpret_cast<const char*>(request.bytes.data() + name_offset),
            size - 1U
        };
        auto contents = serialize_service_property_locked(service, name);
        if (contents.empty()) {
            status_reply(state, request, id, iokit_abi::not_found);
            return;
        }

        const auto bytes = static_cast<std::uint32_t>(contents.size());
        const std::array payload { 1U, 0U, bytes,
            ool_descriptor_metadata(false, ool_copy_physical), 0U, 1U, bytes };
        std::vector<Message::OolPayload> buffers;
        buffers.push_back({ complex_descriptor_base, std::move(contents) });
        static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(
            state, request, id, payload, { }, { }, true, std::move(buffers)));
    }

    void open_display(KernelSharedState& state, const ProcessContext& process,
        Message& request, std::uint32_t id)
    {
        using namespace iokit_abi::service_open_extended;
        if (request.bytes.size() < connect_type_offset + connect_type_size ||
            (read_little_word(request.bytes, header_bits_offset) &
                message_complex_bit) == 0 ||
            read_little_word(request.bytes, complex_descriptor_count_offset) !=
                request_descriptor_count) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
            return;
        }
        const auto type = read_little_word(request.bytes, connect_type_offset);
        const auto task = state.task_port_pids.find(
            mach_task_identity::control_port_locked(state, process));
        const auto owner = std::find_if(request.port_transfers.begin(),
            request.port_transfers.end(), [&](const auto& port) {
                return port.descriptor_offset == complex_descriptor_base &&
                       task != state.task_port_pids.end() &&
                       port.object == task->first;
            });
        if (owner == request.port_transfers.end() ||
            type != iokit_abi::mobile_framebuffer_service_type) {
            port_reply(state, request, id, 0, iokit_abi::bad_argument);
            return;
        }
        const auto object = state.allocate_mach_object();
        if (!state.mach_port_objects.create(object)) {
            port_reply(state, request, id, 0, iokit_abi::no_memory);
            return;
        }
        state.mach_queues.try_emplace(object);
        state.iokit_connections.emplace(
            object, KernelSharedState::IOKitConnection {
                        request.destination, process.pid, type });
        display::open_connection_locked(state, object, type);
        port_reply(state, request, id, object, iokit_abi::success);
    }

    void display_method(AddressSpace64& memory, KernelSharedState& state,
        const ProcessContext& process, Message& message, std::uint32_t id)
    {
        std::uint32_t error = 0;
        auto request = ConnectMethodCodec::decode(
            message.bytes, state.darwin_version, error);
        if (!request || !request->profile.wide) {
            status_reply(state, message, id, darwin::mig::bad_arguments);
            return;
        }
        const auto& input = request->out_of_line_input;
        const auto& output = request->out_of_line_output;
        const auto maximum = iokit_abi::connect_method::maximum_inband_size;
        if (input.address != 0) {
            if (!request->inband_input.empty() || input.size > maximum) {
                status_reply(state, message, id, iokit_abi::ipc_error);
                return;
            }
            request->inband_input.resize(static_cast<std::size_t>(input.size));
            if (!memory.copy_out(input.address, request->inband_input)) {
                status_reply(state, message, id, iokit_abi::ipc_error);
                return;
            }
        }
        const auto result = display::dispatch_connect_method_locked(state,
            process, message.destination, request->selector,
            std::span { request->scalar_input }.first(
                request->scalar_input_count),
            request->inband_input, request->scalar_output_capacity,
            output.address != 0
                ? static_cast<std::uint32_t>(
                      std::min<std::uint64_t>(output.size, maximum))
                : request->inband_output_capacity);
        if (!result) {
            status_reply(state, message, id, iokit_abi::unsupported);
            return;
        }
        ConnectMethodCodec::Result reply { result->return_code,
            result->scalar_output, result->inband_output };
        std::uint64_t copied = 0;
        if (output.address != 0 && reply.return_code == iokit_abi::success) {
            if (reply.inband_output.size() > output.size ||
                !memory.copy_to_user(output.address, reply.inband_output)) {
                status_reply(state, message, id, iokit_abi::ipc_error);
                return;
            }
            copied = reply.inband_output.size();
            reply.inband_output.clear();
        }
        const auto payload = ConnectMethodCodec::encode_reply_payload(
            reply, request->profile, copied);
        static_cast<void>(
            mach_ipc::enqueue_kernel_reply_locked(state, message, id, payload));
    }

} // namespace

bool dispatch_arm64_display_locked(AddressSpace64& memory,
    KernelSharedState& state, const ProcessContext& process,
    KernelSharedState::MachMessage& request)
{
    // The inline 2873 and out-of-line 2874 matching clients in N51 IOKit
    // produce the same port descriptor reply.
    constexpr std::uint32_t matching_service_ool = 2874;
    const auto id = read_little_word(request.bytes, header_identifier_offset);
    const auto object = request.destination;
    if (object == mach_task_identity::initial_io_master_name &&
        (id == static_cast<std::uint32_t>(
                   Routine::ServiceGetMatchingServiceAfterVariableOutput) ||
            id == matching_service_ool)) {
        const auto dictionary =
            matching_dictionary(request, id == matching_service_ool);
        if (dictionary.empty()) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
        } else {
            const auto matching = matching_services_locked(state, dictionary);
            port_reply(
                state, request, id, matching.empty() ? 0 : matching.front());
        }
        return true;
    }
    const auto service = state.iokit_services.find(object);
    if (service != state.iokit_services.end()) {
        if (id == static_cast<std::uint32_t>(Routine::RegistryEntryGetProperty)) {
            registry_property(state, request, service->second, id);
            return true;
        }
        if (id == static_cast<std::uint32_t>(Routine::ServiceOpenExtended) &&
            service->second.user_client_kind ==
                KernelSharedState::IOKitUserClientKind::Display) {
            open_display(state, process, request, id);
            return true;
        }
    }
    if (!display_connection(state, process, object))
        return false;
    if (id == static_cast<std::uint32_t>(Routine::ConnectMethod)) {
        display_method(memory, state, process, request, id);
        return true;
    }
    if (id == static_cast<std::uint32_t>(Routine::ServiceClose)) {
        display::close_connection_locked(state, object);
        state.iokit_connections.erase(object);
        status_reply(state, request, id, iokit_abi::success);
        return true;
    }
    return false;
}

} // namespace ilemu::kernel_iokit
