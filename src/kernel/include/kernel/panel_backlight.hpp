/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <ratio>

namespace ilemu {

// The panel applies the firmware's integer level and 16.16-second fade request.
// Clock values are Guest monotonic nanoseconds, independent of host rendering.
class PanelBacklight {
public:
    [[nodiscard]] bool accepts_changes() const { return accepts_changes_; }

    void set_enabled(bool enabled)
    {
        accepts_changes_ = enabled;
        if (!enabled) {
            initial_ = target_ = 255;
            started_ = finished_ = refresh_at_ = last_repaint_ = 0;
            last_scanout_ = 0;
            last_scanout_at_.reset();
            deadline_.reset();
        }
    }

    // The virtual panel uses the native HID display's uncalibrated 400-nit
    // luminance range. brightness-nits is a 16.16 cd/m^2 driver request.
    static constexpr std::uint32_t peak_luminance_nits = 400U;
    [[nodiscard]] static std::uint8_t level_for_luminance(std::uint32_t nits)
    {
        constexpr auto peak = peak_luminance_nits << 16U;
        // Quantize physical luminance into 256 PWM steps. The upper bucket
        // represents full brightness, including the firmware's rounded peak.
        const auto level = static_cast<std::uint64_t>(nits) * 256U / peak;
        return static_cast<std::uint8_t>(std::min(level, std::uint64_t { 255U }));
    }

    void set(std::uint8_t level, std::uint32_t fade_period, std::uint64_t now)
    {
        if (!accepts_changes_)
            return;
        initial_ = sample(now);
        target_ = level;
        started_ = now;
        if (fade_period)
            refresh_at_ = 0;
        using FadePeriod = std::chrono::duration<std::uint32_t, std::ratio<1, 65536>>;
        finished_ = now + static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                FadePeriod { fade_period }).count());
        deadline_ = now;
    }

    [[nodiscard]] std::optional<std::uint64_t> next_deadline() const
    {
        return deadline_;
    }

    struct Update {
        std::uint8_t level;
        bool defer_refresh;
    };

    Update advance(std::uint64_t now, std::uint64_t sample_period,
        std::uint8_t submitted_level, std::uint64_t scanout)
    {
        if (started_ == finished_) {
            // Latch an immediate write for the next scanout. A client
            // transaction may itself have to cross a panel boundary before
            // the compositor can present it. Never move a pending deadline
            // forward until a frame has actually carried that level.
            if (submitted_level == target_) {
                refresh_at_ = 0;
                deadline_.reset();
                return { target_, false };
            }
            if (!refresh_at_ || (deadline_ == started_ && submitted_level == initial_)) {
                refresh_at_ = started_ + 2 * sample_period;
                // Once the panel is refreshing static content on its own,
                // keep subsequent writes at the native sampling cadence.
                if (last_repaint_ && started_ - last_repaint_ < 2 * sample_period)
                    refresh_at_ = std::max(started_, last_repaint_ + sample_period);
            }
            if (now < refresh_at_) {
                deadline_ = refresh_at_;
                return { target_, true };
            }
            refresh_at_ = 0;
            last_repaint_ = now;
        }
        // Preserve this edge if the measured panel period changes during
        // a fade. Recomputing from its start can queue two samples together.
        if (now < finished_) {
            // A guest present already latches the current brightness. Replaying
            // the previous surface as well competes for the same panel slot
            // and can block composition of the next frame. Allow one missed
            // sample for jitter, then resume repaints for static content.
            if (scanout != last_scanout_) {
                last_scanout_ = scanout;
                last_scanout_at_ = now;
            }
            const auto edge = deadline_.value_or(started_);
            deadline_ = std::min(finished_,
                now + sample_period - (now - edge) % sample_period);
            return { sample(now), last_scanout_at_ &&
                now - *last_scanout_at_ < 2 * sample_period };
        }
        deadline_.reset();
        return { target_, false };
    }

private:
    [[nodiscard]] std::uint8_t sample(std::uint64_t now) const
    {
        if (now >= finished_)
            return target_;
        const auto fraction = static_cast<double>(now - started_) /
                              static_cast<double>(finished_ - started_);
        return static_cast<std::uint8_t>(std::lround(
            std::lerp(static_cast<double>(initial_),
                static_cast<double>(target_), fraction)));
    }

    std::uint8_t initial_ { 255 };
    std::uint8_t target_ { 255 };
    std::uint64_t started_ { };
    std::uint64_t finished_ { };
    std::uint64_t refresh_at_ { };
    std::uint64_t last_repaint_ { };
    std::uint64_t last_scanout_ { };
    std::optional<std::uint64_t> last_scanout_at_;
    std::optional<std::uint64_t> deadline_;
    bool accepts_changes_ { true };
};

} // namespace ilemu
