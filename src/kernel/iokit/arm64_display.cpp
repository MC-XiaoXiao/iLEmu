// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_display.hpp"
#include "../mach/transport/kernel_reply.hpp"
#include "connect_method.hpp"
#include "device_tree.hpp"
#include "graphics/device_client.hpp"
#include "hid/arm64.hpp"

#include "foundation/address_space64.hpp"
#include "kernel/arm64_display_resources.hpp"
#include "kernel/kernel_iokit_display.hpp"
#include "kernel/kernel_mach_task_identity.hpp"
#include "mach/device_mig_ids.hpp"

#include <array>

namespace ilemu::kernel_iokit {
namespace {

    using Message = KernelSharedState::MachMessage;
    using Routine = iokit_abi::Message;
    using UserClient = KernelSharedState::IOKitUserClientKind;
    using mach_support::read_little_word;
    using namespace darwin::mig_wire;

    void status_reply(KernelSharedState& state, Message& request,
        std::uint32_t id, std::uint32_t error)
    {
        const std::array payload { 0U, 1U, error };
        static_cast<void>(
            mach_ipc::enqueue_kernel_reply_locked(state, request, id, payload));
    }

    bool port_reply(KernelSharedState& state, Message& request,
        std::uint32_t id, std::uint32_t object,
        std::optional<std::uint32_t> result = { })
    {
        std::array payload { 1U, object, 0U, 0x00110000U, 0U, 1U,
            result.value_or(0) };
        const Message::PortTransfer port { complex_descriptor_base, object,
            std::nullopt, object, xnu::ipc::Right::Send,
            disposition_move_send };
        return mach_ipc::enqueue_kernel_reply_locked(state, request, id,
            std::span { payload }.first(result ? payload.size() : 4U),
            object != 0 ? std::span<const Message::PortTransfer> { &port, 1 }
                        : std::span<const Message::PortTransfer> { },
            { }, true)
            .has_value();
    }

    std::span<const std::byte> inline_argument(
        const Message& message, std::uint32_t maximum)
    {
        using namespace iokit_abi::service_get_matching_service_v1;
        if (message.bytes.size() < matching_offset)
            return { };
        const auto size =
            read_little_word(message.bytes, matching_count_offset);
        if (size == 0 || size > maximum ||
            matching_offset + ((size + 3U) & ~3U) != message.bytes.size())
            return { };
        return std::span { message.bytes }.subspan(matching_offset, size);
    }

    // The common transport has copied the LP64 descriptor and compacted its
    // 16-byte wire layout to the 12-byte internal layout.
    std::span<const std::byte> matching_dictionary(
        const Message& request, bool out_of_line)
    {
        if (out_of_line) {
            constexpr std::uint32_t size_offset = 48;
            if (request.ool_payloads.size() != 1 ||
                request.bytes.size() != size_offset + word_size)
                return { };
            const auto& payload = request.ool_payloads.front();
            if (payload.descriptor_offset != complex_descriptor_base ||
                payload.bytes.size() !=
                    read_little_word(request.bytes, size_offset))
                return { };
            return payload.bytes;
        }
        return inline_argument(request,
            iokit_abi::service_get_matching_service_v1::maximum_matching_size);
    }

    bool reply_matching_iterator(KernelSharedState& state, Message& request,
        std::uint32_t id, std::deque<std::uint32_t> matches,
        std::optional<std::uint32_t> result)
    {
        const auto object = state.allocate_mach_object();
        if (!state.mach_port_objects.create(object)) {
            status_reply(state, request, id, iokit_abi::no_memory);
            return false;
        }
        state.mach_queues.try_emplace(object);
        state.iokit_iterators.emplace(object, std::move(matches));
        if (port_reply(state, request, id, object, result))
            return true;
        mach_support::terminate_receive_object_locked(state, object);
        return false;
    }

    void match_services(KernelSharedState& state, Message& request,
        std::uint32_t id, bool out_of_line, bool iterator)
    {
        const auto dictionary = matching_dictionary(request, out_of_line);
        if (dictionary.empty()) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
            return;
        }
        auto matching = matching_services_locked(state, dictionary);
        const auto result =
            out_of_line ? std::optional<std::uint32_t> { iokit_abi::success }
                        : std::nullopt;
        if (!iterator) {
            port_reply(state, request, id,
                matching.empty() ? 0 : matching.front(), result);
            return;
        }
        static_cast<void>(reply_matching_iterator(
            state, request, id, std::move(matching), result));
    }

