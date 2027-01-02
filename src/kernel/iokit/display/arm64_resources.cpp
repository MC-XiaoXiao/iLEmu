// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "../binary_serialization.hpp"
#include "arm64_swap_packet.hpp"
#include "foundation/surface_publication_gate.hpp"

#include "kernel/arm64_display_resources.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/file_page_cache.hpp"
#include "graphics/host_graphics.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/surface_transport_abi.hpp"
#include "kernel/iokit_abi.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <filesystem>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#ifdef ILEMU_HAS_LIBPLIST
#include <plist/plist.h>
#endif

namespace ilemu {
namespace {

    using Result = kernel_iokit::display::MethodResult;
    namespace abi = iokit_abi;
    constexpr auto io_read_write =
        MemoryPermission::Read | MemoryPermission::Write;
    constexpr auto metadata =
        surface_transport::io_surface_client_extended_metadata;
    constexpr std::uint32_t reference_header_size = 8;
    constexpr auto metadata_size =
        metadata.client_structure_size - reference_header_size;
    // The compact lock result has the same fixed fields and space for 32
    // plane records of 28 bytes each. The client advertises its wire size.
    constexpr std::uint32_t plane_offset = 72;
    constexpr std::uint32_t plane_stride = 28;
    constexpr std::uint32_t compact_size = plane_offset + 32 * plane_stride;

    Result metadata_reply(Result result, std::uint32_t capacity)
    {
        if (capacity < metadata_size &&
            result.inband_output.size() == metadata_size)
            result.inband_output.resize(compact_size);
        return result;
    }

    std::vector<std::byte> empty_surface_values()
    {
        return kernel_iokit::binary::Encoder::encode(
            std::map<std::string, kernel_iokit::binary::Property> { });
    }

    constexpr std::uint32_t maximum_surface_dimension = 4096;
    constexpr std::uint32_t maximum_surface_bytes = 64U * 1024U * 1024U;
    constexpr std::uint32_t native_pitch_alignment = 64;
    constexpr std::uint32_t native_offset_alignment = 64;
    constexpr std::uint32_t native_read_only = 1;
    constexpr std::uint32_t no_ycbcr_matrix = 0;
    constexpr std::uint32_t swap_layer_mask = 0x0f;
    constexpr std::uint32_t swap_background_bit = 0x80000000;

    // A shared anonymous object faults in the exact pages registered with
    // SurfaceStore. Mapping it into a sampler task does not itself access
    // the bytes (map_page_backings pins every publication before mapping).
    std::vector<std::shared_ptr<GuestPageBacking>> allocate_surface_pages(
        std::size_t size, std::shared_ptr<GuestFileBacking>& allocation)
    {
        allocation = std::make_shared<GuestFileBacking>(std::filesystem::path {}, 0, size);
        allocation->shared_anonymous_pages = std::make_shared<SharedAnonymousPages>();
        std::vector<std::shared_ptr<GuestPageBacking>> pages;
        pages.reserve(size / AddressSpace64::page_size);
        for (std::size_t offset = 0; offset < size; offset += AddressSpace64::page_size)
            pages.push_back(allocation->shared_anonymous_pages->at(offset));
        return pages;
    }

    std::uint32_t read_word(
        std::span<const std::byte> bytes, std::size_t offset)
    {
        std::uint32_t value = 0;
        for (std::size_t i = 0; i < 4; ++i)
            value |= std::to_integer<std::uint32_t>(bytes[offset + i])
                     << (i * 8U);
        return value;
    }

    void write_integer(std::span<std::byte> bytes, std::size_t offset,
        std::uint64_t value, std::size_t length = 4)
    {
        for (std::size_t i = 0; i < length; ++i)
            bytes[offset + i] = static_cast<std::byte>(value >> (i * 8U));
    }

    Result status(std::uint32_t error) { return { error, { }, { } }; }

    // Describe the luma plane for bi-planar formats. Packed CoreVideo
    // buffers can also be CPU-mapped independently of scanout support.
    constexpr std::uint32_t element_bytes_for_format(std::uint32_t format)
    {
        if (surface_is_nv12(format))
            return 1;
        if (const auto bytes = surface_mask_bytes(format))
            return bytes;
        if (format == 16U)
            return 2;
        if (format == surface_fourcc('b', '3', '2', 'a'))
            return 4;
        if (format == surface_fourcc('b', '6', '4', 'a'))
            return 8;
        return surface_bytes_per_pixel(format);
    }

    Result client_metadata(const SurfaceStore::Backing& surface,
        std::uint64_t address, std::uint64_t shared_address,
        std::uint32_t data_offset, std::uint32_t seed, bool wrapped_client_image)
    {
        if (surface.planes.size() >
            (compact_size - plane_offset) / plane_stride)
            return status(abi::bad_argument);
        if (wrapped_client_image) {
            address += data_offset;
            data_offset = 0;
        }
        std::vector<std::byte> result(metadata_size);
        const auto word = [&](std::size_t offset, std::uint32_t value) {
            write_integer(result, offset - reference_header_size, value);
        };
        write_integer(result,
            metadata.base_address_offset - reference_header_size, address, 8);
        // 64-bit IOSurfaceClient places the shared RO metadata pointer at +0x10.
        write_integer(result, metadata.base_address_offset + 8 - reference_header_size,
            shared_address, 8);
        word(metadata.identifier_offset, surface.id);
        word(metadata.allocation_size_offset,
            surface.allocation_size + data_offset);
        word(metadata.width_offset, surface.width);
        word(metadata.height_offset, surface.height);
        word(metadata.bytes_per_row_offset, surface.bytes_per_row);
        word(metadata.data_offset_offset, data_offset);
        word(metadata.pixel_format_offset, surface.pixel_format);
        word(metadata.plane_count_offset,
            static_cast<std::uint32_t>(surface.planes.size()));
        auto offset = plane_offset;
        for (const auto& plane : surface.planes) {
            write_integer(result, offset, plane.width);
            write_integer(result, offset + 4, plane.height);
            write_integer(result, offset + 8, plane.size);
            write_integer(result, offset + 12, data_offset + plane.offset);
            write_integer(result, offset + 16, plane.bytes_per_row);
            write_integer(result, offset + 24, plane.bytes_per_element, 2);
            write_integer(result, offset + 26, plane.element_width, 1);
            write_integer(result, offset + 27, plane.element_height, 1);
            offset += plane_stride;
        }
        word(0x48, seed);
        result[0x40 - reference_header_size] = static_cast<std::byte>(
            element_bytes_for_format(surface.pixel_format));
        result[0x42 - reference_header_size] = std::byte { 1 };
        result[0x43 - reference_header_size] = std::byte { 1 };
        return { abi::success, { }, std::move(result) };
    }

    struct SurfaceSpecification {
        SurfaceStore::Backing backing;
        std::optional<std::uint64_t> client_address;
        std::uint32_t data_offset;
        bool globally_visible;
        bool tiled;
        std::vector<std::byte> values;
    };

#ifdef ILEMU_HAS_LIBPLIST
    using Plist = std::unique_ptr<void, decltype(&plist_free)>;

    Plist property_list(const kernel_iokit::binary::Property& property)
    {
        using kernel_iokit::binary::Kind;
        const auto& bytes = property.value;
        const auto* data = reinterpret_cast<const char*>(bytes.data());
        Plist result { nullptr, plist_free };
        switch (property.kind) {
        case Kind::Dictionary:
            result.reset(plist_new_dict());
            for (const auto& [key, value] : property.dictionary_value) {
                auto child = property_list(value);
                if (!child || key.find('\0') != key.npos ||
                    plist_dict_set_item(result.get(), key.c_str(),
                        child.get()) != PLIST_ERR_SUCCESS)
                    return { nullptr, plist_free };
                child.release();
            }
            break;
        case Kind::Array:
            result.reset(plist_new_array());
            for (const auto& value : property.array_value) {
                auto child = property_list(value);
                if (!child || plist_array_append_item(result.get(),
                                  child.get()) != PLIST_ERR_SUCCESS)
                    return { nullptr, plist_free };
                child.release();
            }
            break;
        case Kind::Boolean:
            result.reset(
                plist_new_bool(!bytes.empty() && bytes[0] != std::byte { }));
            break;
        case Kind::Number: {
            std::uint64_t value = 0;
            for (std::size_t i = 0; i < std::min(bytes.size(), sizeof(value));
                ++i)
                value |= std::to_integer<std::uint64_t>(bytes[i]) << (8 * i);
            result.reset(plist_new_uint(value));
            break;
        }
        case Kind::String:
            if (std::ranges::find(bytes, std::byte { }) == bytes.end())
                result.reset(
                    plist_new_string(std::string(data, bytes.size()).c_str()));
            break;
        case Kind::Data:
            result.reset(plist_new_data(data, bytes.size()));
            break;
        }
        return result;
    }

