// SPDX-License-Identifier: GPL-3.0-or-later
//
// Decode a bounded hardware JPEG request to opaque ARGB pixels.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ilemu {

inline constexpr std::size_t maximum_jpeg_input_bytes = 16U * 1024U * 1024U;

// Only single-scan, 8-bit images matching the destination are accepted.
[[nodiscard]] std::optional<std::vector<std::uint32_t>> decode_jpeg_argb(
    std::span<const std::byte> encoded, std::uint32_t width,
    std::uint32_t height);

} // namespace ilemu
