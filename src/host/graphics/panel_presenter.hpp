// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "graphics/display.hpp"
#include "graphics/host_graphics.hpp"

namespace ilemu {

// Optional native scanout extension. Keep the public device API and the
// original panel pixels intact for readback, repaint and software fallback.
class PanelPresenter {
public:
    virtual ~PanelPresenter() = default;
    [[nodiscard]] virtual bool supports_panel_draw() const = 0;
    [[nodiscard]] virtual HostGraphicsDevice::PresentResult present_panel(
        const std::shared_ptr<HostSurface>& surface,
        std::chrono::nanoseconds period, DisplayOrientation orientation,
        std::uint8_t backlight,
        std::chrono::steady_clock::time_point* submitted_at = nullptr) = 0;
};

} // namespace ilemu
