// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "graphics/host_graphics.hpp"

namespace ilemu {
// Optional operations for encoders sharing the compositor command stream.
class ScanoutCommandEncoder : public CommandEncoder {
public:
    // Equivalent to a full fill followed by an unrotated, nearest-filtered
    // premultiplied source-over draw of the same panel rectangle.
    [[nodiscard]] virtual bool clear_and_blend_panel(HostSurface& source,
        HostSurface& destination, std::uint32_t background) = 0;
    // Check the renderer as well as the FIFO before eliding a flush.
    [[nodiscard]] virtual bool flush_is_clean() const = 0;
};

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
