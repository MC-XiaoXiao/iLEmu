// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage GLES textures, framebuffers and their backing surface
// lifetimes.

#include "graphics/gles_resources.hpp"
#include "graphics/gles_texture_formats.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <mutex>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

#include "foundation/address_space.hpp"
#include "foundation/address_space64.hpp"
#include "graphics/gles_abi.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/gles_renderer_owner.hpp"
#include "graphics/host_graphics.hpp"
#include "graphics/surface_store.hpp"

namespace ilemu {
// Both retirements use the existing bounded owner lane. Retain the process
// owner while any image survives; renderer caches retain neither owner.
class GlesTextureTarget {
public:
    GlesTextureTarget(std::shared_ptr<GlesRenderer> renderer,
        std::shared_ptr<GlesRendererOwner> owner, HostSurfaceKey key)
        : owner_ { std::move(owner) }, target_ { std::move(renderer), key }
    {
    }
    [[nodiscard]] bool activate() { return target_.activate(); }

private:
    std::shared_ptr<GlesRendererOwner> owner_;
    GlesRendererOwner target_;
};

namespace {

    struct PixelLayout {
        std::uint32_t bytes_per_pixel { };
    };

    std::optional<PixelLayout> pixel_layout(
        std::uint32_t format, std::uint32_t type)
    {
        using namespace gles_abi;
        if (type == unsigned_byte) {
            switch (format) {
            case 0x1903: // GL_RED_EXT
            case alpha:
            case luminance:
                return PixelLayout { 1 };
            case 0x8227: // GL_RG_EXT
            case luminance_alpha:
                return PixelLayout { 2 };
            case rgb:
                return PixelLayout { 3 };
            case rgba:
            case bgra_apple:
                return PixelLayout { 4 };
            default:
                break;
            }
        }
        if (const auto size = gles_pixel_bytes(format, type))
            return PixelLayout { size };
        if ((type == unsigned_short_5_6_5 && format == rgb) ||
            ((type == unsigned_short_4_4_4_4 ||
                 type == unsigned_short_5_5_5_1) &&
                format == rgba)) {
            return PixelLayout { 2 };
        }
        return std::nullopt;
    }

    bool preserve_texels(std::uint32_t internal)
    {
        return GlesTextureFormat::find(internal) && internal != 0x8058;
    }

    std::uint32_t validate_upload(std::uint32_t internal, std::uint32_t format,
        std::uint32_t type, std::uint32_t pixels,
        const GlesResourceStore::Buffer* buffer)
    {
        using namespace gles_abi;
        if (!pixel_layout(format, type))
            return invalid_enum;
        if (const auto* sized = GlesTextureFormat::find(internal)) {
            if (sized->external != format || !sized->accepts(type))
                return invalid_operation;
        } else if (internal != rgba && internal != rgb &&
                   internal != luminance && internal != luminance_alpha &&
                   internal != alpha && internal != bgra_apple &&
                   internal != 0x1903 && internal != 0x8227)
            return invalid_value;
        else if (type != unsigned_byte && type != unsigned_short_5_6_5 &&
                 type != unsigned_short_4_4_4_4 &&
                 type != unsigned_short_5_5_5_1 && type != float_type &&
                 type != 0x140b)
            return invalid_operation;
        else if (internal != format &&
                 !(internal == rgba && format == bgra_apple) &&
                 !(internal == bgra_apple && format == rgba))
            return invalid_operation;
        if (buffer) {
            const auto alignment = type == unsigned_byte || type == 0x1400 ? 1U
                                   : type == unsigned_short || type == 0x1402 ||
                                           type == 0x140b ||
                                           type == unsigned_short_4_4_4_4 ||
                                           type == unsigned_short_5_5_5_1 ||
                                           type == unsigned_short_5_6_5
                                       ? 2U
                                       : 4U;
            if (pixels % alignment || buffer->mapped_address)
                return invalid_operation;
        }
        return no_error;
    }

    std::uint32_t expand(std::uint32_t value, std::uint32_t maximum)
    {
        return (value * 255U + maximum / 2U) / maximum;
    }

    std::uint32_t decode_pixel(std::span<const std::byte> bytes,
        std::uint32_t format, std::uint32_t type)
    {
        using namespace gles_abi;
        if ((type != unsigned_byte || (format != rgb && format != rgba)) &&
            gles_pixel_bytes(format, type))
            return gles_decode_pixel(bytes, format, type);
        const auto byte = [&](std::size_t index) {
            return std::to_integer<std::uint32_t>(bytes[index]);
        };
        std::uint32_t red { };
        std::uint32_t green { };
        std::uint32_t blue { };
        std::uint32_t alpha_value { 255 };
        if (type == unsigned_byte) {
            if (format == rgba) {
                red = byte(0);
                green = byte(1);
                blue = byte(2);
                alpha_value = byte(3);
            } else if (format == bgra_apple) {
                blue = byte(0);
                green = byte(1);
                red = byte(2);
                alpha_value = byte(3);
            } else if (format == rgb) {
                red = byte(0);
                green = byte(1);
                blue = byte(2);
            } else if (format == luminance) {
                red = green = blue = byte(0);
            } else if (format == luminance_alpha) {
                red = green = blue = byte(0);
                alpha_value = byte(1);
            } else if (format == alpha) {
                red = green = blue = 255U;
                alpha_value = byte(0);
            }
        } else {
            const auto packed = byte(0) | (byte(1) << 8U);
            if (type == unsigned_short_5_6_5) {
                red = expand((packed >> 11U) & 0x1fU, 0x1fU);
                green = expand((packed >> 5U) & 0x3fU, 0x3fU);
                blue = expand(packed & 0x1fU, 0x1fU);
            } else if (type == unsigned_short_4_4_4_4) {
                red = expand((packed >> 12U) & 0x0fU, 0x0fU);
                green = expand((packed >> 8U) & 0x0fU, 0x0fU);
                blue = expand((packed >> 4U) & 0x0fU, 0x0fU);
                alpha_value = expand(packed & 0x0fU, 0x0fU);
            } else {
                red = expand((packed >> 11U) & 0x1fU, 0x1fU);
                green = expand((packed >> 6U) & 0x1fU, 0x1fU);
                blue = expand((packed >> 1U) & 0x1fU, 0x1fU);
                alpha_value = (packed & 1U) != 0 ? 255U : 0U;
            }
        }
        return (alpha_value << 24U) | (red << 16U) | (green << 8U) | blue;
    }

    template <typename Memory, typename Address>
    std::optional<std::uint32_t> bitmap_backing_row_bytes(
        const Memory& memory, Address pixels, std::uint32_t width,
        std::uint32_t height, std::uint32_t visible_row_bytes)
    {
        // Some guest bitmap providers pass the pixel pointer following an
        // SBPC descriptor. Only a complete, matching descriptor can supply
        // the source pitch. Raw texture pointers do not require a header.
        const auto read_word = [&](Address address) -> std::optional<std::uint32_t> {
            if constexpr (std::is_same_v<Memory, AddressSpace>) {
                return memory.read32(address);
            } else {
                // Optional metadata must not fault a page preceding an
                // ordinary client allocation.
                std::array<std::byte, 4> bytes;
                if (!memory.copy_resident(address, bytes))
                    return std::nullopt;
                std::uint32_t value = 0;
                for (std::size_t n = 0; n < bytes.size(); ++n)
                    value |= std::to_integer<std::uint32_t>(bytes[n]) << (n * 8U);
                return value;
            }
        };
        if (pixels < 28U || read_word(pixels - 28U) != 0x43504253U ||
            read_word(pixels - 24U) != 1U || read_word(pixels - 16U) != width ||
            read_word(pixels - 12U) != height)
            return std::nullopt;
        const auto allocation_size = read_word(pixels - 20U);
        const auto row_bytes = read_word(pixels - 8U);
        if (!allocation_size || !row_bytes ||
            *row_bytes < visible_row_bytes ||
            *row_bytes > gles_abi::maximum_resource_bytes ||
            static_cast<std::uint64_t>(*row_bytes) * (height - 1U) +
                    visible_row_bytes > *allocation_size)
            return std::nullopt;
        return row_bytes;
    }

    std::optional<std::vector<std::byte>> pixel_bytes(AddressSpace& memory,
        const GlesResourceStore::Buffer* buffer, std::uint32_t start,
        std::size_t size)
    {
        if (!buffer)
            return memory.read_bytes(start, size);
        if (buffer->mapped_address || start > buffer->bytes.size() ||
            size > buffer->bytes.size() - start)
            return std::nullopt;
        const auto data = std::span { buffer->bytes }.subspan(start, size);
        return std::vector<std::byte>(data.begin(), data.end());
    }

