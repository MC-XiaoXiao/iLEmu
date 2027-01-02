// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

#include "foundation/display_geometry.hpp"

namespace ilemu {

// A prepared firmware asset, independent of SDL and the guest compositor.
class BootLogo {
public:
    // Center native pixels on a black panel. Alpha is composited onto black;
    // oversized images are clipped rather than distorted or enlarged.
    [[nodiscard]] static std::vector<std::uint32_t> load(
        const std::filesystem::path& path, DisplayGeometry panel);
    [[nodiscard]] static std::vector<std::uint32_t> placeholder(
        DisplayGeometry panel, DisplayGeometry user_interface);
};

} // namespace ilemu
