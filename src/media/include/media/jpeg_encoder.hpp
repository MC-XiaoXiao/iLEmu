// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Encode emulated image-device output through the host JPEG codec.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ilemu {

// Host codec boundary used by hardware profiles that expose encoded image
// buffers to the guest. Input pixels are opaque 0xAARRGGBB words.
// A crop spans its first through last pixel, including the row gaps.
// A zero stride selects a tightly packed image.
[[nodiscard]] std::optional<std::vector<std::byte>> encode_jpeg_argb(
    std::span<const std::uint32_t> pixels, std::uint32_t width,
    std::uint32_t height, int quality = 90, std::uint32_t stride = 0);

} // namespace ilemu