    std::span<const std::byte> notification_argument(
        std::span<const std::byte> bytes, std::size_t count_offset,
        std::uint32_t limit)
    {
        constexpr std::size_t count_size = 4;
        const auto data_offset = count_offset + count_size;
        if (bytes.size() < data_offset)
            return { };
        const auto count = read_little_word(bytes, count_offset);
        if (count == 0 || count > limit ||
            ((count + 3U) & ~3U) > bytes.size() - data_offset)
            return { };
        const auto result = bytes.subspan(data_offset, count);
        return result.back() == std::byte { } ? result
                                              : std::span<const std::byte> { };
    }

    void match_with_notification(KernelSharedState& state,
        const ProcessContext& process, Message& request, std::uint32_t id,
        bool out_of_line)
    {
        // N51 2868/2870 have the same wake capability but 2870 first carries
        // a serialized Mach OOL dictionary descriptor.
        const auto bad_request = [&] {
            status_reply(state, request, id, darwin::mig::bad_arguments);
        };
        const auto port_offset =
            out_of_line ? descriptor_offset(1) : complex_descriptor_base;
        const auto port = std::ranges::find(request.port_transfers, port_offset,
            &Message::PortTransfer::descriptor_offset);
        if (request.port_transfers.size() != 1 ||
            port == request.port_transfers.end() ||
            port->right != xnu::ipc::Right::Send ||
            !state.mach_port_objects.contains(port->object))
            return bad_request();
        const auto wake_object = port->object;
        const std::span<const std::byte> bytes { request.bytes };
        const auto type_offset = out_of_line ? 64U : 52U;
        const auto type = notification_argument(bytes, type_offset, 128);
        if (type.empty())
            return bad_request();
        const auto after_type = type_offset + 4U + ((type.size() + 3U) & ~3U);
        auto refs_offset = after_type + 4U;
        std::span<const std::byte> dictionary;
        if (out_of_line) {
            if (request.ool_payloads.size() != 1 ||
                bytes.size() < refs_offset ||
                request.ool_payloads.front().descriptor_offset !=
                    complex_descriptor_base)
                return bad_request();
            dictionary = request.ool_payloads.front().bytes;
            if (read_little_word(bytes, after_type) != dictionary.size())
                return bad_request();
        } else {
            dictionary = notification_argument(bytes, after_type + 4U, 512);
            refs_offset += 4U + ((dictionary.size() + 3U) & ~3U);
        }
        const auto refs = read_little_word(bytes, refs_offset);
        if (dictionary.empty() || refs > 8 ||
            refs_offset + 4U + 8U * refs != bytes.size())
            return bad_request();
        std::string notification { reinterpret_cast<const char*>(type.data()),
            type.size() - 1 };
        const bool initial_matches = notification == "IOServicePublish" ||
                                     notification == "IOServiceFirstPublish" ||
                                     notification == "IOServiceMatched" ||
                                     notification == "IOServiceFirstMatch";
        auto matching = initial_matches
                            ? matching_services_locked(state, dictionary)
                            : std::deque<std::uint32_t> { };
        std::vector<std::byte> serialized(dictionary.begin(), dictionary.end());
        const auto result =
            out_of_line ? std::optional<std::uint32_t> { iokit_abi::success }
                        : std::nullopt;
        if (reply_matching_iterator(
                state, request, id, std::move(matching), result)) {
            state.iokit_notifications.push_back({ process.pid, wake_object,
                std::move(notification), std::move(serialized) });
        }
    }

