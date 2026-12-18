// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Dispatch virtual camera user-client requests and capture
// operations.

#include "kernel/kernel_iokit_camera.hpp"
#include "isp.hpp"
#include "wire.hpp"
#include "h3.hpp"

#include "foundation/address_space.hpp"
#include "foundation/camera_input.hpp"
#include "mach/device_mig_ids.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/mig_wire_abi.hpp"
#include "foundation/output.hpp"
#include "graphics/host_graphics.hpp"
#include "graphics/surface_store.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <mutex>
#include <string>

namespace ilemu::kernel_iokit::camera {
namespace {

    namespace device_mig = xnu::mig::device;

    constexpr std::uint32_t mach_receive_invalid_data = 0x10004008U;
    constexpr std::uint32_t mach_reply_bits = 0x00000012U;
    constexpr std::uint32_t mach_ndr_native = 0x00000000U;
    constexpr std::uint32_t mach_ndr_little_endian = 0x00000001U;
    constexpr std::uint32_t mig_reply_id_delta = 100U;
    constexpr std::uint64_t capture_period = 1'000'000'000ULL / 30U;

    constexpr std::uint64_t warmup_timeout = 1'500'000'000ULL;
    constexpr std::uint64_t warmup_retry = 16'000'000ULL;

    bool contains(std::span<const std::byte> matching, std::string_view value)
    {
        return std::search(matching.begin(), matching.end(), value.begin(),
                   value.end(), [](std::byte byte, char character) {
                       return std::to_integer<unsigned char>(byte) ==
                              static_cast<unsigned char>(character);
                   }) != matching.end();
    }

    std::uint32_t write_status_reply(AddressSpace& memory,
        std::uint32_t address, std::uint32_t local_port,
        std::uint32_t message_id, std::uint32_t result)
    {
        const std::array<std::uint32_t, 9> reply {
            mach_reply_bits,
            36U,
            local_port,
            0U,
            0U,
            message_id + mig_reply_id_delta,
            mach_ndr_native,
            mach_ndr_little_endian,
            result,
        };
        for (std::size_t index = 0; index < reply.size(); ++index) {
            if (!memory.write32(
                    address + static_cast<std::uint32_t>(index * 4U),
                    reply[index])) {
                return mach_receive_invalid_data;
            }
        }
        return 0U;
    }

    bool is_kind_connection_locked(const KernelSharedState& state,
        const ProcessContext& process, std::uint32_t connection_object,
        KernelSharedState::IOKitUserClientKind profile)
    {
        const auto connection = state.iokit_connections.find(connection_object);
        if (connection == state.iokit_connections.end() ||
            connection->second.owner_pid != process.pid) {
            return false;
        }
        const auto service =
            state.iokit_services.find(connection->second.service_port);
        return service != state.iokit_services.end() &&
               service->second.user_client_kind == profile;
    }

    std::optional<std::uint64_t> width_mask(std::uint64_t width)
    {
        if (width == 0U || width > 64U)
            return std::nullopt;
        if (width == 64U)
            return std::numeric_limits<std::uint64_t>::max();
        return (std::uint64_t { 1 } << width) - 1U;
    }