    std::uint64_t integer_property(
        plist_t dictionary, const char* key, std::uint64_t default_value = 0)
    {
        const auto item = plist_dict_get_item(dictionary, key);
        if (!item)
            return default_value;
        if (plist_get_node_type(item) != PLIST_UINT)
            return std::numeric_limits<std::uint64_t>::max();
        std::uint64_t value = 0;
        plist_get_uint_val(item, &value);
        return value;
    }

    bool read_nv12_planes(plist_t array, SurfaceStore::Backing& backing)
    {
        if (!array || plist_get_node_type(array) != PLIST_ARRAY ||
            plist_array_get_size(array) != 2)
            return false;
        for (unsigned index = 0; index < 2; ++index) {
            const auto dict = plist_array_get_item(array, index);
            if (plist_get_node_type(dict) != PLIST_DICT)
                return false;
            SurfacePlane plane;
            const auto read = [&](const char* key, std::uint32_t& field,
                                  std::uint64_t fallback = 0) {
                const auto value = integer_property(dict, key, fallback);
                if (value > maximum_surface_bytes)
                    return false;
                field = static_cast<std::uint32_t>(value);
                return true;
            };
            if (!read("IOSurfacePlaneWidth", plane.width) ||
                !read("IOSurfacePlaneHeight", plane.height) ||
                !read("IOSurfacePlaneOffset", plane.offset) ||
                !read("IOSurfacePlaneBytesPerRow", plane.bytes_per_row) ||
                !read("IOSurfacePlaneBytesPerElement", plane.bytes_per_element,
                    1U << index) ||
                !read("IOSurfacePlaneElementWidth", plane.element_width, 1) ||
                !read("IOSurfacePlaneElementHeight", plane.element_height, 1) ||
                !read("IOSurfacePlaneSize", plane.size,
                    std::uint64_t { plane.height } * plane.bytes_per_row) ||
                plane.width > maximum_surface_dimension ||
                plane.height > maximum_surface_dimension)
                return false;
            backing.planes.push_back(plane);
        }
        return true;
    }

    Plist parse_iocf(std::span<const std::byte> input)
    {
        if (input.size() >= 4 &&
            read_word(input, 0) == kernel_iokit::binary::signature) {
            const auto property = kernel_iokit::binary::Decoder(input).decode();
            return property ? property_list(*property)
                            : Plist { nullptr, plist_free };
        }
        std::string_view xml { reinterpret_cast<const char*>(input.data()),
            input.size() };
        if (xml.ends_with('\0'))
            xml.remove_suffix(1);
        if (xml.empty() || xml.find('\0') != xml.npos)
            return { nullptr, plist_free };
        const auto document = std::string { "<plist version=\"1.0\">" } +
                              std::string { xml } + "</plist>";
        plist_t parsed = nullptr;
        plist_from_xml(document.data(),
            static_cast<std::uint32_t>(document.size()), &parsed);
        return { parsed, plist_free };
    }

    // IOCFUnserialize expects a NUL-terminated XML object without the
    // document header, DOCTYPE or enclosing plist element.
    std::vector<std::byte> serialize_iocf(plist_t value)
    {
        char* data = nullptr;
        std::uint32_t length = 0;
        plist_to_xml(value, &data, &length);
        const std::unique_ptr<char, decltype(&plist_mem_free)> storage { data,
            plist_mem_free };
        if (!data)
            return { };
        const std::string_view document { data, length };
        const auto header = document.find('>', document.find("<plist"));
        const auto footer = document.rfind("</plist>");
        if (header == document.npos || footer == document.npos ||
            footer <= header + 1)
            return { };
        const auto xml = document.substr(header + 1, footer - header - 1);
        const auto bytes = std::as_bytes(std::span { xml });
        std::vector<std::byte> result(bytes.begin(), bytes.end());
        result.push_back(std::byte { });
        return result;
    }

    Result surface_values(std::vector<std::byte>& values,
        std::uint32_t selector, std::span<const std::byte> input,
        std::uint32_t capacity)
    {
        constexpr std::uint32_t no_space =
            0xe00002db; // CopyValue retries with the new size.
        // All-keys requests need only the cached serialization.
        if (selector != 11) {
            if (input.empty() || input.back() != std::byte { } ||
                std::ranges::find(input, std::byte { }) != input.end() - 1)
                return status(abi::bad_argument);
            if (values.empty())
                return status(abi::success);
            if (input.size() == 1) {
                if (selector == 13) {
                    values.clear();
                    return status(abi::success);
                }
                if (values.size() > capacity)
                    return status(no_space);
                return { abi::success, { }, values };
            }
        }
        Plist dictionary = values.empty()
                               ? Plist { plist_new_dict(), plist_free }
                               : parse_iocf(values);
        auto dict = dictionary.get();
        if (!dict)
            return status(abi::no_memory);
        if (selector == 11) {
            // SetValue serializes [value, key] or [dictionary] for a bulk set.
            const auto array = parse_iocf(input);
            if (!array || plist_get_node_type(array.get()) != PLIST_ARRAY)
                return status(abi::bad_argument);
            const auto count = plist_array_get_size(array.get());
            const auto value = plist_array_get_item(array.get(), 0);
            if (count == 1 && plist_get_node_type(value) == PLIST_DICT) {
                if (plist_dict_merge(&dict, value) != PLIST_ERR_SUCCESS)
                    return status(abi::no_memory);
            } else if (count == 2) {
                const auto key = plist_get_string_ptr(
                    plist_array_get_item(array.get(), 1), nullptr);
                if (!key || !*key)
                    return status(abi::bad_argument);
                Plist copy { plist_copy(value), plist_free };
                if (!copy || plist_dict_set_item(dict, key, copy.get()) !=
                                 PLIST_ERR_SUCCESS)
                    return status(abi::no_memory);
                copy.release();
            } else {
                return status(abi::bad_argument);
            }
        } else {
            const auto key = reinterpret_cast<const char*>(input.data());
            const auto value = plist_dict_get_item(dict, key);
            if (!value)
                return status(abi::success);
            if (selector == 12) {
                auto reply = serialize_iocf(value);
                if (reply.empty())
                    return status(abi::no_memory);
                if (reply.size() > capacity)
                    return status(no_space);
                return { abi::success, { }, std::move(reply) };
            }
            plist_dict_remove_item(dict, key);
        }
        if (plist_dict_get_size(dict) == 0) {
            values.clear();
        } else {
            auto updated = serialize_iocf(dict);
            if (updated.empty())
                return status(abi::no_memory);
            if (updated.size() > Arm64DisplayResources::maximum_value_bytes)
                return status(no_space);
            values = std::move(updated);
        }
        return status(abi::success);
    }
#endif