    void registry_entry_from_path(
        KernelSharedState& state, Message& request, std::uint32_t id)
    {
        constexpr auto path_argument =
            xnu::mig::device::io_registry_entry_from_path_arguments[1];
        const std::span<const std::byte> bytes { request.bytes };
        const auto path = notification_argument(
            bytes, path_argument.request_count_offset, path_argument.wire_size);
        if ((read_little_word(bytes, header_bits_offset) &
                message_complex_bit) != 0 ||
            path.empty() ||
            path_argument.request_offset + ((path.size() + 3U) & ~3U) !=
                bytes.size()) {
            return status_reply(state, request, id, darwin::mig::bad_arguments);
        }
        if (request.destination != mach_task_identity::initial_io_master_name)
            return status_reply(state, request, id, iokit_abi::not_privileged);

        const std::string_view name {
            reinterpret_cast<const char*>(path.data()), path.size() - 1U
        };
        auto object = find_registry_path_locked(state, name);
        if (object == 0) {
            static_cast<void>(matching_services_locked(state, path));
            object = find_registry_path_locked(state, name);
        }
        static_cast<void>(port_reply(state, request, id, object));
    }

    UserClient connection_kind(KernelSharedState& state,
        const ProcessContext& process, std::uint32_t object)
    {
        const auto connection = state.iokit_connections.find(object);
        if (connection == state.iokit_connections.end() ||
            connection->second.owner_pid != process.pid)
            return UserClient::None;
        const auto service =
            state.iokit_services.find(connection->second.service_port);
        return service == state.iokit_services.end()
                   ? UserClient::None
                   : service->second.user_client_kind;
    }

    bool handles_client(const KernelSharedState& state, UserClient kind)
    {
        return kind == UserClient::Display ||
               kind == UserClient::HidEventService ||
               (kind == UserClient::CoreSurface && state.arm64_display) ||
               (kind == UserClient::GraphicsAccelerator &&
                   state.graphics_accelerator ==
                       GraphicsAcceleratorKind::PowerVrG6430);
    }

    std::uint32_t link_accelerator_client(
        KernelSharedState& state, const Message& request)
    {
        constexpr auto request_size = complex_descriptor_base + descriptor_size;
        if (request.bytes.size() != request_size ||
            (read_little_word(request.bytes, header_bits_offset) &
                message_complex_bit) == 0 ||
            read_little_word(request.bytes, complex_descriptor_count_offset) !=
                1 ||
            request.port_transfers.size() != 1 ||
            request.port_transfers.front().descriptor_offset !=
                complex_descriptor_base)
            return darwin::mig::bad_arguments;
        return graphics::link_arm64_accelerator_client_locked(
            state, request.destination, request.port_transfers.front().object);
    }

