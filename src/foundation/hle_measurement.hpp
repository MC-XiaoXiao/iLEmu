// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "foundation/performance.hpp"

namespace ilemu {

// Only the final invocation contributes a call. Exclude time parked on a
// host wait, and keep runner replay aggregated under its subsystem.
struct HleMeasurement {
    using Clock = std::chrono::steady_clock;
    bool enabled = performance_counters().enabled();
    Clock::time_point start = enabled ? Clock::now() : Clock::time_point {};

    void record(std::string_view image, std::string_view symbol, bool live = true) const
    {
        if (!enabled)
            return;
        const auto elapsed = Clock::now() - start;
        const bool detailed = (live && performance_counters().display_window_active() &&
            symbol.starts_with("_gl")) || symbol.starts_with("_mbx") ||
            symbol.starts_with("_CoreSurface") || symbol.starts_with("__coreSurface") ||
            symbol.starts_with("_IOMobileFramebuffer");
        auto name = image.substr(image.find_last_of('/') + 1);
        if (name.ends_with(".dylib"))
            name.remove_suffix(6);
        performance_counters().record_hle(detailed ? symbol : name.empty() ? "unknown" : name,
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()));
    }
};

} // namespace ilemu
