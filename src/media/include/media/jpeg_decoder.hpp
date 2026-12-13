// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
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
