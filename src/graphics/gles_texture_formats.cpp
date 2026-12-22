// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "graphics/gles_texture_formats.hpp"
#include "graphics/gles_abi.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace ilemu {
namespace {
    using namespace gles_abi;
    constexpr std::uint32_t red = 0x1903, rg = 0x8227, depth = 0x1902,
                            depth_stencil = 0x84f9;
    constexpr std::uint32_t half = 0x140b, packed10 = 0x8368;
    constexpr GlesTextureFormat formats[] { { 0x8229, red, unsigned_byte,
                                                { 8 } },
        { 0x822b, rg, unsigned_byte, { 8, 8 } },
        { 0x8051, rgb, unsigned_byte, { 8, 8, 8 } },
        { 0x8058, rgba, unsigned_byte, { 8, 8, 8, 8 } },
        { 0x8c41, rgb, unsigned_byte, { 8, 8, 8 } },
        { 0x8c43, rgba, unsigned_byte, { 8, 8, 8, 8 } },
        { 0x822d, red, half, { 16 } }, { 0x822e, red, float_type, { 32 } },
        { 0x822f, rg, half, { 16, 16 } },
        { 0x8230, rg, float_type, { 32, 32 } },
        { 0x881b, rgb, half, { 16, 16, 16 } },
        { 0x8815, rgb, float_type, { 32, 32, 32 } },
        { 0x881a, rgba, half, { 16, 16, 16, 16 } },
        { 0x8814, rgba, float_type, { 32, 32, 32, 32 } },
        { 0x8059, rgba, packed10, { 10, 10, 10, 2 } },
        { 0x906f, 0x8d99, packed10, { 10, 10, 10, 2 } },
        { 0x8c3a, rgb, 0x8c3b, { 11, 11, 10 } },
        { 0x8c3d, rgb, 0x8c3e, { 9, 9, 9 } },
        { 0x8056, rgba, unsigned_short_4_4_4_4, { 4, 4, 4, 4 } },
        { 0x8057, rgba, unsigned_short_5_5_5_1, { 5, 5, 5, 1 } },
        { 0x8d62, rgb, unsigned_short_5_6_5, { 5, 6, 5 } },
        { 0x8f94, red, 0x1400, { 8 } }, { 0x8f95, rg, 0x1400, { 8, 8 } },
        { 0x8f96, rgb, 0x1400, { 8, 8, 8 } },
        { 0x8f97, rgba, 0x1400, { 8, 8, 8, 8 } },
        { 0x8231, 0x8d94, 0x1400, { 8 } }, { 0x8232, 0x8d94, 0x1401, { 8 } },
        { 0x8233, 0x8d94, 0x1402, { 16 } }, { 0x8234, 0x8d94, 0x1403, { 16 } },
        { 0x8235, 0x8d94, 0x1404, { 32 } }, { 0x8236, 0x8d94, 0x1405, { 32 } },
        { 0x8237, 0x8228, 0x1400, { 8, 8 } },
        { 0x8238, 0x8228, 0x1401, { 8, 8 } },
        { 0x8239, 0x8228, 0x1402, { 16, 16 } },
        { 0x823a, 0x8228, 0x1403, { 16, 16 } },
        { 0x823b, 0x8228, 0x1404, { 32, 32 } },
        { 0x823c, 0x8228, 0x1405, { 32, 32 } },
        { 0x8d8f, 0x8d98, 0x1400, { 8, 8, 8 } },
        { 0x8d7d, 0x8d98, 0x1401, { 8, 8, 8 } },
        { 0x8d89, 0x8d98, 0x1402, { 16, 16, 16 } },
        { 0x8d77, 0x8d98, 0x1403, { 16, 16, 16 } },
        { 0x8d83, 0x8d98, 0x1404, { 32, 32, 32 } },
        { 0x8d71, 0x8d98, 0x1405, { 32, 32, 32 } },
        { 0x8d8e, 0x8d99, 0x1400, { 8, 8, 8, 8 } },
        { 0x8d7c, 0x8d99, 0x1401, { 8, 8, 8, 8 } },
        { 0x8d88, 0x8d99, 0x1402, { 16, 16, 16, 16 } },
        { 0x8d76, 0x8d99, 0x1403, { 16, 16, 16, 16 } },
        { 0x8d82, 0x8d99, 0x1404, { 32, 32, 32, 32 } },
        { 0x8d70, 0x8d99, 0x1405, { 32, 32, 32, 32 } },
        { depth_component16, depth, unsigned_short, { 0, 0, 0, 0, 16 } },
        { depth_component24, depth, unsigned_int, { 0, 0, 0, 0, 24 } },
        { 0x8cac, depth, float_type, { 0, 0, 0, 0, 32 } },
        { depth24_stencil8, depth_stencil, 0x84fa, { 0, 0, 0, 0, 24, 8 } },
        { 0x8cad, depth_stencil, 0x8dad, { 0, 0, 0, 0, 32, 8 } } };