    void property_reply(KernelSharedState& state, Message& request,
        std::uint32_t id, std::vector<std::byte> contents)
    {
        const auto size = static_cast<std::uint32_t>(contents.size());
        const std::array payload { 1U, 0U, size,
            ool_descriptor_metadata(false, ool_copy_physical), 0U, 1U, size };
        std::vector<Message::OolPayload> buffers;
        buffers.push_back({ complex_descriptor_base, std::move(contents) });
        static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(
            state, request, id, payload, { }, { }, true, std::move(buffers)));
    }

    void registry_property(KernelSharedState& state, Message& request,
        const KernelSharedState::IOKitService& service, std::uint32_t id)
    {
        const auto bytes = inline_argument(request, 128);
        if (bytes.empty() || bytes.back() != std::byte { }) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
            return;
        }
        const std::string_view name {
            reinterpret_cast<const char*>(bytes.data()), bytes.size() - 1U
        };
        auto contents = serialize_service_property_locked(service, name);
        if (contents.empty()) {
            status_reply(state, request, id, iokit_abi::not_found);
            return;
        }

        property_reply(state, request, id, std::move(contents));
    }

    void conforms_to(KernelSharedState& state, Message& request,
        const KernelSharedState::IOKitService& service, std::uint32_t id)
    {
        const auto bytes = inline_argument(request, 128);
        if (bytes.empty() || bytes.back() != std::byte { }) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
            return;
        }
        const std::string_view name {
            reinterpret_cast<const char*>(bytes.data()), bytes.size() - 1U
        };
        const bool conforms = service.class_name == name ||
                              std::ranges::find(service.conforms_to, name) !=
                                  service.conforms_to.end();
        const std::array payload { 0U, 1U, iokit_abi::success,
            conforms ? 1U : 0U };
        static_cast<void>(
            mach_ipc::enqueue_kernel_reply_locked(state, request, id, payload));
    }

    void register_notification_port(KernelSharedState& state,
        const ProcessContext& process, Message& request, std::uint32_t id)
    {
        constexpr std::size_t native_size = 60;
        constexpr std::size_t type_offset = 48;
        constexpr std::size_t reference_offset = 52;
        if (request.bytes.size() != native_size ||
            request.port_transfers.size() != 1 ||
            request.port_transfers.front().descriptor_offset !=
                complex_descriptor_base ||
            request.port_transfers.front().right != xnu::ipc::Right::Send) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
            return;
        }
        const auto type = read_little_word(request.bytes, type_offset);
        const auto reference = std::uint64_t { read_little_word(
                                   request.bytes, reference_offset) } |
                               (std::uint64_t { read_little_word(
                                    request.bytes, reference_offset + 4U) }
                                   << 32U);
        const auto registered = display::register_notification_port_locked(
            state, process, request.destination,
            request.port_transfers.front().object, type, reference, true);
        status_reply(state, request, id,
            registered ? iokit_abi::success : iokit_abi::bad_argument);
    }

    void open_user_client(KernelSharedState& state,
        const ProcessContext& process, Message& request, std::uint32_t id,
        UserClient kind)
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
        if (owner == request.port_transfers.end()) {
            port_reply(state, request, id, 0, iokit_abi::bad_argument);
            return;
        }
        // N51 IOSurfaceCreateMachPort opens IOCoreSurfaceRoot with the
        // surface ID as the connection type and transfers the resulting right.
        if (kind == UserClient::CoreSurface && type != 0) {
            auto lease = state.arm64_display->export_surface(process.pid, type);
            if (!lease) {
                port_reply(state, request, id, 0, iokit_abi::not_found);
                return;
            }
            const auto object = mach_support::surface_transport_object_locked(
                state, type, std::move(lease));
            if (object == 0) {
                port_reply(state, request, id, 0, iokit_abi::no_memory);
            } else if (!port_reply(
                           state, request, id, object, iokit_abi::success)) {
                mach_support::release_unreferenced_surface_transport_locked(
                    state, object);
            }
            return;
        }
        if (kind == UserClient::GraphicsAccelerator) {
            if (type != graphics::arm64_gl_context_connection_type &&
                type != graphics::arm64_device_connection_type &&
                type != graphics::arm64_shared_connection_type) {
                port_reply(state, request, id, 0, iokit_abi::unsupported);
                return;
            }
        } else if (type !=
                   (kind == UserClient::Display
                           ? iokit_abi::mobile_framebuffer_service_type
                           : iokit_abi::core_surface_root_service_type)) {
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
        if (kind == UserClient::Display)
            display::open_connection_locked(state, object, type);
        if (!port_reply(state, request, id, object, iokit_abi::success))
            mach_support::terminate_receive_object_locked(state, object);
    }

    std::optional<display::MethodResult> framebuffer_method(
        KernelSharedState& state, const ProcessContext& process,
        std::uint32_t connection, const ConnectMethodCodec::Request& request)
    {
        using Selector = iokit_abi::MobileFramebufferSelector;
        const auto no_inputs =
            request.scalar_input_count == 0 && request.inband_input.empty();
        const auto error = [](std::uint32_t value) {
            return display::MethodResult { value, { }, { } };
        };
        switch (static_cast<Selector>(request.selector)) {
        case Selector::GetLayerDefaultSurface:
            if (!no_inputs || request.scalar_output_capacity < 1)
                return error(iokit_abi::bad_argument);
            if (!state.arm64_display->allocate_default_surface())
                return error(iokit_abi::no_memory);
            return display::MethodResult { iokit_abi::success,
                { iokit_abi::mobile_framebuffer_default_surface_id }, { } };
        case Selector::SwapBegin: {
            if (!no_inputs || request.scalar_output_capacity < 1)
                return error(iokit_abi::bad_argument);
            const auto token = state.arm64_display->next_swap_token();
            state.iokit_display_connections[connection].pending_swap_token =
                token;
            return display::MethodResult { iokit_abi::success, { token }, { } };
        }
        case Selector::SwapEnd: {
            constexpr std::size_t packed_swap_size = 0x138;
            constexpr std::size_t swap_token_offset = 0x18;
            const auto current =
                state.iokit_display_connections.find(connection);
            if (request.scalar_input_count != 0 ||
                request.inband_input.size() != packed_swap_size ||
                current == state.iokit_display_connections.end() ||
                current->second.pending_swap_token == 0 ||
                read_little_word(request.inband_input, swap_token_offset) !=
                    current->second.pending_swap_token)
                return error(iokit_abi::bad_argument);
            const auto result = state.arm64_display->submit_swap(
                process.pid, request.inband_input);
            if (result == iokit_abi::success)
                current->second.pending_swap_token = 0;
            return error(result);
        }
        default:
            return std::nullopt;
        }
    }

    void user_client_method(AddressSpace64& memory, KernelSharedState& state,
        const ProcessContext& process, Message& message, std::uint32_t id,
        UserClient kind, std::uint32_t transferred_surface = 0)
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
        const auto scalars = std::span { request->scalar_input }.first(
            request->scalar_input_count);
        const auto output_capacity =
            output.address != 0
                ? static_cast<std::uint32_t>(
                      std::min<std::uint64_t>(output.size, maximum))
                : request->inband_output_capacity;
        if (output.address != 0 &&
            !memory.accessible(
                output.address, output_capacity, MemoryPermission::Write)) {
            status_reply(state, message, id, iokit_abi::ipc_error);
            return;
        }
        std::optional<display::MethodResult> result;
        if (transferred_surface != 0) {
            // LookupFromMachPort uses method 0 on the transferred object,
            // but its returned reference belongs to the caller's root client.
            const auto client = std::ranges::find_if(
                state.iokit_connections, [&](const auto& entry) {
                    return connection_kind(state, process, entry.first) ==
                           UserClient::CoreSurface;
                });
            if (request->selector != 0 || !scalars.empty() ||
                !request->inband_input.empty() ||
                client == state.iokit_connections.end()) {
                status_reply(state, message, id, iokit_abi::bad_argument);
                return;
            }
            result = state.arm64_display->import_surface(memory, process.pid,
                client->first, transferred_surface, output_capacity);
        } else if (kind == UserClient::CoreSurface) {
            result = state.arm64_display->surface_method(memory, process.pid,
                message.destination, request->selector, scalars,
                request->inband_input, output_capacity);
        } else if (kind == UserClient::HidEventService) {
            auto hid_result =
                hid::arm64_method_locked(state, message.destination,
                    request->selector, scalars, request->inband_input);
            result = display::MethodResult { hid_result.return_code,
                std::move(hid_result.scalar_output),
                std::move(hid_result.inband_output) };
        } else if (kind == UserClient::GraphicsAccelerator) {
            auto device_result = graphics::dispatch_arm64_device_method_locked(
                memory, state, message.destination, request->selector, scalars,
                request->inband_input, request->scalar_output_capacity,
                output_capacity);
            result = display::MethodResult { device_result.return_code,
                std::move(device_result.scalar_output),
                std::move(device_result.inband_output) };
        } else {
            const auto main =
                state.iokit_connections.at(message.destination).service_port ==
                state.mobile_framebuffer_service;
            if (main && state.arm64_display)
                result = framebuffer_method(
                    state, process, message.destination, *request);
            if (!result)
                result = display::dispatch_connect_method_locked(state, process,
                    message.destination, request->selector, scalars,
                    request->inband_input, request->scalar_output_capacity,
                    output_capacity);
        }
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
    namespace device_mig = xnu::mig::device;
    constexpr std::uint32_t matching_service_ool = 2874;
    constexpr std::uint32_t set_notification_port_lp64 = 2867;
    constexpr std::uint32_t matching_notification_lp64 = 2868;
    constexpr std::uint32_t matching_notification_ool_lp64 = 2870;
    const auto id = read_little_word(request.bytes, header_identifier_offset);
    const auto object = request.destination;
    if (id == static_cast<std::uint32_t>(Routine::RegistryEntryFromPath) &&
        (object == mach_task_identity::initial_io_master_name ||
            state.iokit_services.contains(object))) {
        registry_entry_from_path(state, request, id);
        return true;
    }
    if (id == static_cast<std::uint32_t>(Routine::ConnectMethod) &&
        state.arm64_display) {
        const auto transfer =
            state.surface_transport_port_surfaces.find(object);
        if (transfer != state.surface_transport_port_surfaces.end()) {
            user_client_method(memory, state, process, request, id,
                UserClient::CoreSurface, transfer->second);
            return true;
        }
    }
    if (object == mach_task_identity::initial_io_master_name) {
        switch (id) {
        case matching_notification_lp64:
        case matching_notification_ool_lp64:
            match_with_notification(state, process, request, id,
                id == matching_notification_ool_lp64);
            return true;
        case static_cast<std::uint32_t>(
            Routine::ServiceGetMatchingServiceAfterVariableOutput):
        case matching_service_ool:
            match_services(
                state, request, id, id == matching_service_ool, false);
            return true;
        case static_cast<std::uint32_t>(Routine::ServiceGetMatchingServices):
        case device_mig::id(
            device_mig::Routine::io_service_get_matching_services_ool):
            match_services(state, request, id,
                id != static_cast<std::uint32_t>(
                          Routine::ServiceGetMatchingServices),
                true);
            return true;
        }
    }
    if (const auto iterator = state.iokit_iterators.find(object);
        iterator != state.iokit_iterators.end() &&
        id == static_cast<std::uint32_t>(Routine::IteratorNext)) {
        if (request.bytes.size() != message_header_size) {
            status_reply(state, request, id, darwin::mig::bad_arguments);
        } else if (iterator->second.empty()) {
            port_reply(state, request, id, 0);
        } else if (port_reply(state, request, id, iterator->second.front())) {
            iterator->second.pop_front();
        }
        return true;
    }
    const auto service = state.iokit_services.find(object);
    if (service != state.iokit_services.end()) {
        if (id == device_mig::id(device_mig::Routine::io_object_conforms_to)) {
            conforms_to(state, request, service->second, id);
            return true;
        }
        if (id ==
            static_cast<std::uint32_t>(Routine::RegistryEntryGetProperty)) {
            registry_property(state, request, service->second, id);
            return true;
        }
        if (id == device_mig::id(
                      device_mig::Routine::io_registry_entry_get_properties)) {
            if (request.bytes.size() == message_header_size)
                property_reply(state, request, id,
                    serialize_service_properties_locked(service->second));
            else
                status_reply(state, request, id, darwin::mig::bad_arguments);
            return true;
        }
        if (id == static_cast<std::uint32_t>(Routine::RegistryEntryGetId)) {
            if (request.bytes.size() == message_header_size) {
                const std::array payload { 0U, 1U, iokit_abi::success, object,
                    0U };
                static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(
                    state, request, id, payload));
            } else {
                status_reply(state, request, id, darwin::mig::bad_arguments);
            }
            return true;
        }
        const auto kind = service->second.user_client_kind;
        if (id == static_cast<std::uint32_t>(Routine::ServiceOpenExtended) &&
            handles_client(state, kind)) {
            open_user_client(state, process, request, id, kind);
            return true;
        }
    }
    const auto kind = connection_kind(state, process, object);
    if (!handles_client(state, kind))
        return false;
    if (kind == UserClient::HidEventService &&
        hid::dispatch_arm64_request_locked(memory, state, process, request, id))
        return true;
    if (kind == UserClient::Display && id == set_notification_port_lp64) {
        register_notification_port(state, process, request, id);
        return true;
    }
    if (kind == UserClient::GraphicsAccelerator &&
        id == device_mig::id(device_mig::Routine::io_connect_add_client)) {
        status_reply(
            state, request, id, link_accelerator_client(state, request));
        return true;
    }
    if (id == static_cast<std::uint32_t>(Routine::ConnectMethod)) {
        user_client_method(memory, state, process, request, id, kind);
        return true;
    }
    if (id == static_cast<std::uint32_t>(Routine::ServiceClose)) {
        if (kind == UserClient::Display)
            display::close_connection_locked(state, object);
        else if (kind == UserClient::HidEventService)
            hid::close_arm64_connection_locked(memory, state, object);
        else if (kind == UserClient::GraphicsAccelerator)
            graphics::close_arm64_device_locked(memory, state, object);
        else
            state.arm64_display->close_surface_client(
                memory, process.pid, object);
        state.iokit_connections.erase(object);
        status_reply(state, request, id, iokit_abi::success);
        return true;
    }
    return false;
}

} // namespace ilemu::kernel_iokit
