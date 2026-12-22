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
#include "graphics/surface_store.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "media/jpeg_decoder.hpp"
#include "media/jpeg_encoder.hpp"

namespace ilemu::kernel_iokit::jpeg {
namespace {

    constexpr std::size_t base_request_size = 0x24U;
    constexpr std::size_t extended_request_size = 0x28U;
    constexpr std::size_t ios4_request_size = 0x2cU;
    constexpr std::size_t h1_request_size = 0x58U;
    constexpr std::uint32_t jpeg_format = surface_fourcc('J', 'P', 'E', 'G');
    constexpr std::uint32_t io_return_overrun = 0xe00002e8U;

    struct Request {
        std::uint32_t source_id, source_size;
        std::uint32_t destination_id, destination_size;
        std::uint32_t width, height;
        std::uint32_t x { }, y { };
        int quality { 90 };
    };

    bool contains(std::span<const std::byte> matching, std::string_view value)
    {
        return std::search(matching.begin(), matching.end(), value.begin(),
                   value.end(), [](std::byte byte, char character) {
                       return std::to_integer<unsigned char>(byte) ==
                              static_cast<unsigned char>(character);
                   }) != matching.end();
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

    std::optional<Request> parse_request(
        Selector method, std::span<const std::byte> input)
    {
        const bool compact = input.size() == h1_request_size;
        Request request { };
        if (compact) {
            // JPEGH1 and Celestial (iOS 5/6) pass two IOSurface ID/size
            // pairs. Unlike the older ABI there are no address words.
            request = { read_word(input, 0), read_word(input, 4),
                read_word(input, 8), read_word(input, 12), read_word(input, 20),
                read_word(input, 24) };
            if (method == Selector::EncodeSurface) {
                request.x = read_word(input, 36);
                request.y = read_word(input, 40);
            }
        } else {
            if (input.size() == extended_request_size &&
                method == Selector::EncodeSurface) {
                const auto format = read_word(input, 36);
                if (format != 4 && format != 5)
                    return std::nullopt;
            } else if (input.size() != base_request_size &&
                       input.size() != ios4_request_size) {
                return std::nullopt;
            }
            if (read_word(input, 0) || read_word(input, 12))
                return std::nullopt;
            request = { read_word(input, 4), read_word(input, 8),
                read_word(input, 16), read_word(input, 20),
                read_word(input, 28), read_word(input, 32) };
        }

        if (method == Selector::EncodeSurface &&
            (compact || input.size() == ios4_request_size)) {
            // Approximate the driver's seven quantization presets.
            // Celestial retries with the next lower index on overrun.
            constexpr std::array quality { 10, 20, 35, 55, 80, 90, 95 };
            const auto index = read_word(input, compact ? 28 : 36);
            if (index >= quality.size())
                return std::nullopt;
            request.quality = quality[index];
        }
        return request;
    }

    bool is_jpeg_buffer(const SurfaceStore::Backing& surface)
    {
        return surface.pixel_format == jpeg_format && !surface.width &&
               !surface.height && !surface.bytes_per_row;
    }

    MethodResult decode_surface(AddressSpace& memory, SurfaceStore& surfaces,
        const Request& request, const SurfaceStore::Backing& source,
        const SurfaceStore::Backing& target, std::size_t request_size)
    {
        // iOS 4.0 leaves the compressed input size zero, while 4.3 and
        // later supply IOSurfaceGetAllocSize.
        const auto size =
            request_size == base_request_size ||
                    (request_size == ios4_request_size && !request.source_size)
                ? source.allocation_size
                : request.source_size;
        const auto width = request.width;
        const auto height = request.height;
        if (!is_jpeg_buffer(source) ||
            (request_size == base_request_size && request.source_size) ||
            !size || size > maximum_jpeg_input_bytes || width != target.width ||
            height != target.height)
            return { iokit_abi::bad_argument, { } };

        std::uint64_t extent = target.allocation_size;
        if (surface_is_yuv422(target.pixel_format)) {
            const auto row_bytes = static_cast<std::uint64_t>(width) * 2U;
            if ((width & 1U) || row_bytes > target.bytes_per_row)
                return { iokit_abi::bad_argument, { } };
            extent =
                static_cast<std::uint64_t>(height - 1U) * target.bytes_per_row +
                row_bytes;
        } else if (request_size == base_request_size || !target.valid_nv12()) {
            return { iokit_abi::bad_argument, { } };
        }
        if (extent > request.destination_size ||
            !memory.accessible(target.base, static_cast<std::size_t>(extent),
                MemoryPermission::Write))
            return { iokit_abi::bad_argument, { } };

        const auto bytes = memory.read_bytes(source.base, size);
        if (!bytes)
            return { iokit_abi::bad_argument, { } };
        const auto pixels = decode_jpeg_argb(*bytes, width, height);
        if (!pixels)
            return { iokit_abi::unsupported, { } };
        if (!surfaces.write_argb(memory, target.id, *pixels))
            return { iokit_abi::bad_argument, { } };
        return { iokit_abi::success, std::vector<std::byte>(request_size) };
    }

    MethodResult encode_surface(AddressSpace& memory, SurfaceStore& surfaces,
        const Request& request, const SurfaceStore::Backing& source,
        const SurfaceStore::Backing& target, std::size_t request_size)
    {
        const bool h1 = request_size == h1_request_size;
        const auto width = request.width;
        const auto height = request.height;
        const auto count =
            static_cast<std::uint64_t>(source.width) * source.height;
        if (count > 8U * 1024U * 1024U)
            return { iokit_abi::unsupported, { } };
        const bool iosurface = h1 || request_size == ios4_request_size;
        if (iosurface) {
            if (!is_jpeg_buffer(target) ||
                (!surface_is_yuv422(source.pixel_format) &&
                    !source.valid_nv12()) ||
                request.source_size != source.allocation_size ||
                width > source.width || height > source.height ||
                request.x > source.width - width ||
                request.y > source.height - height)
                return { iokit_abi::bad_argument, { } };
        } else if ((request_size == base_request_size &&
                       !surface_is_yuv422(source.pixel_format)) ||
                   source.width != width || source.height != height ||
                   count * 2U > request.source_size) {
            return { iokit_abi::bad_argument, { } };
        }

        const auto pixels = surfaces.read_argb(memory, source.id);
        if (!pixels || pixels->size() != count)
            return { iokit_abi::bad_argument, { } };
        const auto first = std::size_t(request.y) * source.width + request.x;
        const auto length = std::size_t(height - 1U) * source.width + width;
        const auto encoded =
            encode_jpeg_argb(std::span { *pixels }.subspan(first, length),
                width, height, request.quality, source.width);
        if (!encoded)
            return { iokit_abi::unsupported, { } };
        if (encoded->size() > request.destination_size)
            return { iosurface ? io_return_overrun : iokit_abi::no_memory,
                { } };
        if (!surfaces.write_bytes(memory, target.id, *encoded))
            return { iokit_abi::no_memory, { } };

        std::vector<std::byte> output(request_size);
        write_word(output, h1 ? 16U : 24U,
            static_cast<std::uint32_t>(encoded->size()));
        return { iokit_abi::success, std::move(output) };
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
    state.iokit_services.emplace(
        object, KernelSharedState::IOKitService { std::string { service_class },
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
    const auto request = parse_request(method, inband_input);
    if (!surfaces || !request || inband_output_capacity < inband_input.size() ||
        !request->width || !request->height ||
        request->source_id == request->destination_id)
        return MethodResult { iokit_abi::bad_argument, { } };

    const auto source = surfaces->find(request->source_id);
    const auto destination = surfaces->find(request->destination_id);
    if (!source || !destination ||
        request->source_size > source->allocation_size ||
        request->destination_size > destination->allocation_size)
        return MethodResult { iokit_abi::bad_argument, { } };

    const auto handler =
        method == Selector::DecodeSurface ? decode_surface : encode_surface;
    return handler(memory, *surfaces, *request, *source, *destination,
        inband_input.size());
}

} // namespace ilemu::kernel_iokit::jpeg