    unsigned components(unsigned format)
    {
        switch (format) {
        case red:
        case 0x8d94:
        case depth:
        case depth_stencil:
            return 1;
        case rg:
        case 0x8228:
            return 2;
        case rgb:
        case 0x8d98:
            return 3;
        case rgba:
        case 0x8d99:
            return 4;
        default:
            return 0;
        }
    }
    double small_float(unsigned bits, unsigned fraction)
    {
        const auto exponent = static_cast<int>((bits >> fraction) & 31U);
        const auto unit = 1U << fraction;
        return std::ldexp(
            static_cast<double>((bits & (unit - 1)) + (exponent ? unit : 0U)),
            std::max(exponent, 1) - 15 - static_cast<int>(fraction));
    }
    unsigned unorm(double value)
    {
        return value > 0
                   ? static_cast<unsigned>(std::min(value, 1.0) * 255.0 + 0.5)
                   : 0U;
    }
} // namespace

const GlesTextureFormat* GlesTextureFormat::find(unsigned internal)
{
    const auto it =
        std::ranges::find(formats, internal, &GlesTextureFormat::internal);
    return it == std::end(formats) ? nullptr : it;
}
bool GlesTextureFormat::accepts(unsigned input) const
{
    if (input == type)
        return true;
    switch (internal) {
    case 0x8057:
        return input == unsigned_byte || input == packed10;
    case 0x8056:
    case 0x8d62:
        return input == unsigned_byte;
    case 0x8c3a:
    case 0x8c3d:
        return input == float_type || input == half;
    case depth_component16:
        return input == unsigned_int;
    default:
        return type == half && input == float_type;
    }
}

unsigned gles_pixel_bytes(unsigned format, unsigned type)
{
    const auto count = components(format);
    if (!count)
        return 0;
    switch (type) {
    case 0x1400:
    case 0x1401:
        return count;
    case 0x1402:
    case 0x1403:
    case half:
        return count * 2;
    case 0x1404:
    case 0x1405:
    case float_type:
        return count * 4;
    case packed10:
        return count == 4 ? 4 : 0;
    case 0x8c3b:
    case 0x8c3e:
        return count == 3 ? 4 : 0;
    case 0x84fa:
        return format == depth_stencil ? 4 : 0;
    case 0x8dad:
        return format == depth_stencil ? 8 : 0;
    default:
        return 0;
    }
}

unsigned gles_decode_pixel(
    std::span<const std::byte> bytes, unsigned format, unsigned type)
{
    const auto count = components(format);
    const auto size = gles_pixel_bytes(format, type);
    if (!count || !size || bytes.size() < size)
        return 0;
    const auto stride = size / count;
    unsigned packed = 0;
    std::memcpy(&packed, bytes.data(), std::min(bytes.size(), sizeof(packed)));
    unsigned channels[] { 0, 0, 0, 255 };
    for (unsigned i = 0; i < count; ++i) {
        unsigned word = 0;
        std::memcpy(&word, bytes.data() + i * stride, std::min(stride, 4U));
        auto& channel = channels[i];
        switch (type) {
        case half:
            channel = word & 0x8000 ? 0 : unorm(small_float(word, 10));
            break;
        case float_type:
        case 0x8dad:
            channel = unorm(std::bit_cast<float>(word));
            break;
        case packed10:
            channel = i == 3 ? (packed >> 30) * 85U
                             : ((packed >> (i * 10)) & 1023) * 255 / 1023;
            break;
        case 0x8c3b:
            channel = unorm(small_float(packed >> (11 * i), i == 2 ? 5 : 6));
            break;
        case 0x8c3e:
            channel =
                unorm(std::ldexp(static_cast<double>((packed >> (9 * i)) & 511),
                    static_cast<int>(packed >> 27) - 24));
            break;
        case 0x84fa:
            channel = packed >> 24;
            break;
        case 0x1400:
            channel =
                format == red || format == rg || format == rgb || format == rgba
                    ? unorm(static_cast<std::int8_t>(word) / 127.0)
                    : word;
            break;
        default:
            channel = format == depth ? word >> (stride * 8 - 8)
                                      : std::min(word, 255U);
        }
    }
    return channels[3] << 24 | channels[0] << 16 | channels[1] << 8 |
           channels[2];
}

