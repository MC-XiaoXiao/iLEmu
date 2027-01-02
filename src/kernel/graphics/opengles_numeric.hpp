// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>

namespace ilemu {

inline std::uint32_t encode_gles_real(float value, bool fixed)
{
    if (!fixed)
        return std::bit_cast<std::uint32_t>(value);
    const auto scaled = std::round(static_cast<double>(value) * 65536.0);
    return std::isnan(scaled)
               ? 0U
               : static_cast<std::uint32_t>(static_cast<std::int32_t>(
                     std::clamp(scaled, -2147483648.0, 2147483647.0)));
}

} // namespace ilemu
