// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>

namespace ilemu::kernel_iokit::display {

// Convert the three-plane IOMobileFramebuffer SwapEnd structure to the
// four-plane scanout layout. The token and the first three surface IDs
// have not moved. The fourth plane is absent, not an alias of source.x.
inline constexpr std::size_t scanout_size = 0x138;
inline constexpr std::size_t three_plane_size = 0x1a8;
// Extra per-frame metadata follows the same three layer descriptors.
inline constexpr std::size_t extended_three_plane_size = 0x220;
using ScanoutPacket = std::array<std::byte, scanout_size>;

inline ScanoutPacket expand_three_plane_swap(
    std::span<const std::byte, three_plane_size> input)
{
    ScanoutPacket output {};
    const auto copy = [&](std::size_t from, std::size_t to, std::size_t count) {
        std::copy_n(input.data() + from, count, output.data() + to);
    };
    copy(0x18, 0x18, 16); // token and IOSurface IDs
    copy(0x28, 0x2c, 48); // source rectangles
    copy(0x70, 0xcc, 48); // destination rectangles
    copy(0xa0, 0x10c, 12); // enabled, completed, background
    copy(0xb0, 0x11c, 12); // transforms
    output[0x10c] &= std::byte { 0xf7 };
    output[0x110] &= std::byte { 0xf7 };
    return output;
}

} // namespace ilemu::kernel_iokit::display