    std::optional<SurfaceSpecification> surface_specification(
        std::span<const std::byte> input, std::uint32_t& error)
    {
        error = abi::bad_argument;
#ifdef ILEMU_HAS_LIBPLIST
        const auto plist = parse_iocf(input);
        const auto parsed = plist.get();
        if (!parsed || plist_get_node_type(parsed) != PLIST_DICT)
            return std::nullopt;

        const auto number = [parsed](const char* key,
                                std::uint64_t default_value = 0) {
            return integer_property(parsed, key, default_value);
        };
        SurfaceSpecification spec { };
        const auto format = number("IOSurfacePixelFormat");
        const auto data_offset = number("IOSurfaceOffset");
        if (format > std::numeric_limits<std::uint32_t>::max() ||
            data_offset >= maximum_surface_bytes)
            return std::nullopt;
        const auto pixel_format = static_cast<std::uint32_t>(format);
        const auto planes = plist_dict_get_item(parsed, "IOSurfacePlaneInfo");
        const bool planar = surface_is_nv12(pixel_format);
        if (planar ? !read_nv12_planes(planes, spec.backing)
                   : planes || !element_bytes_for_format(pixel_format))
            return std::nullopt;
        const auto& luma =
            planar ? spec.backing.planes.front() : SurfacePlane { };
        const auto width = number("IOSurfaceWidth", luma.width);
        const auto height = number("IOSurfaceHeight", luma.height);
        const auto pixel_bytes = element_bytes_for_format(pixel_format);
        if (width == 0 || width > maximum_surface_dimension || height == 0 ||
            height > maximum_surface_dimension ||
            (!planar &&
                number("IOSurfaceBytesPerElement", pixel_bytes) != pixel_bytes))
            return std::nullopt;

        const auto row_bytes = width * pixel_bytes;
        const auto pitch = number("IOSurfaceBytesPerRow", planar ? luma.bytes_per_row :
            (row_bytes + native_pitch_alignment - 1U) &
                ~std::uint64_t { native_pitch_alignment - 1U });
        if (pitch < row_bytes || pitch > maximum_surface_dimension * std::max(4U, pixel_bytes))
            return std::nullopt;
        // kIOSurfaceClientAddress serializes as IOSurfaceAddress. A client
        // bitmap need not include padding after its final row.
        for (const auto* key : { "IOSurfaceAddress", "IOSurfaceClientAddress" }) {
            if (!plist_dict_get_item(parsed, key))
                continue;
            const auto address = number(key);
            if (spec.client_address || !address ||
                address >= AddressSpace64::user_address_end - data_offset)
                return std::nullopt;
            spec.client_address = address + data_offset;
        }
        const auto padded_size = data_offset + height * pitch;
        auto minimum_bytes =
            spec.client_address ? padded_size - pitch + row_bytes : padded_size;
        for (const auto& plane : spec.backing.planes)
            minimum_bytes = std::max(
                minimum_bytes, data_offset + plane.offset + plane.size);
        const auto size = number("IOSurfaceAllocSize", minimum_bytes);
        if (size < minimum_bytes || size > maximum_surface_bytes)
            return std::nullopt;

        spec.backing.allocation_size =
            static_cast<std::uint32_t>(size - data_offset);
        spec.backing.width = static_cast<std::uint32_t>(width);
        spec.backing.height = static_cast<std::uint32_t>(height);
        spec.backing.bytes_per_row = static_cast<std::uint32_t>(pitch);
        spec.backing.pixel_format = pixel_format;
        if (planar && !spec.backing.valid_nv12())
            return std::nullopt;
        spec.data_offset = static_cast<std::uint32_t>(data_offset);
        if (const auto global =
                plist_dict_get_item(parsed, "IOSurfaceIsGlobal")) {
            if (plist_get_node_type(global) != PLIST_BOOLEAN)
                return std::nullopt;
            std::uint8_t value = 0;
            plist_get_bool_val(global, &value);
            spec.globally_visible = value != 0;
        }

        const auto tile = plist_dict_get_item(parsed, "IOSurfaceBufferTileMode");
        const auto tile_mode = [&] {
            if (tile && plist_get_node_type(tile) == PLIST_BOOLEAN) {
                std::uint8_t value = 0;
                plist_get_bool_val(tile, &value);
                return std::uint64_t { value };
            }
            return number("IOSurfaceBufferTileMode");
        }();
        const auto tile_format = number("IOSurfaceBufferTileFormat");
        if (tile_mode > std::numeric_limits<std::uint32_t>::max() ||
            tile_format > std::numeric_limits<std::uint32_t>::max())
            return std::nullopt;
        const auto matrix = plist_dict_get_item(parsed, "IOSurfaceYCbCrMatrix");
        // Mode 1 lets the renderer choose the GPU layout. The CPU pitch and
        // allocation still describe the shared linear view. An explicit tile
        // format would make the hardware-specific byte layout observable.
        if (tile_mode > 1 || tile_format != 0 || matrix) {
            error = abi::unsupported;
            return std::nullopt;
        }
        spec.tiled = tile_mode != 0;
        if (const auto values = plist_dict_get_item(parsed, "IOSurfaceValues")) {
            if (plist_get_node_type(values) != PLIST_DICT)
                return std::nullopt;
            if (plist_dict_get_size(values) != 0) {
                spec.values = serialize_iocf(values);
                if (spec.values.empty())
                    return std::nullopt;
            }
        }
        return spec;
#else
        static_cast<void>(input);
        return std::nullopt;
#endif
    }

} // namespace

// 64-bit IOSurfaceClient reads these shared fields directly, even without attachments.
// Only the guest mapping is read-only. All aliases share the same backing.
struct Arm64DisplayResources::DeferredSurface::SharedInfo {
    std::uint32_t accelerator { };
    std::atomic<std::uint32_t> compact_seed { };
    std::atomic<std::uint32_t> seed { };
    std::atomic<std::uint32_t> use_count { };
    std::atomic<std::uint32_t> values_seed { };
    std::atomic<std::uint32_t> values_size_or_matrix { };
    std::atomic<std::uint32_t> compact_values_size { };
};

Arm64DisplayResources::DeferredSurface::DeferredSurface(bool compact)
    : shared_ro(std::make_shared<GuestPageBacking>())
    , info(*new (shared_ro->bytes.data()) SharedInfo { })
    , values_size(
          compact ? info.compact_values_size : info.values_size_or_matrix)
    , seed(compact ? info.compact_seed : info.seed)
{
    static_assert(offsetof(SharedInfo, seed) == 0x08);
    static_assert(offsetof(SharedInfo, use_count) == 0x0c);
    static_assert(offsetof(SharedInfo, compact_seed) == 0x04);
    static_assert(offsetof(SharedInfo, values_seed) == 0x10);
    static_assert(offsetof(SharedInfo, values_size_or_matrix) == 0x14);
    static_assert(offsetof(SharedInfo, compact_values_size) == 0x18);
}

Arm64DisplayResources::SurfaceUse::~SurfaceUse()
{
    // Closing the connection or exiting drops outstanding uses too.
    retained.state->info.use_count -= count;
}

Result Arm64DisplayResources::Mapping::metadata(
    const SurfaceStore::Backing& surface, std::uint32_t data_offset) const
{
    return client_metadata(surface, address, shared_address, data_offset,
        state->seed.load(), state->storage != SurfaceStorage::Allocated);
}

void Arm64DisplayResources::Mapping::unmap(AddressSpace64& memory) const
{
    static_cast<void>(memory.unmap(address, size));
    if (shared_address)
        static_cast<void>(
            memory.unmap(shared_address, AddressSpace64::page_size));
}

Result Arm64DisplayResources::install_mapping(AddressSpace64& memory,
    Client client, const SurfaceStore::Backing& surface,
    std::uint32_t data_offset, Mapping mapping)
{
    bool registered = false;
    try {
        const auto shared = memory.map_page_backings(0,
            std::span { &mapping.state->shared_ro, 1 }, MemoryPermission::Read,
            AddressSpace64::user_page_size,
            { .maximum_permissions = MemoryPermission::Read,
                .inheritance = VmInheritance::None },
            std::nullopt, false);
        if (!shared) {
            mapping.unmap(memory);
            return status(abi::no_memory);
        }
        mapping.shared_address = *shared;
        // A zero attachment generation makes a fresh client reuse its
        // uninitialized local cache. Compact clients fetch an empty dictionary
        // even when the creator did not supply any attachments.
        if (surface_abi_ == SurfaceAbi::Compact &&
            !mapping.state->info.values_seed.load()) {
            if (mapping.state->values.empty())
                mapping.state->values = empty_surface_values();
            mapping.state->values_size =
                static_cast<std::uint32_t>(mapping.state->values.size());
            mapping.state->info.values_seed = 1;
        }
        auto reply = mapping.metadata(surface, data_offset);
        registered =
            surface_states_.insert_or_assign(surface.id, mapping.state).second;
        clients_[client].emplace(surface.id, std::move(mapping));
        return reply;
    } catch (const std::bad_alloc&) {
        mapping.unmap(memory);
        if (registered)
            surface_states_.erase(surface.id);
        if (const auto owner = clients_.find(client);
            owner != clients_.end() && owner->second.empty())
            clients_.erase(owner);
        return status(abi::no_memory);
    }
}

Arm64DisplayResources::Arm64DisplayResources(DisplayGeometry geometry)
    : display_ { geometry }
{
    surfaces_.reserve_identifier(abi::mobile_framebuffer_default_surface_id);
}

Arm64DisplayResources::NativeImage::~NativeImage()
{
    if (surface) {
        const auto key = surface->key();
        static_cast<void>(renderer->release(std::span { &key, 1 }));
    }
}

std::shared_ptr<Arm64DisplayResources::NativeImage> Arm64DisplayResources::create_native_image(
    const std::shared_ptr<GlesRenderer>& renderer, DisplayGeometry size, PerfSurfaceKind kind)
{
    auto image = std::make_shared<NativeImage>();
    image->renderer = renderer;
    image->surface = renderer->create_surface({ allocate_gles_renderer_owner(), 1 },
        { size.width, size.height, size.width * 4U, surface_pixel_format_bgra, kind });
    return image->surface ? image : nullptr;
}

bool Arm64DisplayResources::allocate_default_surface()
{
    if (default_surface_)
        return true;
    const auto width = display_.width();
    const auto height = display_.height();
    if (width > maximum_surface_dimension || height > maximum_surface_dimension)
        return false;
    constexpr auto pitch_mask = native_pitch_alignment - 1U;
    constexpr auto page_mask = AddressSpace64::user_page_size - 1U;
    SurfaceStore::Backing backing;
    backing.id = abi::mobile_framebuffer_default_surface_id;
    backing.width = width;
    backing.height = height;
    backing.pixel_format = surface_pixel_format_bgra;
    backing.bytes_per_row = (width * 4U + pitch_mask) & ~pitch_mask;
    backing.allocation_size = backing.bytes_per_row * height;
    const auto mapping_size =
        (backing.allocation_size + page_mask) & ~page_mask;
    auto state = std::make_shared<SurfaceState>(
        surface_abi_ == SurfaceAbi::Compact, true);
    auto pages = allocate_surface_pages(mapping_size, state->allocation);

    auto lease = surfaces_.publish_shared_pages(backing, 0, std::move(pages),
        SurfaceStore::SharedPageOwnership::NewlyAllocated);
    if (!lease)
        return false;
    surface_states_[backing.id] = state;
    default_surface_ = std::move(lease);
    default_surface_state_ = std::move(state);
    return true;
}

std::uint32_t Arm64DisplayResources::next_swap_token() noexcept
{
    const auto token = next_swap_token_++;
    if (next_swap_token_ == 0)
        next_swap_token_ = 1;
    return token;
}

void Arm64DisplayResources::set_powered_on(bool powered_on)
{
    if (!powered_on) {
        current_swap_token_.reset();
        queued_swaps_.clear();
    }
    display_.set_powered_on(powered_on);
}

std::shared_ptr<SurfaceTransportLease> Arm64DisplayResources::export_surface(
    std::uint32_t pid, std::uint32_t id) const
{
    if (!may_access_surface(pid, id))
        return { };
    // LP64 keeps process-local rights in clients_, separate from the shared
    // store. Only use a privileged lookup after resolving a client or port.
    auto lease = surfaces_.acquire_transport_lease(id, nullptr, SurfaceStore::Lookup::ResolvedMachPort);
    if (!lease)
        return { };
    auto state = surface_states_.at(id).lock();
    auto retained = std::make_shared<Transport>(
        Transport { std::move(lease), std::move(state) });
    // The common Mach port table holds the physical backing lease. This
    // owner also keeps the native seed and visibility alive while in transit.
    return { retained, retained->pages.get() };
}

std::optional<SurfaceStore::SharedPages>
Arm64DisplayResources::retain_surface_pages(
    std::uint32_t pid, std::uint32_t id) const
{
    auto retained = export_surface(pid, id);
    if (!retained)
        return std::nullopt;
    auto pages = surfaces_.shared_pages(id, SurfaceStore::Lookup::ResolvedMachPort);
    if (pages)
        pages->lease = std::move(retained);
    return pages;
}

bool Arm64DisplayResources::uses_tiled_gpu_view(
    const SurfaceStore::SharedPages& pages) const
{
    const auto found = surface_states_.find(pages.mapping.metadata.id);
    if (!pages.lease || found == surface_states_.end())
        return false;
    const auto state = found->second.lock();
    return state && state->tiled;
}

bool Arm64DisplayResources::write_surface_argb(AddressSpace64& memory,
    std::uint32_t pid, std::uint32_t id, std::span<const std::uint32_t> pixels)
{
    const auto surface = retain_surface_pages(pid, id);
    if (!surface)
        return false;
    SurfaceCpuAccessSet access;
    if (!SurfaceStore::pin_shared_argb_access(*surface, access))
        return false;
    const auto& info = surface->mapping.metadata;
    if (!surface_is_32bit(info.pixel_format) ||
        pixels.size() != std::size_t { info.width } * info.height)
        return false;
    const auto begin = clients_.lower_bound({ pid, 0 });
    for (auto it = begin; it != clients_.end() && it->first.first == pid;
        ++it) {
        const auto found = it->second.find(id);
        if (found == it->second.end())
            continue;
        const auto address = found->second.address + surface->data_offset;
        if (!memory.accessible(
                address, info.allocation_size, MemoryPermission::Write))
            continue;
        const auto current = memory.share_pages(
            found->second.address, found->second.size);
        if (!current || *current != surface->pages)
            continue;
        std::vector<std::byte> row(std::size_t { info.width } * 4U);
        for (std::uint32_t y = 0; y < info.height; ++y) {
            for (std::uint32_t x = 0; x < info.width; ++x) {
                auto pixel = pixels[std::size_t { y } * info.width + x];
                if (info.pixel_format == surface_pixel_format_rgba)
                    pixel = (pixel & 0xff00ff00U) | ((pixel & 0xffU) << 16U) |
                            ((pixel >> 16U) & 0xffU);
                write_integer(row, x * 4U, pixel);
            }
            if (!memory.write(
                    address + std::uint64_t { y } * info.bytes_per_row, row))
                return false;
        }
        found->second.state->published_seed = ++found->second.state->seed;
        return true;
    }
    return false;
}

std::shared_ptr<Arm64DisplayResources::DeferredSurface> Arm64DisplayResources::deferred_surface(
    const SurfaceStore::SharedPages& pages) const
{
    const auto state_it = surface_states_.find(pages.mapping.metadata.id);
    if (!pages.lease || state_it == surface_states_.end())
        return {};
    const auto state = state_it->second.lock();
    if (!state || state->storage != SurfaceStorage::Allocated)
        return {};
    return state;
}

bool Arm64DisplayResources::write_retained_surface_argb(
    const SurfaceStore::SharedPages& pages,
    std::span<const std::uint32_t> pixels, const HostRectangle& area)
{
    return write_retained_surface_argb(pages, pixels, area, {});
}

bool Arm64DisplayResources::write_retained_surface_argb(
    const SurfaceStore::SharedPages& pages,
    std::span<const std::uint32_t> pixels, const HostRectangle& area,
    std::span<std::uint64_t> expected_generations)
{
    return write_retained_surface_argb(pages, pixels, area, expected_generations,
        SurfaceStore::ArgbSource::FullSurface);
}

bool Arm64DisplayResources::write_retained_surface_argb(
    const SurfaceStore::SharedPages& pages,
    std::span<const std::uint32_t> pixels, const HostRectangle& area,
    std::span<std::uint64_t> expected_generations, SurfaceStore::ArgbSource source,
    std::optional<std::uint64_t>* published_generation)
{
    return publish_surface_argb(pages, pixels, area, expected_generations, source,
        published_generation, std::nullopt);
}

bool Arm64DisplayResources::fill_retained_surface_argb(const SurfaceStore::SharedPages& pages,
    std::uint32_t argb, const HostRectangle& area,
    std::optional<std::uint64_t>* published_generation)
{
    return publish_surface_argb(pages, {}, area, {}, SurfaceStore::ArgbSource::Rectangle,
        published_generation, argb);
}

bool Arm64DisplayResources::publish_surface_argb(
    const SurfaceStore::SharedPages& pages,
    std::span<const std::uint32_t> pixels, const HostRectangle& area,
    std::span<std::uint64_t> expected_generations, SurfaceStore::ArgbSource source,
    std::optional<std::uint64_t>* published_generation, std::optional<std::uint32_t> solid)
{
    const auto state_it = surface_states_.find(pages.mapping.metadata.id);
    if (!pages.lease || state_it == surface_states_.end())
        return false;
    const auto state = state_it->second.lock();
    SurfaceCpuAccessSet access;
    if (!SurfaceStore::pin_shared_argb_access(pages, access))
        return false;
    const auto& surface = pages.mapping.metadata;
    const HostRectangle full { 0, 0, surface.width, surface.height };
    auto* tracker = published_generation && area == full
        ? SurfaceStore::shared_page_tracker(pages) : nullptr;
    const auto before = tracker ? tracker->generation() : std::nullopt;
    if (published_generation)
        published_generation->reset();
    if (!state || !(solid ? SurfaceStore::fill_shared_argb(pages, *solid, area)
                          : SurfaceStore::write_shared_argb(
                                pages, pixels, area, expected_generations, source)))
        return false;
    state->published_seed = ++state->seed;
    if (before && tracker->generation() == *before + 1)
        *published_generation = *before + 1;
    return true;
}

kernel_iokit::display::MethodResult Arm64DisplayResources::import_surface(
    AddressSpace64& memory, std::uint32_t pid, std::uint32_t connection,
    std::uint32_t id, std::uint32_t output_capacity)
{
    if (output_capacity <
        (surface_abi_ == SurfaceAbi::Compact ? compact_size : metadata_size))
        return status(abi::bad_argument);
    return metadata_reply(
        lookup_surface(memory, { pid, connection }, id, true), output_capacity);
}

kernel_iokit::display::MethodResult Arm64DisplayResources::create_surface(
    AddressSpace64& memory, Client client, std::span<const std::byte> input,
    std::uint32_t output_capacity)
{
    std::uint32_t error;
    auto spec = surface_specification(input, error);
    if (!spec)
        return status(error);
    // A client can create a surface without first requesting the limits.
    // Never reinterpret existing shared pages after a buffer-size change.
    if (surface_abi_ == SurfaceAbi::Unknown) {
        if (output_capacity == compact_size)
            surface_abi_ = SurfaceAbi::Compact;
        else if (output_capacity >= metadata_size)
            surface_abi_ = SurfaceAbi::Extended;
        else
            return status(abi::bad_argument);
    }
    auto& surface = spec->backing;
    if (spec->client_address) {
        if (spec->globally_visible || spec->tiled)
            return status(abi::unsupported);
        return wrap_client_pages(memory, client, *spec->client_address,
            surface, std::move(spec->values));
    }
    constexpr auto page_mask = AddressSpace64::user_page_size - 1U;
    const auto mapped_size = static_cast<std::uint32_t>(
        (surface.allocation_size + spec->data_offset + page_mask) & ~page_mask);
    auto state =
        std::make_shared<SurfaceState>(surface_abi_ == SurfaceAbi::Compact,
            spec->globally_visible, SurfaceStorage::Allocated, spec->tiled);
    state->values = std::move(spec->values);
    state->values_size = static_cast<std::uint32_t>(state->values.size());
    auto pages = allocate_surface_pages(mapped_size, state->allocation);
    const auto address = memory.map_page_backings(0, pages, io_read_write,
        AddressSpace64::user_page_size, {}, std::nullopt, false);
    if (!address)
        return status(abi::no_memory);

    surface.id = surfaces_.allocate_identifier();
    surface.provenance.producer_process_id = client.first;
    surface.provenance.non_global = !spec->globally_visible;
    auto lease = surfaces_.publish_shared_pages(surface, spec->data_offset,
        std::move(pages), SurfaceStore::SharedPageOwnership::NewlyAllocated);
    if (!lease) {
        static_cast<void>(memory.unmap(*address, mapped_size));
        return status(abi::no_memory);
    }
    return install_mapping(memory, client, surface, spec->data_offset,
        { *address, mapped_size, 1, std::move(lease), std::move(state) });
}

kernel_iokit::display::MethodResult Arm64DisplayResources::wrap_client_image(
    AddressSpace64& memory, Client client, std::span<const std::byte> input)
{
    const auto base = std::uint64_t { read_word(input, 0) } |
        (std::uint64_t { read_word(input, 4) } << 32U);
    SurfaceStore::Backing backing;
    backing.width = read_word(input, 8);
    backing.height = read_word(input, 12);
    backing.pixel_format = read_word(input, 16);
    const auto element_bytes = read_word(input, 20);
    backing.bytes_per_row = read_word(input, 24);
    backing.allocation_size = read_word(input, 28);
    if (!surface_is_32bit(backing.pixel_format) &&
        !surface_mask_bytes(backing.pixel_format))
        return status(abi::unsupported);
    if (element_bytes != element_bytes_for_format(backing.pixel_format) ||
        backing.width == 0 || backing.width > maximum_surface_dimension ||
        backing.height == 0 || backing.height > maximum_surface_dimension ||
        backing.allocation_size == 0 || backing.allocation_size > maximum_surface_bytes)
        return status(abi::bad_argument);
    const auto row_bytes = std::uint64_t { backing.width } * element_bytes;
    const auto image_bytes = std::uint64_t { backing.height - 1U } *
        backing.bytes_per_row + row_bytes;
    if (row_bytes > backing.bytes_per_row || image_bytes > backing.allocation_size)
        return status(abi::bad_argument);
    return wrap_client_pages(memory, client, base, backing);
}

kernel_iokit::display::MethodResult Arm64DisplayResources::wrap_client_pages(
    AddressSpace64& memory, Client client, std::uint64_t base,
    SurfaceStore::Backing backing, std::vector<std::byte> values)
{
    if (base == 0 || base >= AddressSpace64::user_address_end ||
        backing.allocation_size > AddressSpace64::user_address_end - base)
        return status(abi::bad_argument);

    constexpr auto page_mask = AddressSpace64::page_size - 1U;
    const auto start = base & ~page_mask;
    const auto limit = (base + backing.allocation_size + page_mask) & ~page_mask;
    const auto mapping_size = static_cast<std::uint32_t>(limit - start);
    bool immutable = false;
    for (auto cursor = start; cursor < limit;) {
        const auto region = memory.region_at_or_after(cursor);
        if (!region || region->address > cursor ||
            (region->permissions != io_read_write &&
                region->permissions != MemoryPermission::Read))
            return status(abi::not_permitted);
        immutable |= region->permissions == MemoryPermission::Read;
        cursor = region->end;
    }
    const auto data_offset = static_cast<std::uint32_t>(base - start);
    std::optional<std::uint64_t> alias;
    try {
        std::optional<std::vector<std::shared_ptr<GuestPageBacking>>> pages;
        if (immutable) {
            // CoreGraphics also wraps immutable images. Snapshot just the
            // requested bytes, never export a writable alias of a read-only
            // mapping or any adjacent bytes in the first and last pages.
            pages.emplace();
            for (auto cursor = start; cursor < limit;
                cursor += AddressSpace64::page_size) {
                auto page = std::make_shared<GuestPageBacking>();
                const auto begin = std::max(base, cursor);
                const auto end = std::min(base + backing.allocation_size,
                    cursor + AddressSpace64::page_size);
                auto bytes =
                    std::span { page->bytes.data(), page->bytes.size() }
                        .subspan(begin - cursor, end - begin);
                if (!memory.copy_out(begin, bytes))
                    return status(abi::not_permitted);
                pages->push_back(std::move(page));
            }
        } else {
            pages = memory.share_pages(start, mapping_size);
            if (!pages)
                return status(abi::no_memory);
        }
        alias = memory.map_page_backings(0, *pages, io_read_write,
            AddressSpace64::user_page_size,
            { .maximum_permissions = io_read_write,
                .inheritance = VmInheritance::None },
            std::nullopt, false);
        if (!alias)
            return status(abi::no_memory);

        backing.id = surfaces_.allocate_identifier();
        backing.provenance.producer_process_id = client.first;
        backing.provenance.non_global = true;
        auto lease = surfaces_.publish_shared_pages(backing, data_offset, std::move(*pages));
        if (lease) {
            const bool whole_pages = data_offset == 0 && backing.allocation_size == mapping_size;
            auto state = std::make_shared<SurfaceState>(surface_abi_ == SurfaceAbi::Compact, false,
                whole_pages ? SurfaceStorage::WrappedPages : SurfaceStorage::WrappedPartialPages);
            state->values = std::move(values);
            state->values_size =
                static_cast<std::uint32_t>(state->values.size());
            return install_mapping(memory, client, backing, data_offset, { *alias, mapping_size, 1,
                std::move(lease), std::move(state) });
        }
    } catch (const std::bad_alloc&) {
        // Fall through to release the pixel alias.
    }
    if (alias)
        static_cast<void>(memory.unmap(*alias, mapping_size));
    return status(abi::no_memory);
}

kernel_iokit::display::MethodResult Arm64DisplayResources::lookup_surface(
    AddressSpace64& memory, Client client, std::uint32_t id, bool transferred)
{
    if (!transferred && !may_access_surface(client.first, id))
        return status(abi::not_found);
    const auto surface = surfaces_.shared_pages(id, SurfaceStore::Lookup::ResolvedMachPort);
    if (!surface)
        return status(abi::not_found);
    const auto state_entry = surface_states_.find(id);
    if (state_entry == surface_states_.end())
        return status(abi::not_found);
    auto state = state_entry->second.lock();
    if (!state)
        return status(abi::not_found);
    // A right retains the surface, but mapping a partial backing page into
    // another task would also expose bytes outside the wrapped image.
    if (state->storage == SurfaceStorage::WrappedPartialPages &&
        !may_access_surface(client.first, id))
        return status(abi::unsupported);
    const bool wrapped = state->storage != SurfaceStorage::Allocated;
    // Lookup observes the seed, not pixels. Keep the original multi-gate
    // barrier for wrappers and join any CPU publication already in progress.
    SurfaceCpuAccessSet access;
    auto* gate = SurfaceStore::shared_page_publication_gate(*surface);
    const auto producer = state->producer.lock();
    if (wrapped || !gate || gate->draining() || (producer && !producer->settle_seed())) {
        // A rejected overwrite may still need the original rollback image.
        if (!SurfaceStore::pin_shared_argb_access(*surface, access))
            return status(abi::ipc_error);
    } else if (gate->failed())
        return status(abi::ipc_error);
    if (const auto owner = clients_.find(client);
        owner != clients_.end() && owner->second.contains(id)) {
        const auto existing = owner->second.find(id);
        if (existing->second.references ==
            std::numeric_limits<std::uint32_t>::max())
            return status(abi::no_memory);
        ++existing->second.references;
        return existing->second.metadata(surface->mapping.metadata, surface->data_offset);
    }
    const auto& mapping = surface->mapping;
    VmMappingAttributes attributes { .inheritance = VmInheritance::Share };
    if (wrapped) {
        attributes.maximum_permissions = io_read_write;
        attributes.inheritance = VmInheritance::None;
    }
    // Keep the original resident mapping for CPU-only allocations and
    // wrappers. Only a live GPU producer needs a non-observing import.
    const auto address = state->allocation && producer
        ? memory.map_shared_object(0, mapping.mapping_size, io_read_write, state->allocation, false, attributes)
        : memory.map_page_backings(0, surface->pages, io_read_write,
              AddressSpace64::user_page_size, attributes, std::nullopt, false);
    if (!address)
        return status(abi::no_memory);
    return install_mapping(memory, client, mapping.metadata, surface->data_offset,
        { *address, mapping.mapping_size, 1, surface->lease, std::move(state) });
}

bool Arm64DisplayResources::may_access_surface(
    std::uint32_t pid, std::uint32_t id) const
{
    const auto found = surface_states_.find(id);
    if (found == surface_states_.end())
        return false;
    const auto state = found->second.lock();
    if (!state)
        return false;
    if (state->globally_visible)
        return true;
    const auto begin = clients_.lower_bound({ pid, 0 });
    for (auto it = begin; it != clients_.end() && it->first.first == pid;
        ++it) {
        if (it->second.contains(id))
            return true;
    }
    return false;
}

std::uint32_t Arm64DisplayResources::change_surface_use(
    Client client, std::uint32_t id, bool increment)
{
    if (!increment) {
        const auto use_client = uses_.find(client);
        if (use_client == uses_.end())
            return abi::not_found;
        const auto use = use_client->second.find(id);
        if (use == use_client->second.end())
            return abi::not_found;
        --use->second.retained.state->info.use_count;
        if (--use->second.count == 0) {
            use_client->second.erase(use);
            if (use_client->second.empty())
                uses_.erase(use_client);
            if (const auto cached = surface_states_.find(id);
                cached != surface_states_.end() && cached->second.expired())
                surface_states_.erase(cached);
        }
        return abi::success;
    }

    const auto owner = clients_.find(client);
    if (owner == clients_.end())
        return abi::not_found;
    const auto mapping = owner->second.find(id);
    if (mapping == owner->second.end())
        return abi::not_found;

    // Preserve the backing and its seed independently of the mapped lookup
    // reference. Holding it in use does not grant new lookup or export access.
    auto& total = mapping->second.state->info.use_count;
    if (total == std::numeric_limits<std::uint32_t>::max())
        return abi::no_memory;
    auto use = uses_[client].try_emplace(id,
        Transport { mapping->second.lease, mapping->second.state }).first;
    ++use->second.count;
    ++total;
    return abi::success;
}

kernel_iokit::display::MethodResult Arm64DisplayResources::surface_method(
    AddressSpace64& memory, std::uint32_t pid, std::uint32_t connection,
    std::uint32_t selector, std::span<const std::uint64_t> scalars,
    std::span<const std::byte> input, std::uint32_t scalar_output_capacity,
    std::uint32_t output_capacity)
{
    const Client client { pid, connection };
    // IOSurface initializes its root connection by querying five limits.
    // The selector for that request and the lock result size distinguish
    // the compact method table without consulting a firmware version.
    if (surface_abi_ == SurfaceAbi::Unknown && scalars.empty() &&
        input.empty() && !scalar_output_capacity && output_capacity == 20) {
        if (selector == 13)
            surface_abi_ = SurfaceAbi::Compact;
        else if (selector == 16)
            surface_abi_ = SurfaceAbi::Extended;
    }
    const bool compact = surface_abi_ == SurfaceAbi::Compact;
    const auto required_size = compact ? compact_size : metadata_size;
    if (compact) {
        switch (selector) {
        case 0:
        case 1:
        case 2:
        case 3:
            break;
        case 4:
        case 6: // Lookup and WrapClientImage
        case 9:
        case 10:
        case 11: // Set, copy and remove attachments
            selector += 2;
            break;
        case 5: { // SetYCbCrMatrix, read back directly from the shared page
            if (scalars.size() != 2 || scalars[0] > UINT32_MAX ||
                scalars[1] > UINT32_MAX || !input.empty() ||
                scalar_output_capacity || output_capacity)
                return status(abi::bad_argument);
            const auto owner = clients_.find(client);
            if (owner == clients_.end())
                return status(abi::not_found);
            const auto it =
                owner->second.find(static_cast<std::uint32_t>(scalars[0]));
            if (it == owner->second.end())
                return status(abi::not_found);
            it->second.state->info.values_size_or_matrix =
                static_cast<std::uint32_t>(scalars[1]);
            return status(abi::success);
        }
        case 13:
        case 14:
        case 15: // Limits and use counts
        case 21:
        case 22: // Tiling
            selector += 3;
            break;
        default:
            return status(abi::unsupported);
        }
    }
    switch (selector) {
    case 0: // IOSurfaceClientCreate
        if (scalars.empty() && !scalar_output_capacity &&
            (output_capacity >= required_size ||
                (surface_abi_ == SurfaceAbi::Unknown &&
                    output_capacity == compact_size)))
            return metadata_reply(
                create_surface(memory, client, input, output_capacity),
                output_capacity);
        break;
    case 6: // IOSurfaceClientLookup
        if (input.empty() && scalars.size() == 1 &&
            scalars.front() <= std::numeric_limits<std::uint32_t>::max() &&
            output_capacity >= required_size)
            return metadata_reply(
                lookup_surface(memory, client,
                    static_cast<std::uint32_t>(scalars.front())),
                output_capacity);
        break;
    case 8: // IOSurfaceClientWrapClientImage
        if (scalars.empty() && input.size() == 32 && scalar_output_capacity == 0 &&
            output_capacity >= required_size)
            return metadata_reply(wrap_client_image(memory, client, input), output_capacity);
        break;
    case 1: { // IOSurfaceClientRelease
        if (!input.empty() || scalars.size() != 1 ||
            scalars.front() > std::numeric_limits<std::uint32_t>::max())
            break;
        const auto owner = clients_.find(client);
        const auto id = static_cast<std::uint32_t>(scalars.front());
        if (owner == clients_.end())
            return status(abi::not_found);
        const auto mapping = owner->second.find(id);
        if (mapping == owner->second.end())
            return status(abi::not_found);
        if (--mapping->second.references == 0) {
            // Unmapping this alias does not consume the retained producer.
            mapping->second.unmap(memory);
            owner->second.erase(mapping);
            if (surface_states_.at(id).expired())
                surface_states_.erase(id);
        }
        return status(abi::success);
    }
    case 2: // IOSurfaceClientLock
    case 3: { // IOSurfaceClientUnlock
        if (!scalars.empty() || input.size() != 12 ||
            output_capacity < (selector == 2 ? required_size : 4U))
            break;
        const auto id = read_word(input, 0);
        const auto owner = clients_.find(client);
        if (owner == clients_.end())
            return status(abi::not_found);
        const auto mapping = owner->second.find(id);
        if (mapping == owner->second.end())
            return status(abi::not_found);
        const auto surface = surfaces_.shared_pages(id, SurfaceStore::Lookup::ResolvedMachPort);
        if (!surface)
            return status(abi::not_found);
        SurfaceCpuAccessSet access;
        if (!SurfaceStore::pin_shared_argb_access(*surface, access))
            return status(abi::ipc_error);
        auto& seed = mapping->second.state->seed;
        if (selector == 3) {
            if ((read_word(input, 4) & native_read_only) == 0)
                mapping->second.state->published_seed = ++seed;
            std::vector<std::byte> reply(4);
            write_integer(reply, 0, seed.load());
            return { abi::success, { }, std::move(reply) };
        }
        if ((read_word(input, 4) & native_read_only) == 0)
            mapping->second.state->published_seed = DeferredSurface::unpublished;
        return metadata_reply(
            mapping->second.metadata(
                surface->mapping.metadata, surface->data_offset),
            output_capacity);
    }
    case 10: { // IOSurfaceClientGetYCbCrMatrix
        if (!input.empty() || scalars.size() != 1 ||
            scalars.front() > std::numeric_limits<std::uint32_t>::max() ||
            scalar_output_capacity < 1 || output_capacity != 0)
            break;
        const auto owner = clients_.find(client);
        const auto id = static_cast<std::uint32_t>(scalars.front());
        if (owner == clients_.end() || !owner->second.contains(id))
            return status(abi::not_found);
        const auto surface = surfaces_.shared_mapping(id, SurfaceStore::Lookup::ResolvedMachPort);
        if (!surface)
            return status(abi::not_found);
        if (!surface_is_32bit(surface->metadata.pixel_format))
            return status(abi::unsupported);
        return { abi::success, { no_ycbcr_matrix }, { } };
    }
    case 11: // IOSurfaceClientSetValue
    case 12: // IOSurfaceClientCopyValue / CopyAllValues
    case 13: { // IOSurfaceClientRemoveValue / RemoveAllValues
        const auto header = compact ? 8U : 4U;
        const auto seed_size = compact ? 4U : 0U;
        if (!scalars.empty() || scalar_output_capacity != 0 ||
            input.size() <= header ||
            (selector != 12 && output_capacity != seed_size))
            break;
        const auto owner = clients_.find(client);
        if (owner == clients_.end())
            return status(abi::not_found);
        const auto mapping = owner->second.find(read_word(input, 0));
        if (mapping == owner->second.end())
            return status(abi::not_found);
#ifdef ILEMU_HAS_LIBPLIST
        auto& state = *mapping->second.state;
        const auto prefix = compact && selector == 12 ? 8U : 0U;
        if (output_capacity < prefix)
            return status(abi::bad_argument);
        auto reply = surface_values(
            state.values, selector, input.subspan(header), output_capacity - prefix);
        if (prefix && reply.return_code == abi::success) {
            reply.inband_output.insert(
                reply.inband_output.begin(), prefix, std::byte { });
            write_integer(reply.inband_output, 0, mapping->first);
            write_integer(
                reply.inband_output, 4, state.info.values_seed.load());
        }
        if (selector != 12 && reply.return_code == abi::success) {
            if (compact && state.values.empty())
                state.values = empty_surface_values();
            state.values_size = static_cast<std::uint32_t>(state.values.size());
            if (compact) {
                reply.inband_output.resize(seed_size);
                write_integer(reply.inband_output, 0, ++state.info.values_seed);
            }
        }
        return reply;
#else
        return status(abi::unsupported);
#endif
    }
    case 16: { // IOSurfaceClient initialization reads five size limits.
        if (!scalars.empty() || !input.empty() || output_capacity < 20)
            break;
        std::vector<std::byte> limits(20);
        write_integer(limits, 0, native_offset_alignment - 1U);
        write_integer(limits, 4, native_pitch_alignment - 1U);
        write_integer(limits, 8, maximum_surface_dimension * 4U);
        write_integer(limits, 12, maximum_surface_dimension);
        write_integer(limits, 16, maximum_surface_dimension);
        return { abi::success, { }, std::move(limits) };
    }
    case 17: // IOSurfaceIncrementUseCount
    case 18: // IOSurfaceDecrementUseCount
        if (!input.empty() || scalars.size() != 1 ||
            scalars.front() > std::numeric_limits<std::uint32_t>::max() ||
            scalar_output_capacity != 0 || output_capacity != 0)
            break;
        return status(change_surface_use(client,
            static_cast<std::uint32_t>(scalars.front()), selector == 17));
    case 24: // IOSurfaceClientSetTiled
    case 25: { // IOSurfaceClientIsTiled
        const bool setting = selector == 24;
        if (!input.empty() || scalars.size() != (setting ? 2U : 1U) ||
            scalars.front() > std::numeric_limits<std::uint32_t>::max() ||
            (setting ? scalar_output_capacity != 0 : scalar_output_capacity < 1) ||
            output_capacity != 0)
            break;
        const auto owner = clients_.find(client);
        const auto id = static_cast<std::uint32_t>(scalars.front());
        if (owner == clients_.end())
            return status(abi::not_found);
        const auto mapping = owner->second.find(id);
        if (mapping == owner->second.end())
            return status(abi::not_found);
        auto& state = *mapping->second.state;
        if (!setting)
            return { abi::success, { state.tiled ? 1U : 0U }, { } };
        if (scalars[1] > 1)
            return status(abi::unsupported);
        state.tiled = scalars[1] != 0;
        return status(abi::success);
    }
    default:
        return status(abi::unsupported);
    }
    return status(abi::bad_argument);
}

std::uint32_t Arm64DisplayResources::submit_swap(
    std::uint32_t pid, std::uint32_t connection, std::span<const std::byte> packet,
    std::uint32_t signaled_layers)
try
{
    namespace display = kernel_iokit::display;
    const bool three_plane = packet.size() == display::three_plane_size;
    display::ScanoutPacket expanded;
    if (three_plane) {
        expanded = display::expand_three_plane_swap(packet.first<display::three_plane_size>());
        packet = expanded;
    }
    // SwapBegin clears the working packet. SwapSetLayer marks only the
    // planes supplied by this transaction, so keep previously submitted planes
    // and their IOSurface leases until a later change replaces them.
    if (packet.size() != display::scanout_size)
        return abi::bad_argument;
    constexpr std::size_t surface_ids = 0x1c;
    constexpr std::size_t source_rectangles = 0x2c;
    constexpr std::size_t destination_rectangles = 0xcc;
    constexpr std::size_t enabled_planes = 0x10c;
    constexpr std::size_t completed_planes = 0x110;
    constexpr std::size_t background_color = 0x114;
    constexpr std::size_t transforms = 0x11c;
    const auto enabled = read_word(packet, enabled_planes) &
        (swap_layer_mask | swap_background_bit);
    if (enabled == 0)
        return abi::success;
    Swap swap { pid, connection, read_word(packet, 0x18), enabled,
        (read_word(packet, completed_planes) | signaled_layers | swap_background_bit) &
            enabled,
        read_word(packet, background_color), { } };

    const auto read_rect = [&](std::size_t offset) {
        const auto value = [&](std::size_t position) {
            return static_cast<float>(
                std::bit_cast<std::int32_t>(read_word(packet, position)));
        };
        return FramebufferRectangle {
            value(offset), value(offset + 4), value(offset + 8), value(offset + 12)
        };
    };
    for (std::size_t index = 0; index < swap.layers.size(); ++index) {
        const auto bit = 1U << index;
        if ((enabled & bit) == 0)
            continue;
        const auto id = read_word(packet, surface_ids + index * 4U);
        const auto source = read_rect(source_rectangles + index * 16U);
        const auto destination = read_rect(destination_rectangles + index * 16U);
        if (id == 0 || source.width == 0 || source.height == 0 ||
            destination.width == 0 || destination.height == 0) {
            swap.completed |= bit;
            continue;
        }
        if (source.width < 0 || source.height < 0 ||
            destination.width < 0 || destination.height < 0)
            return abi::bad_argument;
        if (read_word(packet, transforms + index * 4U) != 0)
            return abi::unsupported;
        auto pages = retain_surface_pages(pid, id);
        if (!pages)
            return abi::not_found;
        if (!surface_is_32bit(pages->mapping.metadata.pixel_format))
            return abi::unsupported;
        // Three-plane SwapEnd can be the only fence for a host GLI
        // producer. Settle this allocation's submitted work before scanout.
        // After retirement, require a completed write of this exact seed.
        if (three_plane && !(swap.completed & bit)) {
            if (const auto state = surface_states_.at(id).lock()) {
                const auto producer = state->producer.lock();
                if (producer ? producer->settle_seed()
                             : state->published_seed.load() == state->seed.load())
                    swap.completed |= bit;
            }
        }
        swap.layers[index] = {
            std::make_shared<SurfaceStore::SharedPages>(std::move(*pages)),
            source, destination
        };
    }
    // The GLI signal may arrive while this packet is queued. Identify real
    // display buffers before that signal, even for a CPU-composited layer.
    // Keep clipping, scaling and renderer validation in present_native().
    for (const auto& layer : swap.layers) {
        if (layer.surface) {
            if (auto state = deferred_surface(*layer.surface))
                state->scanout = true;
        }
    }
    if (queued_swaps_.empty() && swap.completed == swap.enabled)
        return present_swap(swap);

    queued_swaps_.push_back(std::move(swap));
    return abi::success;
} catch (const std::bad_alloc&) {
    return abi::no_memory;
}

std::optional<std::uint32_t> Arm64DisplayResources::signal_queued_swap(
    std::uint32_t token, std::uint32_t layer)
{
    if (layer >= layers_.size())
        return abi::bad_argument;
    const auto swap = std::ranges::find(queued_swaps_, token, &Swap::token);
    if (swap == queued_swaps_.end())
        return std::nullopt;
    const auto bit = 1U << layer;
    if ((swap->enabled & bit) == 0)
        return abi::bad_argument;
    swap->completed |= bit;
    return present_ready_swaps();
}

bool Arm64DisplayResources::has_queued_swap(std::optional<std::uint32_t> token) const
{
    return token ? std::ranges::find(queued_swaps_, *token, &Swap::token) !=
                       queued_swaps_.end()
                 : !queued_swaps_.empty();
}

void Arm64DisplayResources::cancel_queued_swaps(std::uint32_t connection)
{
    if (std::erase_if(queued_swaps_, [connection](const Swap& swap) {
            return swap.connection == connection;
        }) != 0) {
        static_cast<void>(present_ready_swaps());
    }
}

bool Arm64DisplayResources::cancel_queued_swap(std::uint32_t token, std::uint32_t layer)
{
    const auto swap = std::ranges::find(queued_swaps_, token, &Swap::token);
    if (swap == queued_swaps_.end() || layer >= swap->layers.size() ||
        !(swap->enabled & ~swap->completed & (1U << layer)))
        return false;
    queued_swaps_.erase(swap);
    static_cast<void>(present_ready_swaps());
    return true;
}

std::uint32_t Arm64DisplayResources::present_ready_swaps()
{
    auto status = abi::success;
    while (!queued_swaps_.empty() &&
           queued_swaps_.front().completed == queued_swaps_.front().enabled) {
        auto swap = std::move(queued_swaps_.front());
        queued_swaps_.pop_front();
        const auto result = present_swap(swap);
        if (status == abi::success)
            status = result;
    }
    return status;
}

bool Arm64DisplayResources::present_native(const std::array<Layer, 4>& layers,
    std::uint32_t background, std::uint32_t pid)
try
{
    const auto size = display_.geometry();
    std::array<std::shared_ptr<NativeImage>, 4> sources;
    std::shared_ptr<GlesRenderer> renderer;
    const auto inside = [](FramebufferRectangle r, std::uint32_t width, std::uint32_t height) {
        return r.x >= 0 && r.y >= 0 && r.x + r.width <= static_cast<float>(width) &&
            r.y + r.height <= static_cast<float>(height);
    };
    for (const auto& layer : layers) {
        if (!layer.surface)
            continue;
        const auto& m = layer.surface->mapping.metadata;
        // The packet contains integer rectangles. Keep the reference path
        // for clipping and scaling with its precise pixel-center rounding.
        if (layer.source.width != layer.destination.width ||
            layer.source.height != layer.destination.height ||
            !inside(layer.source, m.width, m.height) ||
            !inside(layer.destination, size.width, size.height))
            return false;
    }
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const auto& layer = layers[i];
        if (!layer.surface)
            continue;
        const auto state = deferred_surface(*layer.surface);
        if (!state || !SurfaceStore::shared_page_publication_gate(*layer.surface))
            continue;
        auto producer = state->producer.lock();
        auto image = producer ? producer->prepare_scanout(surfaces_) : nullptr;
        if (!image || !image->current.load(std::memory_order_acquire))
            continue;
        if (renderer && image->renderer != renderer)
            return false;
        renderer = image->renderer;
        sources[i] = std::move(image);
    }
    if (!renderer)
        return false;

