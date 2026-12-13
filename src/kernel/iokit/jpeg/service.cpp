// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Dispatch virtual JPEG hardware requests to the host image codec.

#include "kernel/kernel_iokit_jpeg.hpp"

#include <algorithm>
#include <array>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "foundation/address_space.hpp"
#include "kernel/iokit_abi.hpp"
#include "media/jpeg_decoder.hpp"
#include "media/jpeg_encoder.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "graphics/surface_store.hpp"

namespace ilemu::kernel_iokit::jpeg {
namespace {

    // The base encode ABI ends at height. The extended layout appends
    // a packed YUV format word. Replies mirror the caller's layout.
    constexpr std::size_t base_request_size = 0x24U;
    constexpr std::size_t extended_request_size = 0x28U;
    constexpr std::size_t source_surface_offset = 4U;
    constexpr std::size_t source_size_offset = 8U;
    constexpr std::size_t destination_surface_offset = 16U;
    constexpr std::size_t destination_size_offset = 20U;
    constexpr std::size_t encoded_size_offset = 24U;
    constexpr std::size_t width_offset = 28U;
    constexpr std::size_t height_offset = 32U;
    constexpr std::size_t format_offset = 36U;
    constexpr std::array<std::uint32_t, 2> packed_yuv422_formats { 4U, 5U };

    bool contains(std::span<const std::byte> matching, std::string_view value)
    {
        return std::search(matching.begin(), matching.end(), value.begin(),
                   value.end(), [](std::byte byte, char character) {
                       return std::to_integer<unsigned char>(byte) ==
                              static_cast<unsigned char>(character);
                   }) != matching.end();
    }

    bool supports_packed_yuv422(std::uint32_t format)
    {
        return std::ranges::find(packed_yuv422_formats, format) !=
               packed_yuv422_formats.end();
    }

    std::uint32_t read_word(
        std::span<const std::byte> bytes, std::size_t offset)
    {
        std::uint32_t value = 0U;
        for (std::size_t index = 0; index < sizeof(value); ++index) {
            value |= std::to_integer<std::uint32_t>(bytes[offset + index])
                     << (index * 8U);
        }
        return value;
    }

    void write_word(
        std::span<std::byte> bytes, std::size_t offset, std::uint32_t value)
    {
        for (std::size_t index = 0; index < sizeof(value); ++index) {
            bytes[offset + index] =
                static_cast<std::byte>((value >> (index * 8U)) & 0xffU);
        }
    }

    MethodResult decode_surface(AddressSpace& memory, SurfaceStore& surfaces,
        std::span<const std::byte> input)
    {
        // The decoder receives an opaque JPEG allocation. The size word
        // used by the encoder is zero, and offset 24 is not a guest buffer.
        const auto source =
            surfaces.find(read_word(input, source_surface_offset));
        const auto target =
            surfaces.find(read_word(input, destination_surface_offset));
        const auto width = read_word(input, width_offset);
        const auto height = read_word(input, height_offset);
        const auto capacity = read_word(input, destination_size_offset);
        const auto row_bytes = static_cast<std::uint64_t>(width) * 2U;
        if (!source || !target || read_word(input, source_size_offset) != 0 ||
            source->pixel_format != surface_fourcc('J', 'P', 'E', 'G') ||
            source->width || source->height || source->bytes_per_row ||
            source->allocation_size == 0 ||
            source->allocation_size > maximum_jpeg_input_bytes ||
            !surface_is_yuv422(target->pixel_format) || !width || !height ||
            (width & 1U) || width != target->width ||
            height != target->height || row_bytes > target->bytes_per_row ||
            capacity > target->allocation_size)
            return { iokit_abi::bad_argument, { } };

        const auto extent =
            static_cast<std::uint64_t>(height - 1U) * target->bytes_per_row +
            row_bytes;
        if (extent > capacity ||
            !memory.accessible(target->base, static_cast<std::size_t>(extent),
                MemoryPermission::Write))
            return { iokit_abi::bad_argument, { } };

        const auto bytes =
            memory.read_bytes(source->base, source->allocation_size);
        if (!bytes)
            return { iokit_abi::bad_argument, { } };
        const auto pixels = decode_jpeg_argb(*bytes, width, height);
        if (!pixels)
            return { iokit_abi::unsupported, { } };
        if (!surfaces.write_argb(memory, target->id, *pixels))
            return { iokit_abi::bad_argument, { } };
        return { iokit_abi::success,
            std::vector<std::byte>(base_request_size) };
    }

