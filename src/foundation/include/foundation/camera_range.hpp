// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace ilemu {

// Android delivers video-range samples, including for full-range guests.
// Preserve neutral chroma and round each component before subsampling.
inline constexpr auto full_range_chroma = [] {
    std::array<std::uint8_t, 256> uv { };
    for (int i = 0; i < 256; ++i) {
        const auto delta = (i - 128) * 255;
        uv[unsigned(i)] = static_cast<std::uint8_t>(
            std::clamp(128 + (delta + (delta < 0 ? -112 : 112)) / 224, 0, 255));
    }
    return uv;
}();

constexpr std::uint8_t full_range_luma(unsigned y)
{
    // Q13 gives the same result as rounding 255 * (y - 16) / 219
    // for every byte and keeps the vertical filter vectorizable.
    return static_cast<std::uint8_t>(
        ((std::clamp(y, 16U, 235U) - 16) * 9539 + 4096) >> 13);
}

} // namespace ilemu