    // Mixed swaps can upload a CPU overlay without observing the GPU base.
    for (std::size_t i = 0; i < layers.size(); ++i) {
        if (!layers[i].surface || sources[i])
            continue;
        const auto& pages = *layers[i].surface;
        const auto& m = pages.mapping.metadata;
        auto overlay = create_native_image(renderer, { m.width, m.height }, PerfSurfaceKind::CoreSurface);
        if (!overlay)
            return false;
        if (auto* gate = SurfaceStore::shared_page_publication_gate(pages)) {
            auto pin = gate->cpu_access();
            const auto info = SurfaceStore::read_frame_pinned(pages, pin);
            if (!info.frame)
                return false;
            overlay->surface->replace_cpu(info.frame->pixel_span());
        } else {
            auto pixels = SurfaceStore::read_shared_argb(pages);
            if (!pixels)
                return false;
            overlay->surface->replace_cpu(std::move(*pixels));
        }
        sources[i] = std::move(overlay);
    }

    // Never give the panel a mutable IOSurface. A frame reader can outlive
    // both the guest owner and this pool, including during a headless capture.
    auto slot = std::ranges::find_if(scanout_pool_, [&](const auto& item) {
        return !item || (item->renderer == renderer && !item->surface->presentation_leased());
    });
    if (slot == scanout_pool_.end())
        return false;
    if (!*slot)
        *slot = create_native_image(renderer, size, PerfSurfaceKind::Scanout);
    const auto scanout = *slot;
    if (!scanout)
        return false;
    const auto& output = scanout->surface;
    auto lease = make_host_surface_presentation_lease(output, scanout);
    auto encoder = renderer->create_command_encoder();
    const HostRectangle full { 0, 0, size.width, size.height };
    if (!encoder || !encoder->fill(output, full, background))
        return false;
    const auto rect = [](FramebufferRectangle r) {
        return HostRectangle { static_cast<std::int32_t>(r.x), static_cast<std::int32_t>(r.y),
            static_cast<std::uint32_t>(r.width), static_cast<std::uint32_t>(r.height) };
    };
    for (std::size_t i = 0; i < layers.size(); ++i) {
        if (sources[i] && !encoder->copy(sources[i]->surface, output,
                rect(layers[i].source), rect(layers[i].destination),
                HostCompositeMode::PremultipliedSourceOver))
            return false;
    }
    if (!encoder->submit(PerfSubmitReason::Compositor))
        return false;
    display_.replace_surface(output, [scanout, lease] {
        DisplayFrame frame;
        if (!scanout->renderer->read_surface(*scanout->surface, frame, PerfCpuMapReason::DeferredDisplayRead))
            throw std::runtime_error { "ARM64 scanout readback failed" };
        return std::move(frame.pixels);
    }, pid, [output] { return output->pixel_generation(); }, lease);
    return true;
} catch (const std::exception&) {
    return false;
}

