// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Describe client-memory layout independently of texture dimensions.

#pragma once

#include "graphics/gles_abi.hpp"

#include <cstdint>
#include <optional>
#include <vector>

namespace ilemu {

class AddressSpace64;

[[nodiscard]] constexpr bool valid_gles_pixel_alignment(std::uint32_t value)
{
    return value == 1 || value == 2 || value == 4 || value == 8;
}

struct GlesPixelUnpack {
    std::uint32_t alignment { gles_abi::default_pixel_alignment };
    // Zero selects the upload width. Row length and skips are in pixels/rows,
    // not bytes, and apply to both image and subimage uploads.
    std::uint32_t row_length { };
    std::uint32_t skip_rows { };
    std::uint32_t skip_pixels { };
    // APPLE_row_bytes overrides row length and alignment when nonzero.
    std::uint32_t row_bytes { };
};

// Source layout used only when the guest supplied no row layout and the
// bitmap has no adjacent descriptor. Explicit GLES pixel-store state wins.
enum class GlesClientBitmapProfile {
    Standard,
    Sgx543AlignedClientBitmap,
};

[[nodiscard]] std::uint32_t gles_client_pixel_bytes(std::uint32_t format, std::uint32_t type);

// Decode an ES2 client image into the renderer's ARGB texels. A validated
// producer pitch is used only without a row length, skips, byte pitch or SBPC layout.
[[nodiscard]] std::uint32_t unpack_gles_texture_2d(AddressSpace64&,
    std::uint32_t width, std::uint32_t height, std::uint32_t internal_format,
    std::uint32_t format, std::uint32_t type, std::uint64_t pixels,
    const GlesPixelUnpack&,
    std::vector<std::uint32_t>& result,
    std::optional<std::uint32_t> producer_row_bytes = std::nullopt);

[[nodiscard]] std::optional<std::vector<std::uint32_t>> unpack_gles_pvrtc(
    AddressSpace64&, std::uint32_t width, std::uint32_t height, std::uint32_t format,
    std::uint32_t size, std::uint64_t address);

} // namespace ilemu
