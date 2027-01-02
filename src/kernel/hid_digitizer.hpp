// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "foundation/touch_input.hpp"

#include <cstdint>

namespace ilemu::hid_digitizer {

inline constexpr std::uint32_t range_changed = 1U;
inline constexpr std::uint32_t touch_changed = 2U;
inline constexpr std::uint32_t position_changed = 4U;
inline constexpr std::uint32_t identity_changed = 0x20U;
inline constexpr std::uint32_t cancelled = 0x80U;
inline constexpr std::uint32_t edge_tip = 0x800U;
inline constexpr std::uint32_t corner = 0x1000U;

[[nodiscard]] constexpr std::uint32_t change_mask(TouchPhase phase)
{
    auto mask = position_changed;
    if (phase != TouchPhase::Move)
        mask |= range_changed | touch_changed;
    if (phase == TouchPhase::Down)
        mask |= identity_changed;
    if (phase == TouchPhase::Cancel)
        mask |= cancelled;
    return mask;
}

// Grape origin qualifiers describe where contact began in logical display
// points. BackBoard can rebuild a hand from fingers, so both carry them.
[[nodiscard]] constexpr std::uint32_t origin_mask(
    float x, float y, float width, float height)
{
    constexpr float edge_extent = 10.0F;
    const bool near_x_edge = x < edge_extent || x >= width - edge_extent;
    const bool near_y_edge = y < edge_extent || y >= height - edge_extent;
    if (near_x_edge && near_y_edge)
        return corner;
    return near_x_edge || near_y_edge ? edge_tip : 0U;
}

} // namespace ilemu::hid_digitizer