namespace {
    using Block = std::span<const std::uint8_t>;
    unsigned clamp_byte(int value)
    {
        return static_cast<unsigned>(std::clamp(value, 0, 255));
    }

    unsigned eac(
        Block b, unsigned index, bool alpha_channel, bool signed_channel)
    {
        constexpr int modifiers[16][4] { { 2, 5, 8, 14 }, { 2, 6, 9, 12 },
            { 1, 4, 7, 12 }, { 1, 3, 5, 12 }, { 2, 5, 7, 11 }, { 2, 6, 8, 10 },
            { 3, 6, 7, 10 }, { 2, 4, 7, 10 }, { 1, 5, 7, 9 }, { 1, 4, 7, 9 },
            { 1, 3, 7, 9 }, { 1, 4, 6, 9 }, { 2, 3, 6, 9 }, { 0, 1, 2, 9 },
            { 3, 5, 7, 8 }, { 2, 4, 6, 8 } };
        const auto byte = 2 + index * 3 / 8;
        const auto pair = (b[byte] << 8) | (byte < 7 ? b[byte + 1] : 0);
        const int selector = (pair >> (13 - index * 3 % 8)) & 7;
        const auto magnitude = modifiers[b[1] & 15][selector & 3];
        const int delta = selector < 4 ? -magnitude - 1 : magnitude;
        const int multiplier = b[1] >> 4;
        if (alpha_channel)
            return clamp_byte(b[0] + delta * multiplier);
        const int base =
            signed_channel
                ? std::max(
                      -127, static_cast<int>(static_cast<std::int8_t>(b[0]))) *
                      8
                : b[0] * 8 + 4;
        const auto value = base + delta * std::max(1, multiplier * 8);
        return clamp_byte((value * 255 + (signed_channel ? 511 : 1023)) /
                          (signed_channel ? 1023 : 2047));
    }

