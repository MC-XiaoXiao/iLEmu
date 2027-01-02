// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "graphics/host_graphics.hpp"

namespace ilemu {
inline HostCompositeMode panel_layer_mode(const HostSurface& source, HostRectangle full,
    HostRectangle input, HostRectangle output, HostRotation rotation,
    std::uint32_t background, bool single, bool camera)
{
    if (single && !camera && background == 0xff000000U && input == full &&
        output == full && rotation == HostRotation::Identity && source.opaque_alpha())
        return HostCompositeMode::Copy;
    return HostCompositeMode::PremultipliedSourceOver;
}
} // namespace ilemu
