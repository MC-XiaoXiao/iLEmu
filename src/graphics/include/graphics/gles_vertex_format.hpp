// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "graphics/gles_abi.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <span>

namespace ilemu {

inline std::uint32_t gles_vertex_width(std::uint32_t type, std::uint32_t size)
{
    switch (type) {
    case gles_abi::int_2101010:
    case gles_abi::unsigned_int_2101010:
        return size == 4 ? 4U : 0U;
    case gles_abi::int_type:
    case gles_abi::unsigned_int:
    case gles_abi::float_type:
    case gles_abi::fixed:
        return size * 4U;
    case gles_abi::half_float:
    case gles_abi::short_type:
    case gles_abi::unsigned_short:
        return size * 2U;
    case gles_abi::byte:
    case gles_abi::unsigned_byte:
        return size;
    default:
        return 0;
    }
}

// Decode the little-endian guest layout for software draws and constant
// per-instance inputs on hosts without vertex attribute divisors.
inline bool decode_gles_vertex(std::span<const std::byte> source,
    std::span<float> output, std::uint32_t type, bool normalized)
{
    namespace gl = gles_abi;
    const auto width =
        gles_vertex_width(type, static_cast<std::uint32_t>(output.size()));
    if (!width || width > source.size())
        return false;
    const bool packed =
        type == gl::int_2101010 || type == gl::unsigned_int_2101010;
    const auto bytes = packed ? 4U : width / output.size();
    for (std::size_t i = 0; i < output.size(); ++i) {
        std::uint32_t word = 0;
        for (std::size_t j = 0; j < bytes; ++j)
            word |= std::to_integer<std::uint32_t>(
                        source[(packed ? 0 : i * bytes) + j])
                    << (8 * j);
        if (type == gl::float_type) {
            output[i] = std::bit_cast<float>(word);
        } else if (type == gl::half_float) {
            const auto exponent = (word >> 10U) & 31U, mantissa = word & 1023U;
            const auto magnitude =
                exponent == 31U
                    ? (mantissa ? std::numeric_limits<float>::quiet_NaN()
                                : std::numeric_limits<float>::infinity())
                    : std::ldexp(static_cast<float>(
                                     mantissa + (exponent ? 1024U : 0U)),
                          exponent ? static_cast<int>(exponent) - 25 : -24);
            output[i] = word & 0x8000U ? -magnitude : magnitude;
        } else if (type == gl::fixed) {
            output[i] =
                static_cast<float>(static_cast<std::int32_t>(word)) / 65536.0F;
        } else {
            const auto bits = packed ? (i == 3 ? 2U : 10U) : 8U * bytes;
            const auto mask = UINT32_MAX >> (32U - bits);
            if (packed)
                word = (word >> (i * 10U)) & mask;
            if (type == gl::int_type || type == gl::short_type ||
                type == gl::byte || type == gl::int_2101010) {
                const auto sign = 1U << (bits - 1U);
                const auto value = static_cast<float>(
                    static_cast<std::int32_t>((word ^ sign) - sign));
                output[i] =
                    normalized
                        ? std::max(-1.0F, value / static_cast<float>(sign - 1U))
                        : value;
            } else {
                output[i] = static_cast<float>(word) /
                            (normalized ? static_cast<float>(mask) : 1.0F);
            }
        }
    }
    return true;
}
} // namespace ilemu