    template <typename Memory, typename Address>
    std::optional<std::vector<std::uint32_t>> decode_image(Memory& memory,
        std::uint32_t width, std::uint32_t height, std::uint32_t format,
        std::uint32_t type, Address pixels, const GlesPixelUnpack& unpack,
        GlesClientBitmapProfile client_bitmap_profile,
        const GlesResourceStore::Buffer* unpack_buffer,
        std::vector<std::byte>* raw,
        std::optional<std::uint32_t> producer_row_bytes = std::nullopt)
    {
        constexpr bool legacy = std::is_same_v<Memory, AddressSpace>;
        const auto layout = pixel_layout(format, type);
        if (!layout || !valid_gles_pixel_alignment(unpack.alignment))
            return std::nullopt;
        std::vector<std::uint32_t> result(
            static_cast<std::size_t>(width) * height, 0);
        if (raw) {
            if (result.size() >
                gles_abi::maximum_resource_bytes / layout->bytes_per_pixel)
                return std::nullopt;
            raw->resize(result.size() * layout->bytes_per_pixel);
        }
        if ((!pixels && !unpack_buffer) || width == 0 || height == 0)
            return result;
        const auto row_bytes =
            static_cast<std::uint64_t>(width) * layout->bytes_per_pixel;
        const auto row_length =
            unpack.row_length != 0U ? unpack.row_length : width;
        const auto source_row_bytes =
            static_cast<std::uint64_t>(row_length) * layout->bytes_per_pixel;
        std::optional<std::uint32_t> backing_row_bytes;
        if (!unpack_buffer && unpack.row_bytes == 0U && unpack.row_length == 0U &&
            unpack.skip_rows == 0U && unpack.skip_pixels == 0U &&
            row_bytes <= std::numeric_limits<std::uint32_t>::max()) {
            backing_row_bytes = bitmap_backing_row_bytes(memory, pixels,
                width, height, static_cast<std::uint32_t>(row_bytes));
            if (!backing_row_bytes && producer_row_bytes &&
                *producer_row_bytes >= row_bytes)
                backing_row_bytes = producer_row_bytes;
        }
        // The SGX543 client bitmap path aligns alpha and luminance/alpha
        // rows to 32 bytes. The alignment is in bytes, independent of the
        // number of components in each pixel.
        // Keep explicit pixel-store state and firmware bitmap descriptors
        // authoritative, and leave other source formats on GLES alignment.
        const auto source_alignment =
            !unpack_buffer && client_bitmap_profile ==
                    GlesClientBitmapProfile::Sgx543AlignedClientBitmap &&
                    (format == gles_abi::alpha ||
                        format == gles_abi::luminance_alpha) &&
                    type == gles_abi::unsigned_byte &&
                    unpack.alignment == 1U && unpack.row_length == 0U &&
                    unpack.skip_rows == 0U && unpack.skip_pixels == 0U &&
                    !backing_row_bytes
                ? 32U
                : unpack.alignment;
        const auto stride =
            unpack.row_bytes != 0U
                ? static_cast<std::uint64_t>(unpack.row_bytes)
                : backing_row_bytes
                    ? static_cast<std::uint64_t>(*backing_row_bytes)
                    : (source_row_bytes + source_alignment - 1U) &
                          ~static_cast<std::uint64_t>(source_alignment - 1U);
        if (stride > gles_abi::maximum_resource_bytes)
            return std::nullopt;
        const auto skipped = stride * unpack.skip_rows +
            std::uint64_t { unpack.skip_pixels } * layout->bytes_per_pixel;
        const auto total = stride * (height - 1U) + row_bytes;
        constexpr auto last_address = std::numeric_limits<Address>::max();
        if (total > gles_abi::maximum_resource_bytes || skipped > last_address - pixels)
            return std::nullopt;
        const auto start = std::uint64_t { pixels } + skipped;
        if (total - 1U > last_address - start)
            return std::nullopt;

        std::vector<std::byte> source;
        std::size_t batch_rows = 1;
        if constexpr (legacy) {
            auto contents = pixel_bytes(memory, unpack_buffer, static_cast<Address>(start),
                static_cast<std::size_t>(total));
            if (!contents)
                return std::nullopt;
            source = std::move(*contents);
        } else {
            // Padding and skipped columns need not be resident.
            if (stride == row_bytes) {
                if (format == gles_abi::bgra_apple && type == gles_abi::unsigned_byte &&
                    !raw && std::endian::native == std::endian::little) {
                    if (!memory.copy_out(start, std::as_writable_bytes(std::span { result })))
                        return std::nullopt;
                    return result;
                }
                batch_rows = std::min<std::size_t>(height,
                    std::max<std::size_t>(1, 65536 / row_bytes));
            }
            source.resize(batch_rows * row_bytes);
        }
        for (std::size_t y = 0; y < height; y += batch_rows) {
            const auto rows = std::min<std::size_t>(batch_rows, height - y);
            auto input = std::span { source }.first(rows * row_bytes);
            if constexpr (legacy) {
                input = std::span { source }.subspan(y * stride, row_bytes);
            } else if (!memory.copy_out(start + y * stride, input)) {
                return std::nullopt;
            }
            if (raw)
                std::copy(input.begin(), input.end(), raw->data() + row_bytes * y);
            auto* out = result.data() + y * width;
            const auto count = rows * width;
            if (type == gles_abi::unsigned_byte) {
                const auto decode = [&](unsigned components, auto unpack_pixel) {
                    const auto* data = reinterpret_cast<const unsigned char*>(input.data());
                    for (std::size_t i = 0; i < count; ++i)
                        out[i] = unpack_pixel(data + components * i);
                };
                using namespace gles_abi;
                switch (format) {
                case 0x1903:
                    decode(1, [](auto p) { return 0xff000000U | (unsigned(p[0]) << 16); });
                    continue;
                case 0x8227:
                    decode(2, [](auto p) {
                        return 0xff000000U | (unsigned(p[0]) << 16) | (unsigned(p[1]) << 8);
                    });
                    continue;
                case bgra_apple:
                    decode(4, [](auto p) {
                        return (unsigned(p[3]) << 24) | (unsigned(p[2]) << 16) | (unsigned(p[1]) << 8) | p[0];
                    });
                    continue;
                case rgba:
                    decode(4, [](auto p) {
                        return (unsigned(p[3]) << 24) | (unsigned(p[0]) << 16) | (unsigned(p[1]) << 8) | p[2];
                    });
                    continue;
                case rgb:
                    decode(3, [](auto p) {
                        return 0xff000000U | (unsigned(p[0]) << 16) | (unsigned(p[1]) << 8) | p[2];
                    });
                    continue;
                case alpha:
                    decode(1, [](auto p) {
                        return (unsigned(p[0]) << 24) | (legacy ? 0xffffffU : 0U);
                    });
                    continue;
                case luminance:
                    decode(1, [](auto p) { return 0xff000000U | p[0] * 0x10101U; });
                    continue;
                case luminance_alpha:
                    decode(2, [](auto p) {
                        return (unsigned(p[1]) << 24) | p[0] * 0x10101U;
                    });
                    continue;
                }
            }
            for (std::size_t i = 0; i < count; ++i) {
                const auto pixel = decode_pixel(input.subspan(
                    i * layout->bytes_per_pixel, layout->bytes_per_pixel), format, type);
                out[i] = !legacy && format == gles_abi::alpha ? pixel & 0xff000000U : pixel;
            }
        }
        return result;
    }

    // PVRTC stores one 64-bit word per 4x4 (4bpp) or 8x4 (2bpp) texel region.
    // The guest firmware normally lets the PowerVR driver decode these words;
    // keeping the decoder here makes compressed uploads follow the same
    // resource lifetime and host-surface path as ordinary GLES textures.
    constexpr std::uint32_t compressed_rgb_pvrtc_2bpp = 0x8c01;
    constexpr std::uint32_t compressed_rgba_pvrtc_2bpp = 0x8c03;
    constexpr std::uint32_t compressed_rgb_pvrtc_4bpp = 0x8c00;
    constexpr std::uint32_t compressed_rgba_pvrtc_4bpp = 0x8c02;

    struct PvrtcColour {
        int red { };
        int green { };
        int blue { };
        int alpha { };
    };

    struct PvrtcWord {
        std::uint32_t modulation { };
        std::uint32_t colour { };
    };

    constexpr int extend_4_to_5(int value)
    {
        return (value << 1) | (value >> 3);
    }

    PvrtcColour pvrtc_colour_a(std::uint32_t value)
    {
        if ((value & 0x8000U) != 0) {
            return { static_cast<int>((value >> 10U) & 0x1fU),
                static_cast<int>((value >> 5U) & 0x1fU),
                extend_4_to_5((value >> 1U) & 0x0fU), 15 };
        }
        const auto blue = static_cast<int>((value >> 1U) & 0x07U);
        return { extend_4_to_5((value >> 8U) & 0x0fU),
            extend_4_to_5((value >> 4U) & 0x0fU),
            (blue << 2) | (blue >> 1),
            static_cast<int>((value >> 11U) & 0x0eU) };
    }

    PvrtcColour pvrtc_colour_b(std::uint32_t value)
    {
        if ((value & 0x80000000U) != 0) {
            return { static_cast<int>((value >> 26U) & 0x1fU),
                static_cast<int>((value >> 21U) & 0x1fU),
                static_cast<int>((value >> 16U) & 0x1fU), 15 };
        }
        return { extend_4_to_5((value >> 24U) & 0x0fU),
            extend_4_to_5((value >> 20U) & 0x0fU),
            extend_4_to_5((value >> 16U) & 0x0fU),
            static_cast<int>((value >> 27U) & 0x0eU) };
    }

    PvrtcColour interpolate_colour(const PvrtcColour& top_left,
        const PvrtcColour& top_right, const PvrtcColour& bottom_left,
        const PvrtcColour& bottom_right, std::uint32_t x, std::uint32_t y,
        std::uint32_t width, std::uint32_t height)
    {
        const auto interpolate = [&](int PvrtcColour::*channel) {
            const auto left = static_cast<int>(width - x);
            const auto right = static_cast<int>(x);
            const auto top = static_cast<int>(height - y);
            const auto bottom = static_cast<int>(y);
            return (top_left.*channel * left + top_right.*channel * right) *
                       top +
                   (bottom_left.*channel * left +
                       bottom_right.*channel * right) * bottom;
        };
        // Interpolate in PVRTC's 5-bit RGB and 4-bit alpha precision before
        // expanding the result to 8 bits. An 8-wide word doubles the weights.
        const auto rgb_shift = width == 8U ? 2 : 1;
        const auto expand_rgb = [&](int value) {
            return (value >> rgb_shift) + (value >> (rgb_shift + 5));
        };
        const auto alpha = interpolate(&PvrtcColour::alpha);
        return { expand_rgb(interpolate(&PvrtcColour::red)),
            expand_rgb(interpolate(&PvrtcColour::green)),
            expand_rgb(interpolate(&PvrtcColour::blue)),
            (alpha >> (rgb_shift - 1)) + (alpha >> (rgb_shift + 3)) };
    }

    std::uint32_t pvrtc_twiddle(std::uint32_t width, std::uint32_t height,
        std::uint32_t x, std::uint32_t y)
    {
        auto minimum = width;
        auto maximum = y;
        if (height < width) {
            minimum = height;
            maximum = x;
        }
        std::uint32_t result = 0;
        std::uint32_t source_bit = 1;
        std::uint32_t destination_bit = 1;
        std::uint32_t shift = 0;
        while (source_bit < minimum) {
            if ((y & source_bit) != 0)
                result |= destination_bit;
            if ((x & source_bit) != 0)
                result |= destination_bit << 1U;
            source_bit <<= 1U;
            destination_bit <<= 2U;
            ++shift;
        }
        maximum >>= shift;
        return result | (maximum << (shift * 2U));
    }

    bool is_power_of_two(std::uint32_t value)
    {
        return value != 0 && (value & (value - 1U)) == 0;
    }

