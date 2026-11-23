// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "graphics/framebuffer_composition.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace ilemu {

void blend_framebuffer_layer(std::vector<std::uint32_t>& pixels,
    DisplayGeometry geometry, std::vector<std::uint32_t>& source_pixels,
    DisplayGeometry source_geometry, const FramebufferRectangle& source,
    const FramebufferRectangle& destination)
{
    blend_framebuffer_layer(pixels, geometry, source_pixels, source_geometry,
        source, destination, 0);
}

void blend_framebuffer_layer(std::vector<std::uint32_t>& pixels,
    DisplayGeometry geometry, std::vector<std::uint32_t>& source_pixels,
    DisplayGeometry source_geometry, const FramebufferRectangle& source,
    const FramebufferRectangle& destination, std::uint32_t background)
{
    const auto blend_channel = [](std::uint32_t foreground,
                                   std::uint32_t destination_channel,
                                   std::uint32_t inverse_alpha) {
        return std::min(
            255U, foreground + (destination_channel * inverse_alpha + 127U) / 255U);
    };
    const auto clipped_edge = [](double value, std::uint32_t maximum) {
        return static_cast<int>(std::clamp(
            std::floor(value + 0.5), 0.0, static_cast<double>(maximum)));
    };
    const auto destination_left = clipped_edge(destination.x, geometry.width);
    const auto destination_top = clipped_edge(destination.y, geometry.height);
    const auto destination_right = clipped_edge(
        static_cast<double>(destination.x) + destination.width, geometry.width);
    const auto destination_bottom =
        clipped_edge(static_cast<double>(destination.y) + destination.height,
            geometry.height);
    const bool full_layer =
        source_geometry.width == geometry.width &&
        source_geometry.height == geometry.height &&
        source == FramebufferRectangle { 0, 0, static_cast<float>(geometry.width),
            static_cast<float>(geometry.height) } &&
        destination == source;
    if (pixels.empty()) {
        // Premultiplied source-over against transparent black is the source.
        // Against opaque black it has exactly the same RGB and full alpha.
        if (full_layer && (background == 0 || background == 0xff000000U)) {
            if (background == 0xff000000U) {
                for (auto& pixel : source_pixels)
                    pixel |= 0xff000000U;
            }
            pixels = std::move(source_pixels);
            return;
        }
        pixels.assign(geometry.pixel_count(), background);
    }
    if (destination_right <= destination_left ||
        destination_bottom <= destination_top)
        return;
    if (full_layer && std::all_of(source_pixels.begin(), source_pixels.end(),
            [](std::uint32_t pixel) { return (pixel >> 24U) == 255U; })) {
        pixels = std::move(source_pixels);
        return;
    }
    std::vector<std::uint32_t> source_columns(
        static_cast<std::size_t>(destination_right - destination_left));
    for (auto x = destination_left; x < destination_right; ++x) {
        const auto horizontal =
            (static_cast<float>(x) + 0.5F - destination.x) / destination.width;
        source_columns[static_cast<std::size_t>(x - destination_left)] =
            static_cast<std::uint32_t>(std::floor(std::clamp(
                static_cast<double>(source.x) + horizontal * source.width, 0.0,
                static_cast<double>(source_geometry.width - 1U))));
    }
    for (auto y = destination_top; y < destination_bottom; ++y) {
        const auto vertical =
            (static_cast<float>(y) + 0.5F - destination.y) / destination.height;
        const auto source_y = static_cast<std::uint32_t>(std::floor(
            std::clamp(static_cast<double>(source.y) + vertical * source.height,
                0.0, static_cast<double>(source_geometry.height - 1U))));
        for (auto x = destination_left; x < destination_right; ++x) {
            const auto source_x =
                source_columns[static_cast<std::size_t>(x - destination_left)];
            const auto source_pixel =
                source_pixels[static_cast<std::size_t>(source_y) *
                                  source_geometry.width +
                              static_cast<std::size_t>(source_x)];
            auto& destination_pixel =
                pixels[static_cast<std::size_t>(y) * geometry.width +
                       static_cast<std::size_t>(x)];
            const auto alpha = source_pixel >> 24U;
            if (alpha == 255U) {
                destination_pixel = source_pixel;
                continue;
            }
            const auto inverse_alpha = 255U - alpha;
            const auto output_alpha =
                blend_channel(alpha, destination_pixel >> 24U, inverse_alpha);
            const auto output_red = blend_channel((source_pixel >> 16U) & 0xffU,
                (destination_pixel >> 16U) & 0xffU, inverse_alpha);
            const auto output_green =
                blend_channel((source_pixel >> 8U) & 0xffU,
                    (destination_pixel >> 8U) & 0xffU, inverse_alpha);
            const auto output_blue = blend_channel(
                source_pixel & 0xffU, destination_pixel & 0xffU, inverse_alpha);
            destination_pixel = (output_alpha << 24U) | (output_red << 16U) |
                                (output_green << 8U) | output_blue;
        }
    }
}

} // namespace ilemu
