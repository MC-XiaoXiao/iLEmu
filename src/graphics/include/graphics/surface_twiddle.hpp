// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <bit>

#include "graphics/surface_store.hpp"

namespace ilemu {

// Packed square s551 client textures use the MBX Morton layout. Neither
// pitched images nor the opaque L555 and RG15 formats imply this ordering.
[[nodiscard]] constexpr bool surface_is_twiddled_1555(
    const SurfaceStore::Backing& backing)
{
    return backing.pixel_format == surface_pixel_format_argb1555 &&
           backing.width == backing.height &&
           std::has_single_bit(backing.width) &&
           backing.bytes_per_row == std::uint64_t { backing.width } * 2U;
}

// The caller supplies a logical rectangle. The first source pixel for a
// write is the top left of that rectangle, even when the span is pitched.
[[nodiscard]] std::optional<std::vector<std::uint32_t>> read_twiddled_1555(
    AddressSpace& memory, const SurfaceStore::Backing& backing,
    HostRectangle rectangle);
[[nodiscard]] bool write_twiddled_1555(AddressSpace& memory,
    const SurfaceStore::Backing& backing, HostRectangle rectangle,
    std::span<const std::uint32_t> pixels, std::size_t stride);

} // namespace ilemu