std::uint32_t Arm64DisplayResources::present_cpu(const std::array<Layer, 4>& layers,
    std::uint32_t background, std::uint32_t pid)
{
    const auto geometry = display_.geometry();
    std::vector<std::uint32_t> pixels;
    DisplayFrame::SharedPixels shared;
    std::shared_ptr<const DisplayFrame> full_source;
    const bool single = std::ranges::count_if(layers,
        [](const auto& layer) { return bool(layer.surface); }) == 1;
    for (const auto& layer : layers) {
        if (!layer.surface)
            continue;
        // A full deferred publication already owns the exact CPU-oriented
        // pixels. Pin *before* consulting its generation: an outstanding GPU
        // draw has not changed the CPU version yet.
        const auto& backing = layer.surface->mapping.metadata;
        if (auto* gate = SurfaceStore::shared_page_publication_gate(*layer.surface)) {
            SurfaceStore::PublishedFrameInfo info;
            {
                auto pin = gate->cpu_access();
                if (!pin)
                    return abi::ipc_error;
                info = SurfaceStore::read_frame_pinned(*layer.surface, pin);
            }
            const auto& frame = info.frame;
            if (!frame)
                return abi::ipc_error;
            const FramebufferRectangle full { 0, 0, static_cast<float>(geometry.width),
                static_cast<float>(geometry.height) };
            if (single && backing.width == geometry.width && backing.height == geometry.height &&
                layer.source == full && layer.destination == full) {
                if (!background || info.coverage.all_opaque == true) {
                    shared = { frame, &frame->pixels };
                    break;
                }
                // read_frame_pinned returns an immutable publication. Reuse
                // the same blended pixels on a repeat, so DisplayState can
                // detect identity without comparing the entire framebuffer.
                if (background == last_cpu_background_ && last_cpu_source_.lock() == frame) {
                    shared = last_cpu_composite_.lock();
                    if (shared)
                        break;
                }
                full_source = frame;
            }
            blend_framebuffer_layer(pixels, geometry, frame->pixel_span(),
                { backing.width, backing.height }, layer.source, layer.destination, background, &info.coverage);
            continue;
        }
        auto source = SurfaceStore::read_shared_argb(*layer.surface);
        if (!source)
            return abi::ipc_error;
        blend_framebuffer_layer(pixels, geometry, *source,
            { backing.width, backing.height }, layer.source, layer.destination,
            background);
        recycle_pixel_buffer(std::move(*source));
    }
    if (!shared && pixels.empty()) {
        pixels = acquire_pixel_buffer(geometry.pixel_count());
        std::fill(pixels.begin(), pixels.end(), background);
    }
    if (full_source && !shared) {
        auto owned = std::make_shared<DisplayFrame>(geometry.width, geometry.height, 0, std::move(pixels));
        shared = { owned, &owned->pixels };
        last_cpu_source_ = full_source;
        last_cpu_background_ = background;
        last_cpu_composite_ = shared;
    }
    if (shared)
        display_.replace_shared_pixels(std::move(shared), pid);
    else
        display_.replace_pixels(std::move(pixels), pid);
    return abi::success;
}

