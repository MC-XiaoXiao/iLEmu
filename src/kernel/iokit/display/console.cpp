// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/display_console.hpp"

#include "foundation/darwin_version.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace ilemu {

namespace {
    constexpr std::uint32_t spinner_logical_size = 32;
    constexpr std::uint32_t spinner_spokes = 12;
    constexpr std::uint32_t spinner_frames = 24;
    constexpr std::uint64_t spinner_interval_ns = (1000U / 24U) * 1'000'000ULL;

    struct SpokeDirection {
        double x;
        double y;
    };

    // 12 clockwise spokes starting at 12 o'clock (30-degree steps).
    constexpr double half_sqrt3 = 0.86602540378443864676;
    constexpr std::array<SpokeDirection, spinner_spokes> spoke_directions { {
        { 0.0, -1.0 },
        { 0.5, -half_sqrt3 },
        { half_sqrt3, -0.5 },
        { 1.0, 0.0 },
        { half_sqrt3, 0.5 },
        { 0.5, half_sqrt3 },
        { 0.0, 1.0 },
        { -0.5, half_sqrt3 },
        { -half_sqrt3, 0.5 },
        { -1.0, 0.0 },
        { -half_sqrt3, -0.5 },
        { -0.5, -half_sqrt3 },
    } };

    // Procedural clean-room 12-spoke progress spinner on a 32x32 logical grid.
    std::uint32_t sample_spinner_gray(
        double logical_x, double logical_y, double aa_scale, double head_spoke)
    {
        constexpr double half_extent = static_cast<double>(spinner_logical_size) * 0.5;
        constexpr double inner_radius = 6.5;
        constexpr double outer_radius = 13.5;
        constexpr double half_width = 1.15;
        constexpr double seg_start = inner_radius + half_width;
        constexpr double seg_end = outer_radius - half_width;
        constexpr double min_r = inner_radius - 1.5;
        constexpr double max_r = outer_radius + 1.5;

        const double px = logical_x - half_extent;
        const double py = logical_y - half_extent;
        const double r_sq = px * px + py * py;
        if (r_sq < min_r * min_r || r_sq > max_r * max_r)
            return 0U;

        double intensity = 0.0;
        for (std::uint32_t spoke = 0; spoke < spinner_spokes; ++spoke) {
            const auto& dir = spoke_directions[spoke];
            const double proj = std::clamp(px * dir.x + py * dir.y, seg_start, seg_end);
            const double dx = px - proj * dir.x;
            const double dy = py - proj * dir.y;
            const double dist = std::sqrt(dx * dx + dy * dy) - half_width;
            const double coverage = std::clamp(0.5 - dist * aa_scale, 0.0, 1.0);
            if (coverage <= 0.0)
                continue;
            double lag = head_spoke - static_cast<double>(spoke);
            if (lag < 0.0)
                lag += static_cast<double>(spinner_spokes);
            const double brightness = 0.22 + 0.78 * std::exp(-lag * 0.28);
            intensity = std::max(intensity, coverage * brightness);
        }

        const double clamped = std::clamp(intensity * 255.0, 0.0, 255.0);
        return static_cast<std::uint32_t>(std::lround(clamped));
    }
} // namespace

void DisplayConsole::configure(DarwinVersion version)
{
    native_scale_ = version >= DarwinGeneration::Ios6;
}

void DisplayConsole::open(std::uint32_t connection)
{
    clients_.insert(connection);
    deadline_.reset();
}

void DisplayConsole::frame_presented()
{
    guest_has_presented_ = true;
}

void DisplayConsole::close(std::uint32_t connection, std::uint64_t now)
{
    if (clients_.erase(connection) == 0 || !clients_.empty() ||
        !guest_has_presented_)
        return;
    started_at_ = now;
    deadline_ = now;
}

std::optional<std::uint64_t> DisplayConsole::next_deadline() const
{
    return deadline_;
}

std::optional<std::vector<std::uint32_t>> DisplayConsole::take_frame(
    std::uint64_t now, DisplayGeometry panel, DisplayGeometry logical,
    bool powered_on)
{
    if (!deadline_ || now < *deadline_ || !panel.valid())
        return std::nullopt;
    const auto elapsed = now - started_at_;
    const auto until_next = spinner_interval_ns - elapsed % spinner_interval_ns;
    deadline_ = now > std::numeric_limits<std::uint64_t>::max() - until_next
                    ? std::numeric_limits<std::uint64_t>::max()
                    : now + until_next;
    if (!powered_on)
        return std::nullopt;

    const auto scale = logical.valid()
                           ? std::max(1U, std::min(panel.width / logical.width,
                                              panel.height / logical.height))
                           : 1U;
    const auto width = spinner_logical_size * scale;
    const auto height = spinner_logical_size * scale;
    if (width > panel.width || height > panel.height)
        return std::nullopt;

    const auto render_scale = native_scale_ ? scale : 1U;
    const auto frame = (elapsed / spinner_interval_ns + 1U) % spinner_frames;
    const double head_spoke = static_cast<double>(frame) * 0.5;
    const double aa_scale = static_cast<double>(render_scale);
    const double inv_render_scale = 1.0 / aa_scale;

    const auto left = (panel.width - width) / 2U;
    const auto top = (panel.height - height) / 2U;
    std::vector<std::uint32_t> pixels(panel.pixel_count(), 0xff000000U);
    for (std::uint32_t y = 0; y < height; ++y) {
        const auto sy = y * render_scale / scale;
        const double logical_y = (static_cast<double>(sy) + 0.5) * inv_render_scale;
        for (std::uint32_t x = 0; x < width; ++x) {
            const auto sx = x * render_scale / scale;
            const double logical_x = (static_cast<double>(sx) + 0.5) * inv_render_scale;
            const auto gray = sample_spinner_gray(logical_x, logical_y, aa_scale, head_spoke);
            pixels[(top + y) * panel.width + left + x] =
                0xff000000U | gray * 0x00010101U;
        }
    }
    return pixels;
}

} // namespace ilemu