    template<class Memory, class Address>
    std::optional<std::vector<std::uint32_t>> decode_pvrtc(Memory& memory,
        std::uint32_t width, std::uint32_t height, std::uint32_t format,
        std::uint32_t image_size, Address pixels,
        const GlesResourceStore::Buffer* unpack_buffer)
    {
        const auto two_bpp = format == compressed_rgb_pvrtc_2bpp ||
                             format == compressed_rgba_pvrtc_2bpp;
        const auto has_alpha = format == compressed_rgba_pvrtc_2bpp ||
                               format == compressed_rgba_pvrtc_4bpp;
        const auto block_width = two_bpp ? 8U : 4U;
        const auto minimum_width = two_bpp ? 16U : 8U;
        const auto minimum_height = 8U;
        if (width == 0 || height == 0 ||
            width > gles_abi::maximum_texture_dimension ||
            height > gles_abi::maximum_texture_dimension) {
            return std::nullopt;
        }

        const auto padded_width = std::max(width, minimum_width);
        const auto padded_height = std::max(height, minimum_height);
        const auto word_count_x =
            std::max(2U, (padded_width + block_width - 1U) / block_width);
        const auto word_count_y = std::max(2U, (padded_height + 3U) / 4U);
        const auto decoded_width = word_count_x * block_width;
        const auto decoded_height = word_count_y * 4U;
        const auto word_count =
            static_cast<std::uint64_t>(word_count_x) * word_count_y;
        const auto compressed_bytes = word_count * 8U;
        const auto decoded_pixels =
            static_cast<std::uint64_t>(decoded_width) * decoded_height;
        if (compressed_bytes > image_size ||
            compressed_bytes > gles_abi::maximum_resource_bytes ||
            decoded_pixels >
                gles_abi::maximum_resource_bytes / sizeof(std::uint32_t) ||
            compressed_bytes > std::numeric_limits<std::uint32_t>::max()) {
            return std::nullopt;
        }
        if ((!pixels && !unpack_buffer) || compressed_bytes == 0)
            return std::nullopt;
        std::optional<std::vector<std::byte>> source;
        if constexpr (std::is_same_v<Memory, AddressSpace64>) {
            if (compressed_bytes != image_size || !memory.copy_out(pixels, source.emplace(image_size)))
                return std::nullopt;
        } else {
            source = pixel_bytes(memory, unpack_buffer, pixels, static_cast<std::size_t>(compressed_bytes));
        }
        if (!source)
            return std::nullopt;

        const auto read_word = [&](std::uint64_t byte_offset) {
            const auto read32 = [&](std::uint64_t offset) {
                return std::to_integer<std::uint32_t>((*source)[offset]) |
                       (std::to_integer<std::uint32_t>((*source)[offset + 1U])
                           << 8U) |
                       (std::to_integer<std::uint32_t>((*source)[offset + 2U])
                           << 16U) |
                       (std::to_integer<std::uint32_t>((*source)[offset + 3U])
                           << 24U);
            };
            return PvrtcWord { read32(byte_offset), read32(byte_offset + 4U) };
        };

        const auto wrap = [](int value, std::uint32_t extent) {
            const auto signed_extent = static_cast<int>(extent);
            value %= signed_extent;
            return static_cast<std::uint32_t>(
                value < 0 ? value + signed_extent : value);
        };
        const auto twiddled =
            is_power_of_two(word_count_x) && is_power_of_two(word_count_y);
        const auto word_at = [&](int x, int y) {
            const auto wrapped_x =
                static_cast<std::uint32_t>(wrap(x, word_count_x));
            const auto wrapped_y =
                static_cast<std::uint32_t>(wrap(y, word_count_y));
            const auto index = twiddled
                                   ? pvrtc_twiddle(word_count_x, word_count_y,
                                         wrapped_x, wrapped_y)
                                   : wrapped_y * word_count_x + wrapped_x;
            return read_word(static_cast<std::uint64_t>(index) * 8U);
        };

        std::vector<std::uint32_t> decoded(
            static_cast<std::size_t>(decoded_pixels), 0U);
        const auto word_height = 4U;
        const auto half_width = block_width / 2U;
        const auto half_height = word_height / 2U;
        const auto modulation_index = [](std::uint32_t x, std::uint32_t y) {
            return static_cast<std::size_t>(x) * 8U + y;
        };
        const int replication[4] = { 0, 3, 5, 8 };

        for (int word_y = -1; word_y < static_cast<int>(word_count_y) - 1;
            ++word_y) {
            for (int word_x = -1; word_x < static_cast<int>(word_count_x) - 1;
                ++word_x) {
                const auto p = word_at(word_x, word_y);
                const auto q = word_at(word_x + 1, word_y);
                const auto r = word_at(word_x, word_y + 1);
                const auto s = word_at(word_x + 1, word_y + 1);
                std::array<int, 16 * 8> modulation_values { };
                std::array<int, 16 * 8> modulation_modes { };

                const auto unpack = [&](const PvrtcWord& word,
                                        std::uint32_t offset_x,
                                        std::uint32_t offset_y) {
                    auto mode = word.colour & 1U;
                    auto bits = word.modulation;
                    if (two_bpp) {
                        if (mode != 0) {
                            if ((bits & 1U) != 0) {
                                mode = (bits & (1U << 20U)) != 0 ? 3U : 2U;
                                // The center code's low bit signals the
                                // direction only for the H/V-only modes.
                                bits = (bits & ~(1U << 20U)) |
                                       ((bits & (1U << 21U)) >> 1U);
                            }
                            bits = (bits & 2U) != 0 ? bits | 1U : bits & ~1U;
                            for (std::uint32_t y = 0; y < 4; ++y) {
                                for (std::uint32_t x = 0; x < 8; ++x) {
                                    modulation_modes[modulation_index(
                                        x + offset_x, y + offset_y)] =
                                        static_cast<int>(mode);
                                    if (((x ^ y) & 1U) == 0) {
                                        modulation_values[modulation_index(
                                            x + offset_x, y + offset_y)] =
                                            static_cast<int>(bits & 3U);
                                        bits >>= 2U;
                                    }
                                }
                            }
                        } else {
                            for (std::uint32_t y = 0; y < 4; ++y) {
                                for (std::uint32_t x = 0; x < 8; ++x) {
                                    modulation_modes[modulation_index(
                                        x + offset_x, y + offset_y)] = 0;
                                    modulation_values[modulation_index(
                                        x + offset_x, y + offset_y)] =
                                        (bits & 1U) != 0 ? 3 : 0;
                                    bits >>= 1U;
                                }
                            }
                        }
                        return;
                    }
                    for (std::uint32_t y = 0; y < 4; ++y) {
                        for (std::uint32_t x = 0; x < 4; ++x) {
                            modulation_modes[modulation_index(x + offset_x,
                                y + offset_y)] = static_cast<int>(mode);
                            auto value = static_cast<int>(bits & 3U);
                            if (mode != 0) {
                                static constexpr int values[4] = { 0, 4, 14,
                                    8 };
                                value = values[value];
                            } else {
                                value *= 3;
                                if (value > 3)
                                    --value;
                            }
                            modulation_values[modulation_index(
                                x + offset_x, y + offset_y)] = value;
                            bits >>= 2U;
                        }
                    }
                };
                unpack(p, 0, 0);
                unpack(q, block_width, 0);
                unpack(r, 0, word_height);
                unpack(s, block_width, word_height);

                const auto modulation_at = [&](std::uint32_t x,
                                               std::uint32_t y) {
                    const auto index = modulation_index(x, y);
                    if (!two_bpp)
                        return modulation_values[index];
                    const auto mode = modulation_modes[index];
                    if (mode == 0 || ((x ^ y) & 1U) == 0)
                        return replication[modulation_values[index]];
                    const auto value_at = [&](int nx, int ny) {
                        return replication[modulation_values[modulation_index(
                            static_cast<std::uint32_t>(nx),
                            static_cast<std::uint32_t>(ny))]];
                    };
                    if (mode == 1)
                        return (value_at(static_cast<int>(x) - 1,
                                    static_cast<int>(y)) +
                                   value_at(static_cast<int>(x) + 1,
                                       static_cast<int>(y)) +
                                   value_at(static_cast<int>(x),
                                       static_cast<int>(y) - 1) +
                                   value_at(static_cast<int>(x),
                                       static_cast<int>(y) + 1) +
                                   2) /
                               4;
                    if (mode == 2)
                        return (value_at(static_cast<int>(x) - 1,
                                    static_cast<int>(y)) +
                                   value_at(static_cast<int>(x) + 1,
                                       static_cast<int>(y)) +
                                   1) /
                               2;
                    return (value_at(
                                static_cast<int>(x), static_cast<int>(y) - 1) +
                               value_at(static_cast<int>(x),
                                   static_cast<int>(y) + 1) +
                               1) /
                           2;
                };

                std::array<PvrtcColour, 32> upscaled_a { };
                std::array<PvrtcColour, 32> upscaled_b { };
                for (std::uint32_t y = 0; y < word_height; ++y) {
                    for (std::uint32_t x = 0; x < block_width; ++x) {
                        const auto colour_a = interpolate_colour(
                            pvrtc_colour_a(p.colour), pvrtc_colour_a(q.colour),
                            pvrtc_colour_a(r.colour), pvrtc_colour_a(s.colour),
                            x, y, block_width, word_height);
                        const auto colour_b = interpolate_colour(
                            pvrtc_colour_b(p.colour), pvrtc_colour_b(q.colour),
                            pvrtc_colour_b(r.colour), pvrtc_colour_b(s.colour),
                            x, y, block_width, word_height);
                        const auto index =
                            static_cast<std::size_t>(y * block_width + x);
                        upscaled_a[index] = colour_a;
                        upscaled_b[index] = colour_b;
                    }
                }
                const auto blend_pixel = [&](const PvrtcColour& a,
                                             const PvrtcColour& b, int value) {
                    const auto punch_through = value > 10;
                    if (punch_through)
                        value -= 10;
                    value = std::clamp(value, 0, 8);
                    PvrtcColour result { (a.red * (8 - value) + b.red * value) /
                                             8,
                        (a.green * (8 - value) + b.green * value) / 8,
                        (a.blue * (8 - value) + b.blue * value) / 8,
                        punch_through
                            ? 0
                            : (a.alpha * (8 - value) + b.alpha * value) / 8 };
                    if (!has_alpha)
                        result.alpha = 255;
                    return result;
                };
                std::array<PvrtcColour, 32> pixels_in_word { };
                for (std::uint32_t y = 0; y < word_height; ++y) {
                    for (std::uint32_t x = 0; x < block_width; ++x) {
                        const auto value =
                            modulation_at(x + half_width, y + half_height);
                        const auto index =
                            static_cast<std::size_t>(y * block_width + x);
                        pixels_in_word[index] = blend_pixel(
                            upscaled_a[index], upscaled_b[index], value);
                    }
                }
                const auto store = [&](std::uint32_t x, std::uint32_t y,
                                       const PvrtcColour& colour) {
                    const auto red = static_cast<std::uint32_t>(
                        std::clamp(colour.red, 0, 255));
                    const auto green = static_cast<std::uint32_t>(
                        std::clamp(colour.green, 0, 255));
                    const auto blue = static_cast<std::uint32_t>(
                        std::clamp(colour.blue, 0, 255));
                    const auto alpha = static_cast<std::uint32_t>(
                        std::clamp(colour.alpha, 0, 255));
                    decoded[static_cast<std::size_t>(y) * decoded_width +
                            static_cast<std::size_t>(x)] =
                        (alpha << 24U) | (red << 16U) | (green << 8U) | blue;
                };
                for (std::uint32_t y = 0; y < half_height; ++y) {
                    for (std::uint32_t x = 0; x < half_width; ++x) {
                        const auto p_x = wrap(word_x, word_count_x) *
                            block_width + x + half_width;
                        const auto p_y = wrap(word_y, word_count_y) *
                            word_height + y + half_height;
                        const auto q_x = wrap(word_x + 1, word_count_x) *
                            block_width + x;
                        const auto q_y = p_y;
                        const auto r_x = p_x;
                        const auto r_y = wrap(word_y + 1, word_count_y) *
                            word_height + y;
                        const auto s_x = q_x;
                        const auto s_y = r_y;
                        store(p_x, p_y, pixels_in_word[y * block_width + x]);
                        store(q_x, q_y,
                            pixels_in_word[y * block_width + x + half_width]);
                        store(r_x, r_y,
                            pixels_in_word[(y + half_height) * block_width +
                                           x]);
                        store(s_x, s_y,
                            pixels_in_word[(y + half_height) * block_width + x +
                                           half_width]);
                    }
                }
            }
        }

        std::vector<std::uint32_t> result(
            static_cast<std::size_t>(width) * height, 0U);
        for (std::uint32_t y = 0; y < height; ++y) {
            std::copy_n(
                decoded.data() + static_cast<std::size_t>(y) * decoded_width,
                width, result.data() + static_cast<std::size_t>(y) * width);
        }
        return result;
    }