    KernelSharedState::MachMessage make_capture_completion(
        const KernelSharedState::IOKitCameraAcceleratorConnectionState&
            connection,
        std::uint32_t callback, std::uint32_t refcon,
        std::uint32_t pixel_buffer, std::uint32_t result = iokit_abi::success)
    {
        using namespace iokit_abi::display_vsync;
        constexpr std::size_t notification_offset =
            darwin::mig_wire::message_header_size;
        constexpr std::size_t reference_offset =
            notification_offset + 2U * sizeof(std::uint32_t);
        constexpr std::size_t completion_offset =
            reference_offset + async_reference_count * sizeof(std::uint32_t);
        constexpr std::size_t message_size =
            completion_offset + 2U * sizeof(std::uint32_t);

        KernelSharedState::MachMessage message;
        message.bytes.resize(message_size);
        put(message.bytes, darwin::mig_wire::header_bits_offset,
            darwin::mig_wire::message_bits(
                darwin::mig_wire::disposition_copy_send));
        put(message.bytes, darwin::mig_wire::header_size_offset,
            static_cast<std::uint32_t>(message_size));
        put(message.bytes, darwin::mig_wire::header_remote_port_offset,
            connection.notification_port);
        put(message.bytes, darwin::mig_wire::header_identifier_offset,
            message_identifier);
        put(
            message.bytes, notification_offset, 2U * sizeof(std::uint32_t));
        put(message.bytes, notification_offset + sizeof(std::uint32_t),
            async_completion_type);
        put(message.bytes,
            reference_offset + async_reserved_index * sizeof(std::uint32_t),
            connection.notification_port);
        put(message.bytes,
            reference_offset + async_callout_index * sizeof(std::uint32_t),
            callback);
        put(message.bytes,
            reference_offset + async_refcon_index * sizeof(std::uint32_t),
            refcon);
        put(message.bytes, completion_offset, result);
        put(message.bytes, completion_offset + sizeof(std::uint32_t),
            pixel_buffer);
        message.destination = connection.notification_port;
        return message;
    }