    bool owns_jpeg_connection_locked(const KernelSharedState& state,
        const ProcessContext& process, std::uint32_t connection_object)
    {
        const auto connection = state.iokit_connections.find(connection_object);
        if (connection == state.iokit_connections.end() ||
            connection->second.owner_pid != process.pid) {
            return false;
        }
        const auto service =
            state.iokit_services.find(connection->second.service_port);
        return service != state.iokit_services.end() &&
               service->second.user_client_kind ==
                   KernelSharedState::IOKitUserClientKind::JpegAccelerator;
    }

} // namespace

bool matches_service(std::span<const std::byte> matching)
{
    return contains(matching, service_class);
}

std::uint32_t ensure_service_locked(
    KernelSharedState& state, std::uint32_t platform_expert_object)
{
    if (state.jpeg_accelerator_service != 0U)
        return state.jpeg_accelerator_service;

    const auto object = state.allocate_mach_object();
    state.jpeg_accelerator_service = object;
    static_cast<void>(state.mach_port_objects.create(object));
    state.mach_queues.try_emplace(object);
    state.iokit_services.emplace(object,
        KernelSharedState::IOKitService { std::string { service_class },
            { "IOService" }, { },
            "IOService:/IOPlatformExpertDevice/" +
                std::string { service_class },
            platform_expert_object,
            KernelSharedState::IOKitUserClientKind::JpegAccelerator });
    return object;
}

std::optional<MethodResult> dispatch_connect_method(KernelSharedState& state,
    const ProcessContext& process, AddressSpace& memory, SurfaceStore* surfaces,
    std::uint32_t connection_object, std::uint32_t selector,
    std::span<const std::uint64_t> scalar_input,
    std::span<const std::byte> inband_input,
    std::uint32_t scalar_output_capacity, std::uint32_t inband_output_capacity)
{
    {
        std::lock_guard lock { state.mach_mutex };
        if (!owns_jpeg_connection_locked(state, process, connection_object))
            return std::nullopt;
    }
    if (!scalar_input.empty() || scalar_output_capacity != 0U)
        return MethodResult { iokit_abi::bad_argument, { } };

    const auto method = static_cast<Selector>(selector);
    if (method == Selector::InitializeDecoder ||
        method == Selector::Initialize) {
        if (!inband_input.empty() || inband_output_capacity != 0U)
            return MethodResult { iokit_abi::bad_argument, { } };
        return MethodResult { iokit_abi::success, { } };
    }
    if (method != Selector::EncodeSurface && method != Selector::DecodeSurface)
        return MethodResult { iokit_abi::unsupported, { } };
    const auto request_size = inband_input.size();
    if (surfaces == nullptr ||
        (request_size != base_request_size &&
            (method != Selector::EncodeSurface ||
                request_size != extended_request_size)) ||
        inband_output_capacity < request_size ||
        read_word(inband_input, 0U) != 0U ||
        read_word(inband_input, 12U) != 0U ||
        (request_size == extended_request_size &&
            !supports_packed_yuv422(read_word(inband_input, format_offset)))) {
        return MethodResult { iokit_abi::bad_argument, { } };
    }

    if (method == Selector::DecodeSurface)
        return decode_surface(memory, *surfaces, inband_input);

    const auto source_id = read_word(inband_input, source_surface_offset);
    const auto destination_id =
        read_word(inband_input, destination_surface_offset);
    const auto source = surfaces->find(source_id);
    const auto destination = surfaces->find(destination_id);
    const auto width = read_word(inband_input, width_offset);
    const auto height = read_word(inband_input, height_offset);
    const auto source_size = read_word(inband_input, source_size_offset);
    const auto destination_size =
        read_word(inband_input, destination_size_offset);
    const auto expected_source_size =
        static_cast<std::uint64_t>(width) * height * 2U;
    if (!source || !destination || width == 0U || height == 0U ||
        (request_size == base_request_size &&
            !surface_is_yuv422(source->pixel_format)) ||
        source->width != width || source->height != height ||
        expected_source_size > source_size ||
        source_size > source->allocation_size ||
        destination_size > destination->allocation_size) {
        return MethodResult { iokit_abi::bad_argument, { } };
    }

    const auto pixels = surfaces->read_argb(memory, source_id);
    if (!pixels)
        return MethodResult { iokit_abi::bad_argument, { } };
    const auto encoded = encode_jpeg_argb(*pixels, width, height);
    if (!encoded)
        return MethodResult { iokit_abi::unsupported, { } };
    if (encoded->size() > destination_size ||
        !surfaces->write_bytes(memory, destination_id, *encoded)) {
        return MethodResult { iokit_abi::no_memory, { } };
    }

    std::vector<std::byte> output(request_size);
    write_word(output, encoded_size_offset,
        static_cast<std::uint32_t>(encoded->size()));
    return MethodResult { iokit_abi::success, std::move(output) };
}

} // namespace ilemu::kernel_iokit::jpeg