    std::optional<GlesResourceStore::TextureLevel> decode_surface(
        AddressSpace& memory, const SurfaceStore& surfaces,
        const SurfaceStore::Backing& backing, std::uint32_t image_format)
    {
        if (backing.width > gles_abi::maximum_texture_dimension ||
            backing.height > gles_abi::maximum_texture_dimension) {
            return std::nullopt;
        }
        const auto pixel_count =
            static_cast<std::uint64_t>(backing.width) * backing.height;
        if (pixel_count >
            gles_abi::maximum_resource_bytes / sizeof(std::uint32_t)) {
            return std::nullopt;
        }
        if (surface_is_nv12(backing.pixel_format) &&
            image_format != gles_abi::bgra_apple) {
            // CoreVideo binds the planes independently for shader conversion.
            // The shader needs the original sample values, including range.
            const auto layout =
                pixel_layout(image_format, gles_abi::unsigned_byte);
            if (!backing.valid_nv12() || !layout ||
                (layout->bytes_per_pixel != 1 && layout->bytes_per_pixel != 2))
                return std::nullopt;
            const auto index = layout->bytes_per_pixel - 1;
            const auto& plane = backing.planes[index];
            const auto width = backing.width >> index;
            const auto height = backing.height >> index;
            auto pixels = decode_image(memory, width, height, image_format,
                gles_abi::unsigned_byte, backing.base + plane.offset,
                GlesPixelUnpack { .row_bytes = plane.bytes_per_row },
                GlesClientBitmapProfile::Standard, nullptr, nullptr);
            if (!pixels)
                return std::nullopt;
            return GlesResourceStore::TextureLevel { width, height,
                image_format, std::move(*pixels), backing.id, 0 };
        }
        auto pixels = surfaces.read_argb(memory, backing.id);
        if (!pixels || pixels->size() != pixel_count)
            return std::nullopt;
        return GlesResourceStore::TextureLevel { backing.width, backing.height,
            gles_abi::bgra_apple, std::move(*pixels), backing.id, 0, { }, 0 };
    }

} // namespace

std::optional<std::vector<std::uint32_t>> unpack_gles_pvrtc(AddressSpace64& memory,
    std::uint32_t width, std::uint32_t height, std::uint32_t format,
    std::uint32_t size, std::uint64_t address)
{
    return decode_pvrtc(memory, width, height, format, size, address, nullptr);
}

std::uint32_t generate_texture_mipmaps(
    GlesResourceStore& resources, std::uint32_t name, bool cube,
    std::optional<std::uint32_t> uploaded_level)
try {
    auto* texture = resources.texture(name);
    if (!texture)
        return gles_abi::invalid_operation;
    const auto first = uploaded_level.value_or(0U);
    if (uploaded_level && !texture->generate_mipmap)
        return gles_abi::no_error;
    if (!texture->levels.contains(first))
        return gles_abi::invalid_operation;
    const auto& base = texture->levels.at(first);
    if (uploaded_level && (!base.width || !base.height))
        return gles_abi::no_error;
    if (!uploaded_level && (!std::has_single_bit(base.width) ||
            !std::has_single_bit(base.height) ||
            std::ranges::find(gles_abi::compressed_formats, base.internal_format) !=
                gles_abi::compressed_formats.end() ||
            (cube && base.width != base.height)))
        return gles_abi::invalid_operation;
    const auto faces = cube ? 6U : 1U;
    for (auto face = 0U; face < faces; ++face) {
        const auto it = texture->levels.find(first + face * gles_abi::cube_face_stride);
        if (it == texture->levels.end() || it->second.width != base.width ||
            it->second.height != base.height ||
            it->second.internal_format != base.internal_format ||
            it->second.pixels().size() !=
                static_cast<std::size_t>(base.width) * base.height)
            return gles_abi::invalid_operation;
    }
    // Average 2x2 footprints, including the last texel when an odd
    // dimension would otherwise leave an unpaired row or column.
    for (auto face = 0U; face < faces; ++face) {
        auto level = first + face * gles_abi::cube_face_stride;
        auto* source = &texture->levels.at(level);
        while (source->width > 1U || source->height > 1U) {
            if (texture->immutable_format &&
                level % gles_abi::cube_face_stride + 1 >=
                    texture->immutable_levels)
                break;
            const auto w = std::max(1U, source->width / 2U);
            const auto h = std::max(1U, source->height / 2U);
            const auto error = resources.allocate_texture_2d(
                name, ++level, base.internal_format, w, h);
            if (error != gles_abi::no_error)
                return error;
            auto& next = texture->levels.at(level);
            next.pixel_type = base.pixel_type;
            auto& output = next.writable_pixels();
            const auto input = source->pixels();
            for (auto y = 0U; y < h; ++y) {
                const auto top = y * 2U;
                const auto bottom = y + 1 == h ? source->height : top + 2U;
                for (auto x = 0U; x < w; ++x) {
                    const auto left = x * 2U;
                    const auto right = x + 1 == w ? source->width : left + 2U;
                    const auto count = (right - left) * (bottom - top);
                    std::array<std::uint32_t, 4> sums { };
                    for (auto row = top; row < bottom; ++row) {
                        for (auto col = left; col < right; ++col) {
                            const auto pixel = input[row * source->width + col];
                            for (auto c = 0U; c < 4U; ++c)
                                sums[c] += (pixel >> (8U * c)) & 255U;
                        }
                    }
                    for (auto c = 0U; c < 4U; ++c)
                        output[y * w + x] |=
                            ((sums[c] + count / 2U) / count) << (8U * c);
                }
            }
            source = &next;
        }
    }
    return gles_abi::no_error;
} catch (const std::bad_alloc&) {
    return gles_abi::out_of_memory;
}

std::uint32_t gles_client_pixel_bytes(std::uint32_t format, std::uint32_t type)
{
    const auto layout = pixel_layout(format, type);
    return layout ? layout->bytes_per_pixel : 0U;
}

std::uint32_t unpack_gles_texture_2d(AddressSpace64& memory,
    std::uint32_t width, std::uint32_t height, std::uint32_t internal_format,
    std::uint32_t format, std::uint32_t type, std::uint64_t pixels,
    const GlesPixelUnpack& unpack,
    std::vector<std::uint32_t>& result,
    std::optional<std::uint32_t> producer_row_bytes)
{
    using namespace gles_abi;
    const auto base_format = [](std::uint32_t value) {
        return value == alpha || value == luminance || value == luminance_alpha ||
            value == rgb || value == rgba || value == bgra_apple || value == 0x1903 || value == 0x8227;
    };
    if (!base_format(format) || (type != unsigned_byte && type != unsigned_short_5_6_5 &&
            type != unsigned_short_4_4_4_4 && type != unsigned_short_5_5_5_1))
        return invalid_enum;
    if (internal_format == 0x8058) { // RGBA8_OES
        if (type != unsigned_byte)
            return invalid_operation;
        internal_format = rgba;
    }
    if (!base_format(internal_format) || width > maximum_texture_dimension ||
        height > maximum_texture_dimension ||
        std::uint64_t { width } * height * sizeof(std::uint32_t) > maximum_resource_bytes)
        return invalid_value;
    // APPLE_texture_format_BGRA8888 accepts BGRA bytes for RGBA storage.
    if ((internal_format == bgra_apple ? rgba : internal_format) != (format == bgra_apple ? rgba : format) ||
        !pixel_layout(format, type))
        return invalid_operation;
    auto decoded = decode_image(memory, width, height, format, type, pixels,
        unpack, GlesClientBitmapProfile::Standard, nullptr, nullptr,
        producer_row_bytes);
    if (!decoded)
        return invalid_value;
    result = std::move(*decoded);
    return no_error;
}

std::array<std::uint32_t, 6> GlesResourceStore::component_bits(
    std::uint32_t format, std::uint32_t type)
{
    using namespace gles_abi;
    if (const auto* sized = GlesTextureFormat::find(format))
        return sized->bits;
    if (etc2(format)) {
        if (format < 0x9272)
            return { 11 };
        if (format < 0x9274)
            return { 11, 11 };
        return { 8, 8, 8, format < 0x9276 ? 0U : format < 0x9278 ? 1U : 8U };
    }
    if (type == unsigned_short_5_6_5 || format == 0x8d62U)
        return { 5, 6, 5, 0, 0, 0 };
    if (type == unsigned_short_4_4_4_4 || format == 0x8056U)
        return { 4, 4, 4, 4, 0, 0 };
    if (type == unsigned_short_5_5_5_1 || format == 0x8057U)
        return { 5, 5, 5, 1, 0, 0 };
    switch (format) {
    case 0:
        return { };
    case depth_component16:
        return { 0, 0, 0, 0, 16, 0 };
    case depth_component24:
        return { 0, 0, 0, 0, 24, 0 };
    case depth24_stencil8:
        return { 0, 0, 0, 0, 24, 8 };
    case stencil_index8:
        return { 0, 0, 0, 0, 0, 8 };
    case alpha:
        return { 0, 0, 0, 8, 0, 0 };
    case luminance:
    case rgb:
    case 0x8051U:
    case compressed_rgb_pvrtc_2bpp:
    case compressed_rgb_pvrtc_4bpp:
        return { 8, 8, 8, 0, 0, 0 };
    default:
        return { 8, 8, 8, 8, 0, 0 };
    }
}

struct GlesResourceStore::TextureLevel::Etc2 {
    std::vector<std::byte> bytes;
    std::once_flag decoded;
    std::vector<std::uint32_t> pixels;
};

void GlesResourceStore::TextureLevel::set_etc2(std::vector<std::byte> bytes)
{
    etc2_ = std::make_shared<Etc2>();
    etc2_->bytes = std::move(bytes);
    drop_pixel_cache();
}

std::span<const std::uint32_t> GlesResourceStore::TextureLevel::decoded_pixels() const
{
    std::call_once(etc2_->decoded, [this] {
        etc2_->pixels = gles_decode_etc2(etc2_->bytes, internal_format, width, height);
    });
    return etc2_->pixels;
}

std::span<const std::uint32_t> GlesResourceStore::TextureLevel::upload_pixels(
    std::vector<std::uint32_t>& scratch) const
{
    if (!etc2_)
        return pixels();
    scratch = gles_decode_etc2(etc2_->bytes, internal_format, width, height);
    return scratch;
}

std::uint32_t GlesResourceStore::TextureLevel::compressed_size() const
{
    if (std::ranges::find(gles_abi::compressed_formats, internal_format) ==
        gles_abi::compressed_formats.end())
        return 0;
    if (gles_abi::etc2(internal_format)) {
        const auto bytes = internal_format == 0x9272 ||
                                   internal_format == 0x9273 ||
                                   internal_format >= 0x9278
                               ? 16U
                               : 8U;
        return bytes * ((width + 3) / 4) * ((height + 3) / 4) * depth;
    }
    const auto block = (internal_format & 1U) ? 8U : 4U;
    return 8U * std::max(2U, (width + block - 1U) / block) *
           std::max(2U, (height + 3U) / 4U);
}

std::uint32_t GlesResourceStore::TextureLevel::base_format() const
{
    if (const auto* sized = GlesTextureFormat::find(internal_format))
        return sized->external;
    if (gles_abi::etc2(internal_format))
        return internal_format < 0x9272   ? 0x1903U
               : internal_format < 0x9274 ? 0x8227U
               : internal_format < 0x9276 ? gles_abi::rgb
                                          : gles_abi::rgba;
    switch (internal_format) {
    case gles_abi::alpha:
    case gles_abi::luminance:
    case gles_abi::luminance_alpha:
    case gles_abi::rgb:
        return internal_format;
    case compressed_rgb_pvrtc_2bpp:
    case compressed_rgb_pvrtc_4bpp:
        return gles_abi::rgb;
    default:
        return gles_abi::rgba;
    }
}

std::uint64_t GlesResourceStore::allocate_texture_revision()
{
    const auto revision = next_texture_revision_++;
    if (next_texture_revision_ == 0)
        next_texture_revision_ = 1;
    return revision;
}

void GlesResourceStore::reset()
{
    if (mapping_memory_) {
        for (const auto& [name, buffer] : buffers_) {
            static_cast<void>(name);
            if (buffer.mapping_lease)
                mapping_memory_->unmap_mapping_lease(buffer.mapping_lease);
        }
        mapping_memory_ = nullptr;
    }
    samplers_.clear();
    next_sampler_ = 1;
    invalidate_textures();
    textures_.clear();
    frozen_ = {};
    frozen_count_ = 0;
    buffers_.clear();
    generated_buffers_.clear();
    next_texture_ = 1;
    next_buffer_ = 1;
    next_texture_revision_ = 1;
}

void GlesResourceStore::inherit_state(
    const GlesResourceStore& parent, AddressSpace& memory)
{
    reset();
    samplers_ = parent.samplers_;
    next_sampler_ = parent.next_sampler_;
    // Independent native lifetime references preserve the fork write barrier
    // even for callers consulting a level's owner count directly.
    for (const auto& [name, texture] : parent.textures_)
        textures_.emplace(name, std::make_shared<Texture>(*texture));
    buffers_ = parent.buffers_;
    // AddressSpace::clone copies the lease table along with the COW pages.
    // Only the child's copy of a live mapping may be unmapped by this store.
    for (auto& [name, buffer] : buffers_) {
        static_cast<void>(name);
        if (!buffer.mapping_lease)
            continue;
        if (parent.mapping_memory_ != &memory &&
            memory.read_mapping_lease(buffer.mapping_lease, 0, { })) {
            mapping_memory_ = &memory;
        } else {
            buffer.mapping_lease = 0;
            buffer.mapped_address = buffer.mapped_offset = 0;
            buffer.mapped_length = buffer.mapped_access = 0;
        }
    }
    generated_buffers_ = parent.generated_buffers_;
    next_texture_ = parent.next_texture_;
    next_buffer_ = parent.next_buffer_;
    next_texture_revision_ = parent.next_texture_revision_;
}

std::uint32_t GlesResourceStore::generate_texture()
{
    return next_texture_++;
}

std::uint32_t GlesResourceStore::generate_buffer()
{
    const auto name = next_buffer_++;
    generated_buffers_.insert(name);
    return name;
}

void GlesResourceStore::ensure_texture(std::uint32_t name)
{
    if (name == 0)
        return;
    if (!textures_.contains(name)) {
        auto object = std::make_shared<Texture>();
        object->name = name;
        invalidate_textures();
        textures_.emplace(name, std::move(object));
    }
    next_texture_ = std::max(next_texture_, name + 1U);
}

void GlesResourceStore::ensure_buffer(std::uint32_t name)
{
    if (name == 0)
        return;
    generated_buffers_.insert(name);
    buffers_.try_emplace(name, Buffer { name, 0, { } });
    next_buffer_ = std::max(next_buffer_, name + 1U);
}

void GlesResourceStore::erase_texture(std::uint32_t name)
{
    invalidate_textures();
    textures_.erase(name);
}

void GlesResourceStore::erase_buffer(AddressSpace& memory, std::uint32_t name)
{
    if (const auto found = buffers_.find(name); found != buffers_.end()) {
        if (found->second.mapping_lease)
            memory.unmap_mapping_lease(found->second.mapping_lease);
        buffers_.erase(found);
    }
    generated_buffers_.erase(name);
}

bool GlesResourceStore::has_texture(std::uint32_t name) const
{
    return texture(name) != nullptr;
}

bool GlesResourceStore::has_buffer(std::uint32_t name) const
{
    return buffers_.contains(name);
}

static bool omit_pixel_cache(const GlesResourceStore::TextureLevel& image,
    GlesResourceStore::TextureSnapshot content)
{
    return content == GlesResourceStore::TextureSnapshot::NativeImages &&
        image.host_surface && image.pixel_count() &&
        image.host_surface->generations().gpu_newer();
}

std::size_t GlesResourceStore::texture_snapshot_bytes(
    std::span<const std::uint32_t> names, std::size_t limit,
    TextureSnapshot content) const
{
    std::size_t bytes = 0;
    const auto add = [&](std::size_t size, std::size_t count = 1) {
        if (size && count > (limit - bytes) / size)
            throw std::length_error { "GLES texture snapshot exceeds budget" };
        bytes += size * count;
    };
    for (std::size_t index = 0; index < names.size(); ++index) {
        if (!names[index])
            continue;
        const auto seen = names.first(index);
        if (std::ranges::find(seen, names[index]) != seen.end())
            continue;
        const auto* source = texture(names[index]);
        if (!source)
            continue;
        add(sizeof(*source) + 4 * sizeof(void*));
        for (const auto& [level, image] : source->levels) {
            static_cast<void>(level);
            add(sizeof(image) + 4 * sizeof(void*));
            if (image.texels)
                add(1, image.texels->size());
            if (!omit_pixel_cache(image, content))
                add(sizeof(std::uint32_t), image.pixel_count());
        }
    }
    return bytes;
}

GlesResourceStore GlesResourceStore::snapshot_textures(
    std::span<const std::uint32_t> names, TextureSnapshot content) const
{
    GlesResourceStore snapshot;
    for (const auto name : names) {
        if (!name || snapshot.has_texture(name))
            continue;
        const auto found = textures_.find(name);
        if (found == textures_.end())
            continue;
        if (snapshot.frozen_count_ == snapshot.frozen_.size())
            throw std::length_error { "too many sampled GLES textures" };
        std::shared_ptr<Texture> native;
        if (content == TextureSnapshot::NativeImages) {
            for (const auto& [level, image] : found->second->levels) {
                if (!omit_pixel_cache(image, content))
                    continue;
                if (!native)
                    native = std::make_shared<Texture>(*found->second);
                native->levels.at(level).drop_pixel_cache();
            }
        }
        snapshot.frozen_[snapshot.frozen_count_++] = native ? std::move(native) : found->second;
        snapshot.next_texture_ = std::max(snapshot.next_texture_, name + 1U);
    }
    return snapshot;
}

std::uint32_t GlesResourceStore::upload_texture_2d(AddressSpace& memory,
    std::uint32_t name, std::uint32_t level, std::uint32_t internal_format,
    std::uint32_t width, std::uint32_t height, std::uint32_t format,
    std::uint32_t type, std::uint32_t pixels, const GlesPixelUnpack& unpack,
    GlesClientBitmapProfile client_bitmap_profile,
        const GlesResourceStore::Buffer* unpack_buffer)
{
    if (name == 0 || !textures_.contains(name) ||
        textures_.at(name)->immutable_format) {
        return gles_abi::invalid_operation;
    }
    if (width > gles_abi::maximum_texture_dimension ||
        height > gles_abi::maximum_texture_dimension ||
        static_cast<std::uint64_t>(width) * height * sizeof(std::uint32_t) >
            gles_abi::maximum_resource_bytes) {
        return gles_abi::invalid_value;
    }
    if (const auto error = validate_upload(
            internal_format, format, type, pixels, unpack_buffer))
        return error;
    std::vector<std::byte> raw;
    auto decoded = decode_image(memory, width, height, format, type, pixels,
        unpack, client_bitmap_profile, unpack_buffer,
        preserve_texels(internal_format) ? &raw : nullptr);
    if (!decoded)
        return unpack_buffer ? gles_abi::invalid_operation : gles_abi::invalid_value;
    texture(name)->levels.insert_or_assign(level,
        TextureLevel { width, height, internal_format, std::move(*decoded),
            std::nullopt, allocate_texture_revision(), { }, 0 });
    auto& image = texture(name)->levels.at(level);
    image.pixel_type = type;
    if (!raw.empty())
        image.texels =
            std::make_shared<const std::vector<std::byte>>(std::move(raw));
    return gles_abi::no_error;
}

std::uint32_t GlesResourceStore::define_texture_2d(std::uint32_t name,
    std::uint32_t level, std::uint32_t internal_format, std::uint32_t width,
    std::uint32_t height, std::vector<std::uint32_t> pixels)
{
    using namespace gles_abi;
    if (!has_texture(name))
        return invalid_operation;
    const auto texels = std::uint64_t { width } * height;
    if (width > maximum_texture_dimension || height > maximum_texture_dimension ||
        texels > maximum_resource_bytes / sizeof(std::uint32_t) ||
        pixels.size() != texels)
        return invalid_value;
    texture(name)->levels.insert_or_assign(level, TextureLevel { width, height,
        internal_format, std::move(pixels), std::nullopt, allocate_texture_revision() });
    return no_error;
}

std::uint32_t GlesResourceStore::define_texture_2d(std::uint32_t name,
    std::uint32_t level, std::uint32_t internal_format, std::uint32_t width,
    std::uint32_t height, std::shared_ptr<const std::vector<std::uint32_t>> pixels)
{
    using namespace gles_abi;
    if (!has_texture(name))
        return invalid_operation;
    const auto texels = std::uint64_t { width } * height;
    if (width > maximum_texture_dimension || height > maximum_texture_dimension ||
        texels > maximum_resource_bytes / sizeof(std::uint32_t) ||
        !pixels || pixels->size() != texels)
        return invalid_value;
    TextureLevel image { width, height, internal_format, {}, std::nullopt, allocate_texture_revision() };
    image.set_shared_pixels(std::move(pixels));
    texture(name)->levels.insert_or_assign(level, std::move(image));
    return no_error;
}

std::uint32_t GlesResourceStore::allocate_texture_2d(std::uint32_t name,
    std::uint32_t level, std::uint32_t internal_format, std::uint32_t width,
    std::uint32_t height)
{
    if (name == 0U || !textures_.contains(name))
        return gles_abi::invalid_operation;
    if (width == 0U || height == 0U ||
        width > gles_abi::maximum_texture_dimension ||
        height > gles_abi::maximum_texture_dimension ||
        static_cast<std::uint64_t>(width) * height * sizeof(std::uint32_t) >
            gles_abi::maximum_resource_bytes) {
        return gles_abi::invalid_value;
    }
    texture(name)->levels.insert_or_assign(
        level, TextureLevel { width, height, internal_format,
                   std::vector<std::uint32_t>(
                       static_cast<std::size_t>(width) * height),
                   std::nullopt, allocate_texture_revision(), { }, 0 });
    return gles_abi::no_error;
}

std::uint32_t GlesResourceStore::upload_compressed_texture_2d(
    AddressSpace& memory, std::uint32_t name, std::uint32_t level,
    std::uint32_t internal_format, std::uint32_t width, std::uint32_t height,
    std::uint32_t image_size, std::uint32_t pixels,
        const GlesResourceStore::Buffer* unpack_buffer)
{
    if (name == 0 || !textures_.contains(name) ||
        textures_.at(name)->immutable_format)
        return gles_abi::invalid_operation;
    if (gles_abi::etc2(internal_format)) {
        if (width > gles_abi::maximum_texture_dimension ||
            height > gles_abi::maximum_texture_dimension)
            return gles_abi::invalid_value;
        TextureLevel image { width, height, internal_format, { }, std::nullopt,
            0 };
        if (image_size != image.compressed_size())
            return gles_abi::invalid_value;
        if (pixels || unpack_buffer) {
            auto bytes =
                pixel_bytes(memory, unpack_buffer, pixels, image_size);
            if (!bytes)
                return unpack_buffer ? gles_abi::invalid_operation
                                     : gles_abi::invalid_value;
            image.set_etc2(std::move(*bytes));
        } else
            image.set_pixels(std::vector<std::uint32_t>(
                static_cast<std::size_t>(width) * height));
        image.revision = allocate_texture_revision();
        texture(name)->levels.insert_or_assign(level, std::move(image));
        return gles_abi::no_error;
    }
    if (internal_format != compressed_rgb_pvrtc_2bpp &&
        internal_format != compressed_rgba_pvrtc_2bpp &&
        internal_format != compressed_rgb_pvrtc_4bpp &&
        internal_format != compressed_rgba_pvrtc_4bpp) {
        return gles_abi::invalid_enum;
    }
    auto decoded = decode_pvrtc(
        memory, width, height, internal_format, image_size, pixels, unpack_buffer);
    if (!decoded)
        return unpack_buffer ? gles_abi::invalid_operation : gles_abi::invalid_value;
    texture(name)->levels.insert_or_assign(level,
        TextureLevel { width, height, internal_format, std::move(*decoded),
            std::nullopt, allocate_texture_revision(), { }, 0 });
    return gles_abi::no_error;
}

std::uint32_t GlesResourceStore::update_texture_2d(AddressSpace& memory,
    std::uint32_t name, std::uint32_t level, std::uint32_t x, std::uint32_t y,
    std::uint32_t width, std::uint32_t height, std::uint32_t format,
    std::uint32_t type, std::uint32_t pixels, const GlesPixelUnpack& unpack,
    GlesClientBitmapProfile client_bitmap_profile,
        const GlesResourceStore::Buffer* unpack_buffer)
{
    auto* texture = this->texture(name);
    if (name == 0 || !texture) {
        return gles_abi::invalid_operation;
    }
    auto destination = texture->levels.find(level);
    if (destination == texture->levels.end()) {
        return gles_abi::invalid_operation;
    }
    if (x > destination->second.width || y > destination->second.height ||
        width > destination->second.width - x ||
        height > destination->second.height - y || (!pixels && !unpack_buffer)) {
        return gles_abi::invalid_value;
    }
    auto& image = destination->second;
    if (image.compressed_size())
        return gles_abi::invalid_operation;
    if (const auto error = validate_upload(
            image.internal_format, format, type, pixels, unpack_buffer))
        return error;
    std::vector<std::byte> raw;
    auto decoded = decode_image(memory, width, height, format, type, pixels,
        unpack, client_bitmap_profile, unpack_buffer,
        preserve_texels(image.internal_format) ? &raw : nullptr);
    if (!decoded)
        return unpack_buffer ? gles_abi::invalid_operation : gles_abi::invalid_value;
    std::shared_ptr<std::vector<std::byte>> merged;
    if (!raw.empty() && ((image.texels && image.pixel_type == type) ||
                            (!image.pixel_type && !image.host_surface) ||
                            (width == image.width && height == image.height))) {
        const auto bytes = pixel_layout(format, type)->bytes_per_pixel;
        const auto size =
            static_cast<std::size_t>(image.width) * image.height * bytes;
        if (size > gles_abi::maximum_resource_bytes)
            return gles_abi::out_of_memory;
        if (width == image.width && height == image.height)
            merged = std::make_shared<std::vector<std::byte>>(std::move(raw));
        else {
            merged =
                image.texels
                    ? std::make_shared<std::vector<std::byte>>(*image.texels)
                    : std::make_shared<std::vector<std::byte>>(size);
            for (auto row = 0U; row < height; ++row)
                std::copy_n(raw.data() + row * width * bytes, width * bytes,
                    merged->data() + ((y + row) * image.width + x) * bytes);
        }
    }
    const auto error = write_texture_pixels(
        name, level, x, y, width, height, std::move(*decoded));
    if (!error && merged) {
        image.texels = std::move(merged);
        image.pixel_type = type;
    }
    return error;
}

std::uint32_t GlesResourceStore::write_texture_pixels(std::uint32_t name,
    std::uint32_t level, std::uint32_t x, std::uint32_t y, std::uint32_t width,
    std::uint32_t height, std::vector<std::uint32_t> pixels,
    std::optional<std::uint32_t> redefine)
{
    auto* object = texture(name);
    if (!object || (!redefine && !object->levels.contains(level)))
        return gles_abi::invalid_operation;
    if (pixels.size() != static_cast<std::size_t>(width) * height)
        return gles_abi::invalid_value;
    if (redefine && object->immutable_format)
        return gles_abi::invalid_operation;
    if (redefine) {
        object->levels.insert_or_assign(
            level, TextureLevel { width, height, *redefine, std::move(pixels),
                       std::nullopt, allocate_texture_revision() });
        return gles_abi::no_error;
    }
    auto& image = object->levels.at(level);
    if (x > image.width || y > image.height || width > image.width - x ||
        height > image.height - y)
        return gles_abi::invalid_value;
    if (!width || !height)
        return gles_abi::no_error;
    if (image.pixels().size() !=
        static_cast<std::size_t>(image.width) * image.height)
        return gles_abi::invalid_operation;
    auto& destination = image.writable_pixels();
    for (std::uint32_t row = 0; row < height; ++row)
        std::copy_n(pixels.data() + static_cast<std::size_t>(row) * width,
            width, destination.data() +
                       static_cast<std::size_t>(y + row) * image.width + x);
    // CPU copies now own the converted pixels, including on slices which
    // previously had only immutable storage.
    image.pixel_type = gles_abi::unsigned_byte;
    // A prior native target can still be retained by queued draw snapshots.
    image.native_lifetime.reset();
    image.host_surface.reset();
    image.surface_id.reset();
    image.argb_generation = image.host_generation = 0;
    image.revision = allocate_texture_revision();
    return gles_abi::no_error;
}

std::uint32_t GlesResourceStore::update_compressed_texture_2d(
    AddressSpace& memory, std::uint32_t name, std::uint32_t level,
    std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height,
    std::uint32_t format, std::uint32_t image_size, std::uint32_t pixels,
        const GlesResourceStore::Buffer* unpack_buffer)
{
    const auto* object = texture(name);
    if (!object || !object->levels.contains(level))
        return gles_abi::invalid_operation;
    const auto& image = object->levels.at(level);
    if (std::ranges::find(gles_abi::compressed_formats, format) ==
        gles_abi::compressed_formats.end())
        return gles_abi::invalid_enum;
    if (format != image.internal_format)
        return gles_abi::invalid_operation;
    if (x > image.width || y > image.height || width > image.width - x ||
        height > image.height - y)
        return gles_abi::invalid_value;
    if (!width || !height)
        return image_size ? gles_abi::invalid_value : gles_abi::no_error;
    const TextureLevel region { width, height, format, { }, std::nullopt, 0 };
    if ((!pixels && !unpack_buffer) || region.compressed_size() != image_size)
        return gles_abi::invalid_value;
    if (gles_abi::etc2(format)) {
        if (x % 4 || y % 4 || (width % 4 && x + width != image.width) ||
            (height % 4 && y + height != image.height))
            return gles_abi::invalid_operation;
        const auto bytes =
            pixel_bytes(memory, unpack_buffer, pixels, image_size);
        if (!bytes)
            return unpack_buffer ? gles_abi::invalid_operation
                                 : gles_abi::invalid_value;
        return write_texture_pixels(name, level, x, y, width, height,
            gles_decode_etc2(*bytes, format, width, height));
    }
    auto decoded =
        decode_pvrtc(memory, width, height, format, image_size, pixels, unpack_buffer);
    if (!decoded)
        return unpack_buffer ? gles_abi::invalid_operation : gles_abi::invalid_value;
    return write_texture_pixels(
        name, level, x, y, width, height, std::move(*decoded));
}

std::uint32_t GlesResourceStore::generate_sampler()
{
    while (!next_sampler_ || samplers_.contains(next_sampler_))
        ++next_sampler_;
    samplers_.try_emplace(next_sampler_);
    return next_sampler_++;
}

GlesResourceStore::Sampler* GlesResourceStore::sampler(std::uint32_t name)
{
    const auto it = samplers_.find(name);
    return it == samplers_.end() ? nullptr : &it->second;
}

std::optional<double> GlesResourceStore::Sampler::get(
    std::uint32_t parameter) const
{
    using namespace gles_abi;
    switch (parameter) {
    case texture_min_filter:
        return min_filter;
    case texture_mag_filter:
        return mag_filter;
    case texture_wrap_s:
        return wrap_s;
    case texture_wrap_t:
        return wrap_t;
    case 0x8072:
        return wrap_r;
    case 0x813a:
        return min_lod;
    case 0x813b:
        return max_lod;
    case texture_max_anisotropy:
        return max_anisotropy;
    case 0x884c:
        return compare_mode;
    case 0x884d:
        return compare_func;
    default:
        return std::nullopt;
    }
}

std::uint32_t GlesResourceStore::Sampler::set(
    std::uint32_t parameter, std::uint32_t word)
{
    using namespace gles_abi;
    switch (parameter) {
    case texture_min_filter:
    case texture_mag_filter:
        if (word != nearest && word != linear &&
            (parameter == texture_mag_filter || word < nearest_mipmap_nearest ||
                word > linear_mipmap_linear))
            return invalid_enum;
        (parameter == texture_min_filter ? min_filter : mag_filter) = word;
        break;
    case texture_wrap_s:
    case texture_wrap_t:
    case 0x8072:
        if (word != clamp_to_edge && word != repeat && word != mirrored_repeat)
            return invalid_enum;
        (parameter == texture_wrap_s      ? wrap_s
            : parameter == texture_wrap_t ? wrap_t
                                          : wrap_r) = word;
        break;
    case 0x813a:
    case 0x813b:
    case texture_max_anisotropy: {
        const auto value = std::bit_cast<float>(word);
        if (!std::isfinite(value) ||
            (parameter == texture_max_anisotropy && value < 1))
            return invalid_value;
        (parameter == 0x813a      ? min_lod
            : parameter == 0x813b ? max_lod
                                  : max_anisotropy) = value;
        break;
    }
    case 0x884c:
        if (word && word != 0x884e)
            return invalid_enum;
        compare_mode = word;
        break;
    case 0x884d:
        if (word < never || word > always)
            return invalid_enum;
        compare_func = word;
        break;
    default:
        return invalid_enum;
    }
    return no_error;
}

std::uint32_t GlesResourceStore::texture_storage(std::uint32_t name,
    std::uint32_t levels, std::uint32_t format, std::uint32_t width,
    std::uint32_t height, std::uint32_t depth)
{
    using namespace gles_abi;
    auto* object = texture(name);
    if (!object || object->immutable_format)
        return invalid_operation;
    const bool volume = object->target == texture_3d;
    const bool cube = object->target == texture_cube_map;
    if (!GlesTextureFormat::find(format) &&
        std::ranges::find(compressed_formats, format) ==
            compressed_formats.end())
        return invalid_enum;
    if (!levels || levels > INT32_MAX || !width || !height || !depth ||
        width > maximum_texture_dimension ||
        height > maximum_texture_dimension || depth > maximum_array_layers ||
        (cube && width != height))
        return invalid_value;
    if (levels > static_cast<unsigned>(std::bit_width(
                     std::max({ width, height, volume ? depth : 1U }))))
        return invalid_operation;
    std::map<std::uint32_t, TextureLevel> images;
    std::uint64_t available = maximum_resource_bytes / 4;
    for (auto level = 0U; level < levels; ++level) {
        const auto slices = cube ? 6U : depth;
        const auto pixels = static_cast<std::uint64_t>(width) * height * slices;
        if (pixels > available)
            return out_of_memory;
        available -= pixels;
        for (auto slice = 0U; slice < slices; ++slice) {
            auto& image = images[level + slice * cube_face_stride];
            image.width = width;
            image.height = height;
            image.depth = depth;
            image.internal_format = format;
            image.revision = allocate_texture_revision();
            image.writable_pixels().resize(static_cast<std::size_t>(width) * height);
        }
        width = std::max(1U, width / 2);
        height = std::max(1U, height / 2);
        if (volume)
            depth = std::max(1U, depth / 2);
    }
    object->levels.swap(images);
    object->immutable_format = true;
    object->immutable_levels = levels;
    return no_error;
}

std::uint32_t GlesResourceStore::upload_texture_3d(AddressSpace& memory,
    std::uint32_t name, const VolumeUpload& u, const GlesPixelUnpack& unpack,
    const Buffer* buffer)
{
    using namespace gles_abi;
    auto* object = texture(name);
    if (!object || (!u.subimage && object->immutable_format))
        return invalid_operation;
    const auto base = object->levels.find(u.level);
    if (u.subimage) {
        if (base == object->levels.end())
            return invalid_operation;
        const auto& image = base->second;
        if (u.compressed != (image.compressed_size() != 0) ||
            (u.compressed && u.format != image.internal_format))
            return invalid_operation;
        if (u.z > image.depth || u.depth > image.depth - u.z ||
            u.x > image.width || u.y > image.height ||
            u.width > image.width - u.x || u.height > image.height - u.y)
            return invalid_value;
    }
    if (u.width > maximum_texture_dimension ||
        u.height > maximum_texture_dimension || u.depth > maximum_array_layers)
        return invalid_value;
    std::uint64_t start = u.pixels, pitch = 0;
    const auto pixels =
        static_cast<std::uint64_t>(u.width) * u.height * u.depth;
    if (pixels > maximum_resource_bytes / 4)
        return out_of_memory;
    if (u.compressed) {
        if (!etc2(u.format))
            return invalid_enum;
        const TextureLevel slice { u.width, u.height, u.format, { },
            std::nullopt, 0 };
        pitch = slice.compressed_size();
        if (pitch * u.depth != u.image_size)
            return invalid_value;
    } else {
        const auto internal =
            u.subimage ? base->second.internal_format : u.internal_format;
        if (const auto error =
                validate_upload(internal, u.format, u.type, u.pixels, buffer))
            return error;
        if (!valid_gles_pixel_alignment(unpack.alignment))
            return invalid_value;
        const auto bytes = pixel_layout(u.format, u.type)->bytes_per_pixel;
        if (pixels * bytes > maximum_resource_bytes)
            return out_of_memory;
        const std::uint64_t alignment = unpack.alignment;
        const std::uint64_t row =
            unpack.row_length ? unpack.row_length : u.width;
        const auto stride =
            unpack.row_bytes ? unpack.row_bytes
                             : (row * bytes + alignment - 1) & ~(alignment - 1);
        const auto rows = u.image_height ? u.image_height : u.height;
        if (stride > UINT32_MAX)
            return invalid_operation;
        pitch = stride * rows;
        if ((buffer || u.pixels) && u.skip_images) {
            if (pitch > (UINT32_MAX - start) / u.skip_images)
                return invalid_operation;
            start += pitch * u.skip_images;
        }
    }
    if (!u.depth || !u.width || !u.height) {
        if (!u.subimage)
            std::erase_if(object->levels, [&](const auto& pair) {
                return pair.first % cube_face_stride == u.level;
            });
        return no_error;
    }
    if ((buffer || u.pixels) && u.depth > 1 &&
        pitch > (UINT32_MAX - start) / (u.depth - 1))
        return invalid_operation;
    // Stage every affected slice. Failed PBO reads must leave the mip intact.
    GlesResourceStore staged;
    staged.ensure_texture(name);
    auto& changes = staged.texture(name)->levels;
    for (auto i = 0U; i < u.depth; ++i) {
        const auto key = u.level + (u.z + i) * cube_face_stride;
        const auto pointer = (buffer || u.pixels)
                                 ? static_cast<std::uint32_t>(start + i * pitch)
                                 : 0U;
        if (u.subimage) {
            if (!object->levels.contains(key))
                return invalid_operation;
            changes.emplace(key, object->levels.at(key));
        }
        std::uint32_t error;
        if (u.compressed) {
            const auto bytes = static_cast<std::uint32_t>(pitch);
            error = u.subimage ? staged.update_compressed_texture_2d(memory,
                                     name, key, u.x, u.y, u.width, u.height,
                                     u.format, bytes, pointer, buffer)
                               : staged.upload_compressed_texture_2d(memory,
                                     name, key, u.format, u.width, u.height,
                                     bytes, pointer, buffer);
        } else {
            constexpr auto profile = GlesClientBitmapProfile::Standard;
            error = u.subimage
                        ? staged.update_texture_2d(memory, name, key, u.x, u.y,
                              u.width, u.height, u.format, u.type, pointer,
                              unpack, profile, buffer)
                        : staged.upload_texture_2d(memory, name, key,
                              u.internal_format, u.width, u.height, u.format,
                              u.type, pointer, unpack, profile, buffer);
        }
        if (error)
            return error;
        auto& image = changes.at(key);
        image.revision = allocate_texture_revision();
        if (!u.subimage)
            image.depth = u.depth;
    }
    std::erase_if(object->levels, [&](const auto& pair) {
        return u.subimage ? changes.contains(pair.first)
                          : pair.first % cube_face_stride == u.level;
    });
    object->levels.merge(changes);
    return no_error;
}

std::uint32_t GlesResourceStore::copy_texture_levels(std::uint32_t destination,
    std::uint32_t source, std::uint32_t base, std::uint32_t count)
{
    using namespace gles_abi;
    auto* dst = texture(destination);
    const auto* src = texture(source);
    if (!dst || !src)
        return invalid_value;
    if (!count || base >= cube_face_stride || count > cube_face_stride - base)
        return invalid_value;
    if (dst == src || !src->target || src->target != dst->target)
        return invalid_operation;
    std::map<std::uint32_t, TextureLevel> copies;
    for (auto mip = 0U; mip < count; ++mip) {
        const auto first = src->levels.find(base + mip);
        if (first == src->levels.end())
            return invalid_operation;
        const auto slices =
            src->target == texture_cube_map ? 6U : first->second.depth;
        for (auto slice = 0U; slice < slices; ++slice) {
            const auto key = mip + slice * cube_face_stride;
            const auto from = src->levels.find(base + key);
            const auto to = dst->levels.find(key);
            if (from == src->levels.end() || to == dst->levels.end())
                return invalid_operation;
            const auto& image = from->second;
            if (image.internal_format != to->second.internal_format ||
                image.width != to->second.width ||
                image.height != to->second.height ||
                image.depth != to->second.depth ||
                image.pixels().size() !=
                    static_cast<std::size_t>(image.width) * image.height)
                return invalid_operation;
            auto& copy = copies.emplace(key, image).first->second;
            copy.revision = allocate_texture_revision();
            copy.native_lifetime.reset();
            copy.surface_id.reset();
            copy.host_surface.reset();
            copy.host_generation = copy.argb_generation = 0;
        }
    }
    for (auto& [key, image] : copies)
        dst->levels.at(key) = std::move(image);
    return no_error;
}

std::uint32_t GlesResourceStore::set_texture_parameter(
    std::uint32_t name, std::uint32_t parameter, std::uint32_t value)
{
    auto* texture = this->texture(name);
    if (name == 0 || !texture) {
        return gles_abi::invalid_operation;
    }
    auto& object = *texture;
    if (parameter == 0x813c)
        object.base_level = value;
    else if (parameter == 0x813d)
        object.max_level = value;
    else if (parameter >= 0x8e42 && parameter <= 0x8e45)
        object.swizzle[parameter - 0x8e42] = value;
    else if (parameter == gles_abi::generate_mipmap)
        object.generate_mipmap = value != 0;
    else {
        if (const auto error = object.set(parameter, value))
            return error;
        if (parameter == gles_abi::texture_min_filter)
            object.min_filter_set = true;
        else if (parameter == gles_abi::texture_wrap_s)
            object.wrap_s_set = true;
        else if (parameter == gles_abi::texture_wrap_t)
            object.wrap_t_set = true;
    }
    return gles_abi::no_error;
}

std::uint32_t GlesResourceStore::import_surface_texture(AddressSpace& memory,
    std::uint32_t name, const SurfaceStore& surfaces, std::uint32_t surface_id,
    bool render_target_inverted_vertical, std::uint32_t image_format)
{
    auto* texture = this->texture(name);
    if (name == 0 || !texture) {
        return gles_abi::invalid_operation;
    }
    const auto backing = surfaces.find(surface_id);
    if (!backing)
        return gles_abi::invalid_value;
    if (surface_bytes_per_pixel(backing->pixel_format) == 0U &&
        !surface_is_nv12(backing->pixel_format)) {
        return gles_abi::invalid_enum;
    }
    const auto host_surface = surfaces.host_surface(surface_id);
    const auto versions = host_surface ? host_surface->generations()
                                       : HostSurface::Generations { };
    if (versions.gpu_newer()) {
        TextureLevel imported;
        imported.width = backing->width;
        imported.height = backing->height;
        imported.internal_format = gles_abi::bgra_apple;
        imported.surface_id = backing->id;
        imported.revision = allocate_texture_revision();
        imported.host_generation = versions.gpu;
        imported.host_surface = host_surface;
        imported.render_target_inverted_vertical =
            render_target_inverted_vertical;
        texture->levels.insert_or_assign(0, std::move(imported));
        return gles_abi::no_error;
    }
    auto decoded = decode_surface(memory, surfaces, *backing, image_format);
    if (!decoded)
        return gles_abi::invalid_value;
    decoded->host_surface = host_surface;
    decoded->host_generation =
        host_surface ? host_surface->cpu_generation() : 0;
    decoded->argb_generation = decoded->host_generation;
    decoded->revision = allocate_texture_revision();
    decoded->render_target_inverted_vertical = render_target_inverted_vertical;
    texture->levels.insert_or_assign(0, std::move(*decoded));
    return gles_abi::no_error;
}

std::uint32_t GlesResourceStore::refresh_surface_texture(
    AddressSpace& memory, std::uint32_t name, const SurfaceStore& surfaces)
{
    const auto* texture = std::as_const(*this).texture(name);
    if (name == 0 || !texture) {
        return gles_abi::no_error;
    }
    auto level = texture->levels.find(0);
    if (level == texture->levels.end() || !level->second.surface_id) {
        return gles_abi::no_error;
    }
    const auto backing = surfaces.find(*level->second.surface_id);
    if (!backing)
        return gles_abi::invalid_operation;
    const auto render_target_inverted_vertical =
        level->second.render_target_inverted_vertical;
    const auto [host_surface, client_written] =
        surfaces.texture_source(*level->second.surface_id);
    const auto versions = host_surface ? host_surface->generations()
                                       : HostSurface::Generations { };
    if (versions.gpu_newer()) {
        const auto generation = versions.gpu;
        if (level->second.host_surface == host_surface &&
            level->second.host_generation == generation &&
            level->second.width == backing->width &&
            level->second.height == backing->height) {
            return gles_abi::no_error;
        }
        TextureLevel refreshed;
        refreshed.width = backing->width;
        refreshed.height = backing->height;
        refreshed.internal_format = gles_abi::bgra_apple;
        refreshed.surface_id = backing->id;
        refreshed.revision = allocate_texture_revision();
        refreshed.host_surface = host_surface;
        refreshed.host_generation = generation;
        refreshed.render_target_inverted_vertical =
            render_target_inverted_vertical;
        this->texture(name)->levels.at(0) = std::move(refreshed);
        return gles_abi::no_error;
    }
    // Client images and packed video may change without a host generation
    // bump. Video also permits untracked writes through another mapping.
    if (!client_written && !surface_is_yuv422(backing->pixel_format) &&
        host_surface &&
        level->second.host_surface == host_surface &&
        level->second.host_generation == versions.cpu &&
        level->second.width == backing->width &&
        level->second.height == backing->height &&
        level->second.internal_format == gles_abi::bgra_apple &&
        level->second.surface_id == backing->id &&
        level->second.render_target_inverted_vertical ==
            render_target_inverted_vertical) {
        return gles_abi::no_error;
    }
    auto decoded = decode_surface(
        memory, surfaces, *backing, level->second.internal_format);
    if (!decoded) {
        return surface_bytes_per_pixel(backing->pixel_format) != 0U ||
                       surface_is_nv12(backing->pixel_format)
                   ? gles_abi::invalid_value
                   : gles_abi::invalid_enum;
    }
    decoded->host_surface = host_surface;
    decoded->host_generation =
        host_surface ? host_surface->cpu_generation() : 0;
    decoded->argb_generation = decoded->host_generation;
    decoded->render_target_inverted_vertical = render_target_inverted_vertical;
    if (decoded->width == level->second.width &&
        decoded->height == level->second.height &&
        decoded->internal_format == level->second.internal_format &&
        decoded->surface_id == level->second.surface_id &&
        decoded->host_surface == level->second.host_surface &&
        decoded->host_generation == level->second.host_generation &&
        decoded->render_target_inverted_vertical ==
            level->second.render_target_inverted_vertical &&
        std::ranges::equal(decoded->pixels(), level->second.pixels())) {
        return gles_abi::no_error;
    }
    decoded->revision = allocate_texture_revision();
    this->texture(name)->levels.at(0) = std::move(*decoded);
    return gles_abi::no_error;
}

static bool current_texture_target(const GlesResourceStore::TextureLevel& image,
    bool writable, bool shared)
{
    if (!image.host_surface || !image.native_lifetime ||
        (writable && (shared || image.native_lifetime.use_count() > 1)))
        return false;
    const auto descriptor = image.host_surface->descriptor();
    return descriptor.width == image.width && descriptor.height == image.height;
}

bool GlesResourceStore::needs_texture_render_target(std::uint32_t name,
    std::uint32_t level, bool writable) const
{
    const auto object = textures_.find(name);
    if (object == textures_.end())
        return false;
    const auto found = object->second->levels.find(level);
    return found != object->second->levels.end() &&
           !current_texture_target(found->second, writable, object->second.use_count() > 1);
}

std::shared_ptr<HostSurface> GlesResourceStore::ensure_texture_render_target(
    std::uint32_t name, std::uint32_t level_index,
    std::shared_ptr<GlesRenderer> renderer,
    std::shared_ptr<GlesRendererOwner> lifetime,
    std::uint64_t owner, std::uint64_t target_namespace, bool writable)
{
    const auto object = textures_.find(name);
    if (!renderer || !lifetime || !name || object == textures_.end())
        return nullptr;
    const auto found = object->second->levels.find(level_index);
    if (found == object->second->levels.end())
        return nullptr;
    const auto& current = found->second;
    if (!current.width || !current.height || current.surface_id ||
        current.pixel_count() != static_cast<std::size_t>(current.width) * current.height)
        return nullptr;
    // A continuation needs no mutation. Leave unrelated sample snapshots
    // cached, and detach a shared target only when it really needs a write.
    if (current.render_target_inverted_vertical &&
        current_texture_target(current, writable, object->second.use_count() > 1))
        return current.host_surface;
    auto& image = this->texture(name)->levels.at(level_index);
    if (!current_texture_target(image, writable, false)) {
        const auto descriptor = HostSurfaceDescriptor { image.width,
            image.height, image.width * 4U, surface_pixel_format_bgra,
            PerfSurfaceKind::GlesRenderTarget };
        if (image.host_surface &&
            image.argb_generation !=
                image.host_surface->pixel_generation())
            return nullptr; // The guest preparation boundary must capture first.
        // Names may be reused while another fork or host packet still owns
        // the old image. Reserve a new identity from the existing revision
        // sequence rather than deriving physical identity from the GL name.
        const auto identity = allocate_texture_revision();
        if (identity >= target_namespace)
            return nullptr;
        const auto key = HostSurfaceKey { owner, target_namespace | identity };
        auto native = std::make_shared<GlesTextureTarget>(
            renderer, std::move(lifetime), key);
        if (!native->activate())
            return nullptr;
        auto surface = renderer->create_surface(key, descriptor, image.pixels());
        if (!surface)
            return nullptr;
        image.host_surface = std::move(surface);
        image.native_lifetime = std::move(native);
        image.host_generation =
            image.host_surface->cpu_generation();
        image.argb_generation = image.host_generation;
    }
    // A texture's first row is its GL lower edge. Native host targets use a
    // top-left row origin, so ordinary framebuffer rendering reverses Y.
    image.render_target_inverted_vertical = true;
    return image.host_surface;
}

bool GlesResourceStore::commit_texture_render_target(std::uint32_t name,
    std::uint32_t level_index, std::span<const std::uint32_t> pixels)
{
    auto* texture = this->texture(name);
    if (name == 0U || !texture)
        return false;
    auto level = texture->levels.find(level_index);
    if (level == texture->levels.end() || level->second.surface_id ||
        !level->second.host_surface ||
        pixels.size() != static_cast<std::size_t>(level->second.width) *
                             level->second.height) {
        return false;
    }
    level->second.assign_pixels(pixels);
    level->second.host_surface->replace_cpu(level->second.pixels());
    level->second.host_generation =
        level->second.host_surface->cpu_generation();
    level->second.argb_generation = level->second.host_generation;
    level->second.revision = allocate_texture_revision();
    return true;
}

void GlesResourceStore::update_texture_render_target_generation(
    std::uint32_t name, std::uint32_t level_index)
{
    auto* texture = this->texture(name);
    if (name == 0U || !texture)
        return;
    auto level = texture->levels.find(level_index);
    if (level == texture->levels.end() || !level->second.host_surface) {
        return;
    }
    level->second.host_generation =
        level->second.host_surface->pixel_generation();
}

std::uint32_t GlesResourceStore::upload_buffer(std::uint32_t name,
    std::uint64_t size, std::uint32_t usage, const ReadBuffer& read)
{
    auto buffer = buffers_.find(name);
    if (name == 0 || buffer == buffers_.end()) {
        return gles_abi::invalid_operation;
    }
    if (size > gles_abi::maximum_resource_bytes) {
        return gles_abi::out_of_memory;
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    if (!bytes.empty() && read && !read(bytes))
        return gles_abi::invalid_value;
    buffer->second.usage = usage;
    buffer->second.bytes = std::move(bytes);
    return gles_abi::no_error;
}

std::uint32_t GlesResourceStore::update_buffer(std::uint32_t name,
    std::uint64_t offset, std::uint64_t size, const ReadBuffer& read)
{
    auto buffer = buffers_.find(name);
    if (name == 0 || buffer == buffers_.end() ||
        buffer->second.mapped_address != 0) {
        return gles_abi::invalid_operation;
    }
    if (offset > buffer->second.bytes.size() ||
        size > buffer->second.bytes.size() - offset) {
        return gles_abi::invalid_value;
    }
    std::vector<std::byte> source(static_cast<std::size_t>(size));
    if (!read || !read(source))
        return gles_abi::invalid_value;
    std::copy(source.begin(), source.end(),
        buffer->second.bytes.begin() + static_cast<std::ptrdiff_t>(offset));
    return gles_abi::no_error;
}

std::uint32_t GlesResourceStore::upload_buffer(AddressSpace& memory,
    std::uint32_t name, std::uint32_t size, std::uint32_t data,
    std::uint32_t usage)
{
    auto buffer = buffers_.find(name);
    if (name == 0 || buffer == buffers_.end()) {
        return gles_abi::invalid_operation;
    }
    if (size > gles_abi::maximum_resource_bytes) {
        return gles_abi::out_of_memory;
    }
    std::vector<std::byte> bytes;
    try {
        bytes.resize(size);
    } catch (const std::bad_alloc&) {
        return gles_abi::out_of_memory;
    }
    if (data != 0 && !memory.copy_out(data, bytes))
        return gles_abi::invalid_value;
    if (buffer->second.mapping_lease)
        memory.unmap_mapping_lease(buffer->second.mapping_lease);
    buffer->second.mapped_address = 0;
    buffer->second.mapped_offset = buffer->second.mapped_length =
        buffer->second.mapped_access = 0;
    buffer->second.mapping_lease = 0;
    buffer->second.usage = usage;
    buffer->second.bytes = std::move(bytes);
    return gles_abi::no_error;
}

std::uint32_t GlesResourceStore::update_buffer(AddressSpace& memory,
    std::uint32_t name, std::uint32_t offset, std::uint32_t size,
    std::uint32_t data)
{
    auto buffer = buffers_.find(name);
    if (name == 0 || buffer == buffers_.end() ||
        buffer->second.mapped_address != 0) {
        return gles_abi::invalid_operation;
    }
    if (offset > buffer->second.bytes.size() ||
        size > buffer->second.bytes.size() - offset || data == 0) {
        return gles_abi::invalid_value;
    }
    auto destination = std::span { buffer->second.bytes }.subspan(offset, size);
    if (!memory.copy_out(data, destination))
        return gles_abi::invalid_value;
    return gles_abi::no_error;
}

bool GlesResourceStore::map_buffer(AddressSpace& memory, std::uint32_t name,
    std::uint32_t address, std::uint32_t mapping_size,
    std::uint32_t offset, std::uint32_t length, std::uint32_t access)
{
    auto found = buffers_.find(name);
    if (found == buffers_.end() || found->second.mapped_address != 0 ||
        address == 0)
        return false;
    auto& buffer = found->second;
    if (offset > buffer.bytes.size() || length > buffer.bytes.size() - offset)
        return false;
    const auto invalidate = access & (gles_abi::map_invalidate_buffer |
                                         gles_abi::map_invalidate_range);
    const auto initial = invalidate ? std::span<const std::byte> { }
                                    : std::span { buffer.bytes }.subspan(offset, length);
    const auto lease =
        memory.map_anonymous_with_lease(address, mapping_size, initial);
    if (!lease)
        return false;
    buffer.mapped_address = address;
    buffer.mapped_offset = offset;
    buffer.mapped_length = length;
    buffer.mapped_access = access;
    mapping_memory_ = &memory;
    buffer.mapping_lease = lease;
    return true;
}

bool GlesResourceStore::unmap_buffer(AddressSpace& memory, std::uint32_t name)
{
    auto found = buffers_.find(name);
    if (found == buffers_.end() || found->second.mapped_address == 0)
        return false;
    auto& buffer = found->second;
    buffer.mapped_address = 0;
    const auto access = std::exchange(buffer.mapped_access, 0);
    const auto offset = std::exchange(buffer.mapped_offset, 0);
    const auto length = std::exchange(buffer.mapped_length, 0);
    const bool copy = (access & gles_abi::map_write) &&
                      !(access & gles_abi::map_flush_explicit);
    return memory.unmap_mapping_lease(std::exchange(buffer.mapping_lease, 0),
        copy ? std::span { buffer.bytes }.subspan(offset, length)
             : std::span<std::byte> { });
}

GlesResourceStore::Texture* GlesResourceStore::texture(std::uint32_t name)
{
    const auto found = textures_.find(name);
    if (found != textures_.end()) {
        // All in-place edits acquire a mutable texture through this COW gate.
        invalidate_textures();
        auto& object = found->second;
        if (object.use_count() != 1)
            object = std::make_shared<Texture>(*object);
        return object.get();
    }
    for (std::size_t j = 0; j < frozen_count_; ++j) {
        if (frozen_[j]->name != name)
            continue;
        invalidate_textures();
        auto copy = std::make_shared<Texture>(*frozen_[j]);
        auto* detached = textures_.emplace(name, std::move(copy)).first->second.get();
        --frozen_count_;
        if (j != frozen_count_)
            frozen_[j] = std::move(frozen_[frozen_count_]);
        frozen_[frozen_count_].reset();
        return detached;
    }
    return nullptr;
}

const GlesResourceStore::Texture* GlesResourceStore::texture(
    std::uint32_t name) const
{
    for (std::size_t j = 0; j < frozen_count_; ++j)
        if (frozen_[j]->name == name)
            return frozen_[j].get();
    const auto found = textures_.find(name);
    return found == textures_.end() ? nullptr : found->second.get();
}

GlesResourceStore::Buffer* GlesResourceStore::buffer(std::uint32_t name)
{
    const auto found = buffers_.find(name);
    return found == buffers_.end() ? nullptr : &found->second;
}

const GlesResourceStore::Buffer* GlesResourceStore::buffer(
    std::uint32_t name) const
{
    const auto found = buffers_.find(name);
    return found == buffers_.end() ? nullptr : &found->second;
}

} // namespace ilemu