    std::vector<std::uint32_t> make_sensor_frame(
        const SurfaceStore::Backing& surface, std::uint64_t sequence)
    {
        constexpr std::array<std::uint32_t, 8> color_bars {
            0xfff2f2f2U,
            0xffe5dc38U,
            0xff38d8d8U,
            0xff35cc4bU,
            0xffd33bd2U,
            0xffd63a38U,
            0xff354bd4U,
            0xff161616U,
        };
        std::vector<std::uint32_t> pixels(
            static_cast<std::size_t>(surface.width) * surface.height);
        const auto marker = static_cast<std::uint32_t>(
            sequence % std::max<std::uint32_t>(surface.width, 1U));
        for (std::uint32_t y = 0; y < surface.height; ++y) {
            for (std::uint32_t x = 0; x < surface.width; ++x) {
                const auto bar = std::min<std::size_t>(
                    static_cast<std::size_t>(x) * color_bars.size() /
                        std::max<std::uint32_t>(surface.width, 1U),
                    color_bars.size() - 1U);
                auto pixel = color_bars[bar];
                if (x >= marker && x < marker + 3U)
                    pixel = 0xffffffffU;
                if (((x / 24U) + (y / 24U) + sequence / 6U) % 2U != 0U) {
                    const auto red = ((pixel >> 16U) & 0xffU) * 7U / 8U;
                    const auto green = ((pixel >> 8U) & 0xffU) * 7U / 8U;
                    const auto blue = (pixel & 0xffU) * 7U / 8U;
                    pixel = 0xff000000U | (red << 16U) | (green << 8U) | blue;
                }
                pixels[static_cast<std::size_t>(y) * surface.width + x] = pixel;
            }
        }
        return pixels;
    }

} // namespace

bool matches_sensor_service(std::span<const std::byte> matching)
{
    return contains(matching, sensor_service_class);
}

std::optional<std::string_view> matching_accelerator_service(
    std::span<const std::byte> matching)
{
    if (contains(matching, capture_accelerator_service_class))
        return capture_accelerator_service_class;
    for (auto name : isp_service_classes) {
        if (contains(matching, name))
            return name;
    }
    if (contains(matching, scaler_accelerator_service_class))
        return scaler_accelerator_service_class;
    return std::nullopt;
}

std::uint32_t ensure_sensor_service_locked(
    KernelSharedState& state, std::uint32_t platform_expert_object)
{
    if (state.camera_sensor_service != 0U)
        return state.camera_sensor_service;

    const auto object = state.allocate_mach_object();
    state.camera_sensor_service = object;
    static_cast<void>(state.mach_port_objects.create(object));
    state.mach_queues.try_emplace(object);
    state.iokit_services.emplace(object,
        KernelSharedState::IOKitService { std::string { sensor_service_class },
            { "IOService" }, { },
            "IOService:/IOPlatformExpertDevice/IOCameraSensor",
            platform_expert_object,
            KernelSharedState::IOKitUserClientKind::CameraSensor });
    return object;
}

std::uint32_t ensure_accelerator_service_locked(KernelSharedState& state,
    std::uint32_t platform_expert_object, std::string_view service_class)
{
    auto& object =
        state.camera_accelerator_services[std::string { service_class }];
    if (object != 0U)
        return object;

    object = state.allocate_mach_object();
    static_cast<void>(state.mach_port_objects.create(object));
    state.mach_queues.try_emplace(object);
    state.iokit_services.emplace(object,
        KernelSharedState::IOKitService { std::string { service_class },
            { "IOService" }, { },
            "IOService:/IOPlatformExpertDevice/" +
                std::string { service_class },
            platform_expert_object,
            KernelSharedState::IOKitUserClientKind::CameraAccelerator });
    return object;
}

std::optional<std::uint32_t> handle_notification_port_request(
    AddressSpace& memory, Output& output, KernelSharedState& state,
    const ProcessContext& process, std::uint32_t message_id,
    std::uint32_t message_address, std::uint32_t send_size,
    std::uint32_t receive_size, std::uint32_t connection_object,
    std::uint32_t local_port)
{
    if (message_id !=
        device_mig::id(device_mig::Routine::io_connect_set_notification_port)) {
        return std::nullopt;
    }
    {
        std::lock_guard lock { state.mach_mutex };
        if (!is_kind_connection_locked(state, process, connection_object,
                KernelSharedState::IOKitUserClientKind::CameraAccelerator)) {
            return std::nullopt;
        }
    }

    const auto descriptor_count =
        memory
            .read32(message_address +
                    darwin::mig_wire::complex_descriptor_count_offset)
            .value_or(0U);
    const auto notification_name =
        memory
            .read32(message_address +
                    device_mig::io_connect_set_notification_port_arguments[2]
                        .request_offset)
            .value_or(0U);
    const auto notification_type =
        memory
            .read32(message_address +
                    device_mig::io_connect_set_notification_port_arguments[1]
                        .request_offset)
            .value_or(0U);
    const auto reference =
        memory
            .read32(message_address +
                    device_mig::io_connect_set_notification_port_arguments[3]
                        .request_offset)
            .value_or(0U);
    const auto descriptor_metadata =
        memory
            .read32(message_address +
                    darwin::mig_wire::descriptor_metadata_offset(0))
            .value_or(0U);
    constexpr std::uint32_t descriptor_semantic_mask = 0xffff0000U;
    const auto expected_descriptor = darwin::mig_wire::port_descriptor_metadata(
        darwin::mig_wire::disposition_make_send);
    if (send_size < 56U || receive_size < 36U || descriptor_count != 1U ||
        notification_name == 0U || notification_type != 0U ||
        (descriptor_metadata & descriptor_semantic_mask) !=
            (expected_descriptor & descriptor_semantic_mask)) {
        return mach_receive_invalid_data;
    }

    std::uint32_t notification_object = 0U;
    {
        std::lock_guard lock { state.mach_mutex };
        notification_object =
            state.mach_namespaces.resolve(process.pid, notification_name)
                .value_or(0U);
        if (notification_object == 0U ||
            !state.mach_port_objects.contains(notification_object)) {
            return write_status_reply(memory, message_address, local_port,
                message_id, iokit_abi::bad_argument);
        }
        auto& connection =
            state.iokit_camera_accelerator_connections[connection_object];
        connection.notification_port = notification_object;
        connection.notification_type = notification_type;
        connection.registration_reference = reference;
    }
    output.write(
        "[iokit-camera] notification-port pid=" + std::to_string(process.pid) +
        " connection-object=" + std::to_string(connection_object) +
        " port-object=" + std::to_string(notification_object) + "\n");
    return write_status_reply(
        memory, message_address, local_port, message_id, iokit_abi::success);
}

std::optional<MethodResult> dispatch_connect_method(KernelSharedState& state,
    const ProcessContext& process, AddressSpace& memory, SurfaceStore* surfaces,
    std::uint32_t connection_object, std::uint32_t selector,
    std::span<const std::uint64_t> scalar_input,
    std::span<const std::byte> inband_input,
    std::uint32_t scalar_output_capacity, Output* output,
    std::uint32_t inband_output_capacity)
{
    std::unique_lock lock { state.mach_mutex };
    if (is_kind_connection_locked(state, process, connection_object,
            KernelSharedState::IOKitUserClientKind::CameraSensor)) {
        if (selector ==
            static_cast<std::uint32_t>(SensorSelector::ReadVariable)) {
            if (scalar_input.size() != 2U || !inband_input.empty() ||
                scalar_output_capacity < 1U) {
                return MethodResult { iokit_abi::bad_argument, { } };
            }
            const auto mask = width_mask(scalar_input[1]);
            if (!mask)
                return MethodResult { iokit_abi::bad_argument, { } };
            const auto variable =
                state.camera_sensor_variables.find(scalar_input[0]);
            const auto value = variable == state.camera_sensor_variables.end()
                                   ? 0U
                                   : variable->second;
            return MethodResult { iokit_abi::success, { value & *mask } };
        }
        if (selector ==
            static_cast<std::uint32_t>(SensorSelector::WriteVariable)) {
            if (scalar_input.size() != 4U || !inband_input.empty() ||
                scalar_output_capacity != 0U) {
                return MethodResult { iokit_abi::bad_argument, { } };
            }
            const auto width = width_mask(scalar_input[1]);
            if (!width)
                return MethodResult { iokit_abi::bad_argument, { } };
            const auto update_mask = scalar_input[3] & *width;
            auto& value = state.camera_sensor_variables[scalar_input[0]];
            value = ((value & *width) & ~update_mask) |
                    (scalar_input[2] & update_mask);
            return MethodResult { iokit_abi::success, { } };
        }
        return MethodResult { iokit_abi::unsupported, { } };
    }

    if (!is_kind_connection_locked(state, process, connection_object,
            KernelSharedState::IOKitUserClientKind::CameraAccelerator)) {
        return std::nullopt;
    }
    const auto service = state.iokit_connections.at(connection_object).service_port;
    const auto& name = state.iokit_services.at(service).class_name;
    if (name == h2_service_class || name == h3_service_class) {
        return h3_method_locked(state, memory, connection_object, selector,
            scalar_input, inband_input, scalar_output_capacity,
            inband_output_capacity, output);
    }
    if (name == h4_service_class) {
        return isp_method_locked(state, memory, connection_object, selector,
            scalar_input, inband_input, scalar_output_capacity,
            inband_output_capacity, output);
    }
    if (!scalar_input.empty() || scalar_output_capacity != 0U)
        return MethodResult { iokit_abi::bad_argument, { } };

    const auto method = static_cast<AcceleratorSelector>(selector);
    const bool blit = method == AcceleratorSelector::BlitSurface;
    if (blit || method == AcceleratorSelector::TransferSurface) {
        // CoreSurface and IOSurface share the callback, IDs and options.
        // Only BlitSurface supplies source and destination rectangles.
        const auto size = inband_input.size();
        const bool extended = blit ? size == 104 : size == 56;
        const bool legacy = blit ? size == 80 : size == 48 || size == 52;
        if (!surfaces || (!extended && !legacy) || word(inband_input, 4) ||
            word(inband_input, 12) || word(inband_input, 20))
            return MethodResult { iokit_abi::bad_argument, { } };

        const auto flags = word(inband_input, 44);
        // Bit zero requests swap synchronization. The extended filter
        // hints in bits 7 and 8 are independent of the transform.
        if (flags & ~(extended ? 0x1feU : 0xeU))
            return MethodResult { iokit_abi::unsupported, { } };
        const auto transform = (flags >> 1) & 0x3fU;
        const auto turn = transform & ~3U;
        if (turn && (turn & (turn - 1)))
            return MethodResult { iokit_abi::bad_argument, { } };
        // Legacy clients have one quarter-turn bit. New clients encode
        // 0, 90, 180 and 270 degrees as separate choices.
        unsigned rotation = turn == (extended ? 8U : 4U) ? 90U
                            : turn == 16U                ? 180U
                            : turn == 32U                ? 270U
                                                         : 0U;
        bool mirror = (transform & 1U) != 0;
        if (transform & 2U) {
            rotation = (rotation + 180) % 360;
            mirror = !mirror;
        }
        const auto rectangle = [&](std::size_t offset) {
            return HostRectangle {
                static_cast<std::int32_t>(word(inband_input, offset)),
                static_cast<std::int32_t>(word(inband_input, offset + 4)),
                word(inband_input, offset + 8), word(inband_input, offset + 12)
            };
        };
        const auto src = blit ? rectangle(48) : HostRectangle { };
        const auto dst = blit ? rectangle(64) : HostRectangle { };
        const auto callback = word(inband_input, 0);
        const auto refcon = word(inband_input, 8);
        const auto token = word(inband_input, 16);
        const auto source = word(inband_input, 24);
        const auto target = word(inband_input, 28);
        const auto registered_port = [&]() -> std::uint32_t {
            const auto& clients = state.iokit_camera_accelerator_connections;
            const auto client = clients.find(connection_object);
            if (client == clients.end() ||
                !state.mach_port_objects.contains(
                    client->second.notification_port))
                return 0;
            return client->second.notification_port;
        };
        const auto port = callback ? registered_port() : 0U;
        if (callback && !port)
            return MethodResult { iokit_abi::bad_argument, { } };
        lock.unlock();
        if (!surfaces->transfer_scaled(memory, source, target, rotation, mirror,
                blit ? &src : nullptr, blit ? &dst : nullptr))
            return MethodResult { iokit_abi::bad_argument, { } };
        if (const auto dest = surfaces->find(target);
            dest && dest->valid_nv12()) {
            auto preview = surfaces->camera_preview(source);
            if (preview && blit) {
                if (dst != HostRectangle { 0, 0, dest->width, dest->height })
                    preview.reset();
                else {
                    preview->x = unsigned(src.x);
                    preview->y = unsigned(src.y);
                    preview->crop_width = src.width;
                    preview->crop_height = src.height;
                }
            }
            if (preview) {
                preview->rotation = rotation;
                preview->mirror = mirror;
            }
            surfaces->set_camera_preview(target, std::move(preview));
        }
        lock.lock();
        note_isp_transfer_locked(state, source);
        if (callback) {
            if (registered_port() != port ||
                !is_kind_connection_locked(state, process, connection_object,
                    KernelSharedState::IOKitUserClientKind::CameraAccelerator))
                return MethodResult { iokit_abi::aborted, { } };
            const auto& client = state.iokit_camera_accelerator_connections.at(
                connection_object);
            state.enqueue_mach_message_locked(
                port, make_capture_completion(client, callback, refcon, token));
        }
        return MethodResult { iokit_abi::success, { } };
    }

    if (selector ==
        static_cast<std::uint32_t>(AcceleratorSelector::CaptureSurface)) {
        const auto reject = [&] {
            if (output)
                output->write(
                    "[iokit-camera] CaptureSurface invalid arguments size=" +
                    std::to_string(inband_input.size()) + "\n");
            return MethodResult { iokit_abi::bad_argument, { } };
        };
        const auto port =
            state.iokit_connections.at(connection_object).service_port;
        if (inband_input.size() != 0x3cU ||
            state.iokit_services.at(port).class_name !=
                capture_accelerator_service_class)
            return reject();
        const auto callback = word(inband_input, 0U);
        const auto refcon = word(inband_input, 8U);
        const auto pixel_buffer = word(inband_input, 16U);
        auto connection =
            state.iokit_camera_accelerator_connections.find(connection_object);
        if (callback == 0U || word(inband_input, 4U) != 0U ||
            refcon == 0U || word(inband_input, 12U) != 0U ||
            pixel_buffer == 0U || word(inband_input, 20U) != 0U ||
            connection == state.iokit_camera_accelerator_connections.end() ||
            connection->second.notification_port == 0U) {
            return reject();
        }
        const auto now = state.clock.now();
        // The same connection alternates between preview and full-size stills.
        if (!connection->second.stream && state.camera_input) {
            if (state.camera_input->device(CameraFacing::Back).available)
                connection->second.warmup_deadline = now + warmup_timeout;
            connection->second.stream = state.camera_input->acquire_stream(
                CameraFacing::Back, { 1600, 1200, 30 });
        }
        ++connection->second.capture_sequence;
        // Keep cadence across callback latency. Skip missed slots after an idle gap.
        const auto next = connection->second.next_capture_deadline;
        const auto deadline = next && *next > now ? *next : now + capture_period;
        connection->second.next_capture_deadline = deadline + capture_period;
        state.iokit_camera_capture_requests.push_back(
            KernelSharedState::IOKitCameraCaptureRequest { connection_object,
                callback, refcon, pixel_buffer, word(inband_input, 24U),
                word(inband_input, 52U), connection->second.capture_sequence,
                deadline });
        state.note_kernel_event_transition();
        return MethodResult { iokit_abi::success, { } };
    }

    switch (method) {
    case AcceleratorSelector::AbortTransfers:
        // Transfers complete inline, so no pending work needs cancellation.
        return MethodResult { inband_input.empty() ? iokit_abi::success
                                                   : iokit_abi::bad_argument,
            { } };
    case AcceleratorSelector::AbortCaptures: {
        if (!inband_input.empty())
            return MethodResult { iokit_abi::bad_argument, { } };
        if (auto connection = state.iokit_camera_accelerator_connections.find(
                connection_object);
            connection != state.iokit_camera_accelerator_connections.end()) {
            for (const auto& request : state.iokit_camera_capture_requests) {
                if (request.connection_object != connection_object)
                    continue;
                state.enqueue_mach_message_locked(
                    connection->second.notification_port,
                    make_capture_completion(connection->second,
                        request.callback, request.refcon, request.pixel_buffer,
                        iokit_abi::aborted));
            }
            connection->second.next_capture_deadline.reset();
            connection->second.warmup_deadline.reset();
            connection->second.stream.reset();
        }
        state.iokit_camera_capture_requests.erase(
            std::remove_if(state.iokit_camera_capture_requests.begin(),
                state.iokit_camera_capture_requests.end(),
                [connection_object](const auto& request) {
                    return request.connection_object == connection_object;
                }),
            state.iokit_camera_capture_requests.end());
        state.note_kernel_event_transition();
        return MethodResult { iokit_abi::success, { } };
    }
    default:
        return MethodResult { iokit_abi::unsupported, { } };
    }
}

std::optional<std::uint64_t> next_capture_deadline_locked(
    const KernelSharedState& state)
{
    auto deadline = next_isp_deadline_locked(state);
    for (const auto& request : state.iokit_camera_capture_requests) {
        if (!deadline || request.deadline < *deadline)
            deadline = request.deadline;
    }
    return deadline;
}

void service_due_captures(KernelSharedState& state, std::uint32_t process_id,
    AddressSpace& memory, SurfaceStore& surfaces, std::uint64_t deadline)
{
    service_due_isp_frames(state, process_id, memory, surfaces, deadline);
    struct DueCapture {
        KernelSharedState::IOKitCameraCaptureRequest request;
        KernelSharedState::IOKitCameraAcceleratorConnectionState connection;
        CameraFrameSnapshot frame;
        bool use_test_pattern;
    };
    std::vector<DueCapture> due;
    {
        std::lock_guard lock { state.mach_mutex };
        const auto pending = state.iokit_camera_capture_requests.size();
        for (auto request = state.iokit_camera_capture_requests.begin();
            request != state.iokit_camera_capture_requests.end();) {
            const auto connection =
                state.iokit_connections.find(request->connection_object);
            const auto accelerator =
                state.iokit_camera_accelerator_connections.find(
                    request->connection_object);
            if (request->deadline > deadline) {
                ++request;
                continue;
            }
            if (connection == state.iokit_connections.end() ||
                accelerator ==
                    state.iokit_camera_accelerator_connections.end()) {
                request = state.iokit_camera_capture_requests.erase(request);
                continue;
            }
            if (connection->second.owner_pid != process_id) {
                ++request;
                continue;
            }
            auto& client = accelerator->second;
            constexpr auto back = CameraFacing::Back;
            const auto& input = state.camera_input;
            const bool use_test_pattern = !input || !input->device(back).available;
            auto frame = use_test_pattern ? nullptr : input->acquire_latest(back);
            if (client.warmup_deadline) {
                const bool waiting = !use_test_pattern && !frame &&
                    deadline < *client.warmup_deadline && !input->stream_failed(back);
                // Move the entire pipeline with its head. Otherwise a queue of
                // preview buffers would all complete on the first live frame.
                auto next = waiting
                    ? std::min(deadline + warmup_retry, *client.warmup_deadline)
                    : deadline;
                for (auto it = request; it != state.iokit_camera_capture_requests.end(); ++it) {
                    if (it->connection_object == request->connection_object) {
                        it->deadline = next;
                        next += capture_period;
                    }
                }
                client.next_capture_deadline = next;
                if (waiting) {
                    state.note_kernel_event_transition();
                    ++request;
                    continue;
                }
                client.warmup_deadline.reset();
            }
            due.push_back(DueCapture {
                *request, client, std::move(frame), use_test_pattern });
            // Only the connection owns demand, never a pending completion.
            due.back().connection.stream.reset();
            request = state.iokit_camera_capture_requests.erase(request);
        }
        if (state.iokit_camera_capture_requests.size() != pending)
            state.note_kernel_event_transition();
    }

    for (const auto& capture : due) {
        const auto surface = surfaces.find(capture.request.surface_id);
        const auto& frame = capture.frame;
        bool written = false;
        if (surface && frame) {
            // CoreSurfaceAccelerator packs its symmetric transform into
            // bits 1..3 of the options word. Transform 4 requests a clockwise
            // quarter-turn from sensor coordinates into a portrait buffer.
            const auto transform = (capture.request.capture_options >> 1U) & 7U;
            const auto guest_rotation = transform == 4U ? 90U : 0U;
            const auto rotation = (frame->sensor_orientation_degrees + 360U -
                state.camera_profile.back_sensor_orientation_degrees +
                guest_rotation) % 360U;
            written = surfaces.write_camera_frame(
                memory, surface->id, *frame, rotation);
        } else if (surface && capture.use_test_pattern) {
            written = surfaces.write_argb(memory, surface->id,
                make_sensor_frame(*surface, capture.request.sequence));
        } else if (surface) {
            const auto count = std::size_t(surface->width) * surface->height;
            written = surfaces.write_argb(memory, surface->id,
                std::vector<std::uint32_t>(count, 0xff000000U));
        }
        std::lock_guard lock { state.mach_mutex };
        if (!state.mach_port_objects.contains(
                capture.connection.notification_port)) {
            continue;
        }
        auto message = make_capture_completion(capture.connection,
            capture.request.callback, capture.request.refcon,
            capture.request.pixel_buffer);
        if (!written) {
            constexpr std::size_t completion_offset =
                darwin::mig_wire::message_header_size +
                2U * sizeof(std::uint32_t) +
                iokit_abi::display_vsync::async_reference_count *
                    sizeof(std::uint32_t);
            put(
                message.bytes, completion_offset, iokit_abi::bad_argument);
        }
        state.enqueue_mach_message_locked(
            capture.connection.notification_port, std::move(message));
    }
}

void close_connection_locked(
    KernelSharedState& state, std::uint32_t connection_object)
{
    state.iokit_camera_accelerator_connections.erase(connection_object);
    state.iokit_camera_capture_requests.erase(
        std::remove_if(state.iokit_camera_capture_requests.begin(),
            state.iokit_camera_capture_requests.end(),
            [connection_object](const auto& request) {
                return request.connection_object == connection_object;
            }),
        state.iokit_camera_capture_requests.end());
    state.note_kernel_event_transition();
}

} // namespace ilemu::kernel_iokit::camera
