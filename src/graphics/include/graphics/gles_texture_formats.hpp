// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

namespace ilemu {
struct GlesTextureFormat {
    std::uint32_t internal, external, type;
    std::array<std::uint32_t, 6> bits;
    [[nodiscard]] bool accepts(std::uint32_t input) const;
    [[nodiscard]] static const GlesTextureFormat* find(std::uint32_t internal);
};
[[nodiscard]] std::uint32_t gles_pixel_bytes(
    std::uint32_t format, std::uint32_t type);
[[nodiscard]] std::uint32_t gles_decode_pixel(
    std::span<const std::byte> bytes, std::uint32_t format, std::uint32_t type);
[[nodiscard]] std::vector<std::uint32_t> gles_decode_etc2(
    std::span<const std::byte> bytes, std::uint32_t format, std::uint32_t width,
    std::uint32_t height);
} // namespace ilemu