std::uint32_t Arm64DisplayResources::present_swap(const Swap& swap)
try
{
    auto layers = layers_;
    for (std::size_t index = 0; index < layers.size(); ++index) {
        if ((swap.enabled & (1U << index)) != 0)
            layers[index] = swap.layers[index];
    }
    auto background = background_argb_;
    if ((swap.enabled & swap_background_bit) != 0) {
        const auto abgr = swap.background;
        background = (abgr & 0xff00ff00U) | ((abgr & 0xffU) << 16U) |
                     ((abgr >> 16U) & 0xffU);
    }
    if (!present_native(layers, background, swap.pid)) {
        const auto result = present_cpu(layers, background, swap.pid);
        if (result != abi::success)
            return result;
    }
    layers_ = std::move(layers);
    background_argb_ = background;
    display_.present(swap.pid);
    if (display_.powered_on())
        current_swap_token_ = swap.token;
    return abi::success;
} catch (const std::bad_alloc&) {
    return abi::no_memory;
}

bool Arm64DisplayResources::has_surface_client(
    std::uint32_t pid, std::uint32_t connection) const
{
    const Client client { pid, connection };
    return clients_.contains(client) || uses_.contains(client);
}

void Arm64DisplayResources::close_surface_client(
    AddressSpace64& memory, std::uint32_t pid, std::uint32_t connection)
{
    close_surface_client(&memory, pid, connection);
}

void Arm64DisplayResources::close_surface_client(
    AddressSpace64* memory, std::uint32_t pid, std::uint32_t connection)
{
    const Client client { pid, connection };
    if (const auto mappings = clients_.find(client); mappings != clients_.end()) {
        for (const auto& [id, mapping] : mappings->second) {
            if (memory)
                mapping.unmap(*memory);
        }
        clients_.erase(mappings);
    }
    uses_.erase(client);
    std::erase_if(surface_states_,
        [](const auto& item) { return item.second.expired(); });
}

void Arm64DisplayResources::retire_process(std::uint32_t pid)
{
    std::erase_if(
        clients_, [pid](const auto& item) { return item.first.first == pid; });
    std::erase_if(
        uses_, [pid](const auto& item) { return item.first.first == pid; });
    std::erase_if(surface_states_,
        [](const auto& item) { return item.second.expired(); });
}

} // namespace ilemu