    // ETC2 selector planes are column-major. Overflow of a differential
    // endpoint selects the T, H or planar representation respectively.
    unsigned etc_color(Block b, unsigned x, unsigned y, bool punch)
    {
        const auto index = x * 4 + y;
        const auto selector = ((b[7 - index / 8] >> (index % 8)) & 1) |
                              (((b[5 - index / 8] >> (index % 8)) & 1) << 1);
        const bool transparent = punch && !(b[3] & 2);
        const auto delta = [](int v) { return (v & 3) - (v & 4); };
        const auto expand5 = [](int v) { return (v << 3) | (v >> 2); };
        const auto expand6 = [](int v) { return (v << 2) | (v >> 4); };
        const auto expand7 = [](int v) { return (v << 1) | (v >> 6); };
        const auto overflow = [&](unsigned i) {
            const auto v = (b[i] >> 3) + delta(b[i]);
            return v < 0 || v > 31;
        };
        const bool differential = punch || (b[3] & 2);
        const bool t = differential && overflow(0);
        const bool h = differential && !t && overflow(1);
        int color[3] { };
        if (differential && !t && !h && overflow(2)) {
            const int origin[] { expand6((b[0] >> 1) & 63),
                expand7(((b[0] & 1) << 6) | ((b[1] >> 1) & 63)),
                expand6(((b[1] & 1) << 5) | (b[2] & 24) | ((b[2] & 3) << 1) |
                        (b[3] >> 7)) };
            const int horizontal[] { expand6(((b[3] & 124) >> 1) | (b[3] & 1)),
                expand7(b[4] >> 1), expand6(((b[4] & 1) << 5) | (b[5] >> 3)) };
            const int vertical[] { expand6(((b[5] & 7) << 3) | (b[6] >> 5)),
                expand7(((b[6] & 31) << 2) | (b[7] >> 6)), expand6(b[7] & 63) };
            for (unsigned i = 0; i < 3; ++i)
                color[i] = (static_cast<int>(x) * (horizontal[i] - origin[i]) +
                               static_cast<int>(y) * (vertical[i] - origin[i]) +
                               4 * origin[i] + 2) >>
                           2;
        } else if (transparent && selector == 2)
            return 0;
        else if (t || h) {
            constexpr int distances[] { 3, 6, 11, 16, 23, 32, 41, 64 };
            const int first =
                t ? (((b[0] & 24) << 7) | ((b[0] & 3) << 8) | b[1])
                  : (((b[0] & 127) << 5) | (b[1] & 24) | ((b[1] & 3) << 1) |
                        (b[2] >> 7));
            const int second = t ? (b[2] << 4) | (b[3] >> 4)
                                 : ((b[2] & 127) << 5) | (b[3] >> 3);
            const int distance = distances[t ? ((b[3] & 12) >> 1) | (b[3] & 1)
                                             : (b[3] & 4) | ((b[3] & 1) << 1) |
                                                   (first >= second)];
            const auto endpoint =
                (t ? selector == 0 : selector < 2) ? first : second;
            const int adjustment = t ? (selector == 1      ? distance
                                           : selector == 3 ? -distance
                                                           : 0)
                                     : (selector & 1 ? -distance : distance);
            for (unsigned i = 0; i < 3; ++i)
                color[i] = ((endpoint >> (8 - 4 * i)) & 15) * 17 + adjustment;
        } else {
            constexpr int modifiers[8][2] { { 2, 8 }, { 5, 17 }, { 9, 29 },
                { 13, 42 }, { 18, 60 }, { 24, 80 }, { 33, 106 }, { 47, 183 } };
            const bool second = (b[3] & 1 ? y : x) >= 2;
            const int table = (b[3] >> (second ? 2 : 5)) & 7;
            const int amount = transparent && !(selector & 1)
                                   ? 0
                                   : modifiers[table][selector & 1];
            for (unsigned i = 0; i < 3; ++i) {
                const int base =
                    differential
                        ? expand5((b[i] >> 3) + (second ? delta(b[i]) : 0))
                        : ((b[i] >> (second ? 0 : 4)) & 15) * 17;
                color[i] = base + (selector & 2 ? -amount : amount);
            }
        }
        return 0xff000000U | clamp_byte(color[0]) << 16 |
               clamp_byte(color[1]) << 8 | clamp_byte(color[2]);
    }
} // namespace

std::vector<unsigned> gles_decode_etc2(std::span<const std::byte> bytes,
    unsigned format, unsigned width, unsigned height)
{
    const bool dual = format == 0x9272 || format == 0x9273;
    const bool alpha_channel = format >= 0x9278;
    const auto block_bytes = dual || alpha_channel ? 16U : 8U;
    if (!gles_abi::etc2(format) ||
        width > gles_abi::maximum_texture_dimension ||
        height > gles_abi::maximum_texture_dimension ||
        bytes.size() < ((width + 3) / 4) * ((height + 3) / 4) * block_bytes)
        return { };
    std::vector<unsigned> pixels(static_cast<std::size_t>(width) * height);
    Block data { reinterpret_cast<const std::uint8_t*>(bytes.data()),
        bytes.size() };
    for (unsigned by = 0; by < height; by += 4)
        for (unsigned bx = 0; bx < width; bx += 4) {
            for (unsigned y = 0; y < 4 && by + y < height; ++y)
                for (unsigned x = 0; x < 4 && bx + x < width; ++x) {
                    auto& pixel = pixels[(by + y) * width + bx + x];
                    const unsigned index = x * 4 + y;
                    if (format <= 0x9273) {
                        pixel = 0xff000000U |
                                eac(data, index, false, format & 1) << 16;
                        if (dual)
                            pixel |=
                                eac(data.subspan(8), index, false, format & 1)
                                << 8;
                    } else if (alpha_channel) {
                        pixel = (etc_color(data.subspan(8), x, y, false) &
                                    0xffffffU) |
                                eac(data, index, true, false) << 24;
                    } else
                        pixel = etc_color(data, x, y, format >= 0x9276);
                }
            data = data.subspan(block_bytes);
        }
    return pixels;
}
} // namespace ilemu
