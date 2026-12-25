// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "graphics/framebuffer_composition.hpp"

#include "graphics/display.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <type_traits>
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

bool framebuffer_opaque(std::span<const std::uint32_t> pixels)
{
    const auto opaque = [](auto pixel) { return (pixel >> 24U) == 255U; };
    if (pixels.empty() || !opaque(pixels.front()) || !opaque(pixels.back()) ||
        !opaque(pixels[pixels.size() / 2]))
        return false;
    // Keep early exit for sparse overlays and let opaque runs vectorize.
    while (pixels.size() >= 256) {
        auto mask = 0xff000000U;
        for (auto pixel : pixels.first<256>())
            mask &= pixel;
        if (!opaque(mask))
            return false;
        pixels = pixels.subspan(256);
    }
    return std::ranges::all_of(pixels, opaque);
}

FramebufferCoverage framebuffer_coverage(std::span<const std::uint32_t> pixels,
    DisplayGeometry geometry)
{
    if (!geometry.valid() || pixels.size() != geometry.pixel_count())
        return { false, 0, geometry.height };
    if (framebuffer_opaque(pixels))
        return { true, 0, geometry.height };
    const auto zero = [](auto p) { return p == 0; };
    const auto first = std::find_if_not(pixels.begin(), pixels.end(), zero);
    if (first == pixels.end())
        return { false, 0, 0 };
    const auto last = std::find_if_not(pixels.rbegin(), pixels.rend(), zero);
    return { false, static_cast<std::uint32_t>(first - pixels.begin()) / geometry.width,
        geometry.height - static_cast<std::uint32_t>(last - pixels.rbegin()) / geometry.width };
}

static constexpr unsigned scale_channel(unsigned product)
{
    const auto biased = product + 128U;
    return (biased + (biased >> 8U)) >> 8U;
}

static_assert([] {
    for (unsigned i = 0; i <= 255U * 255U; ++i)
        if (scale_channel(i) != (i + 127U) / 255U)
            return false;
    return true;
}());

template<class Source>
static void blend_layer(std::vector<std::uint32_t>& pixels,
    DisplayGeometry geometry, Source& source_pixels,
    DisplayGeometry source_geometry, const FramebufferRectangle& source,
    const FramebufferRectangle& destination, std::uint32_t background,
    const FramebufferCoverage* coverage = nullptr)
{
    if (!source_geometry.valid() || source_pixels.empty())
        return;
    const auto blend_channel = [](std::uint32_t foreground,
                                   std::uint32_t destination_channel,
                                   std::uint32_t inverse_alpha) {
        return std::min(
            255U, foreground + scale_channel(destination_channel * inverse_alpha));
    };
    const auto clipped_edge = [](double value, std::uint32_t maximum) {
        return static_cast<int>(std::clamp(
            std::floor(value + 0.5), 0.0, static_cast<double>(maximum)));
    };
    const auto destination_left = clipped_edge(destination.x, geometry.width);
    auto destination_top = clipped_edge(destination.y, geometry.height);
    const auto destination_right = clipped_edge(
        static_cast<double>(destination.x) + destination.width, geometry.width);
    auto destination_bottom =
        clipped_edge(static_cast<double>(destination.y) + destination.height,
            geometry.height);
    const bool full_layer =
        source_geometry.width == geometry.width &&
        source_geometry.height == geometry.height &&
        source == FramebufferRectangle { 0, 0, static_cast<float>(geometry.width),
            static_cast<float>(geometry.height) } &&
        destination == source;
    // A translated or scaled self-blit can overwrite a later source
    // sample. Compare half-open ranges even for interior source spans.
    if (!pixels.empty()) {
        const std::less<const void*> before;
        if (before(source_pixels.data(), pixels.data() + pixels.size()) &&
            before(pixels.data(), source_pixels.data() + source_pixels.size()) &&
            !(full_layer && pixels.data() == source_pixels.data())) {
            std::vector<std::uint32_t> snapshot(source_pixels.begin(), source_pixels.end());
            blend_layer(pixels, geometry, snapshot, source_geometry, source, destination, background);
            return;
        }
    }
    if (pixels.empty()) {
        // Premultiplied source-over against transparent black is the source.
        // Against opaque black it has exactly the same RGB and full alpha.
        if (full_layer && (background == 0 || background == 0xff000000U)) {
            if constexpr (std::is_same_v<Source, std::vector<std::uint32_t>>) {
                if (background)
                    for (auto& pixel : source_pixels)
                        pixel |= background;
                pixels = std::move(source_pixels);
            } else {
                pixels = acquire_pixel_buffer(source_pixels.size());
                std::transform(source_pixels.begin(), source_pixels.end(), pixels.begin(),
                    [background](auto pixel) { return pixel | background; });
            }
            return;
        }
        pixels = acquire_pixel_buffer(geometry.pixel_count());
        std::fill(pixels.begin(), pixels.end(), background);
    }
    if (destination_right <= destination_left ||
        destination_bottom <= destination_top)
        return;
    if (full_layer && (coverage && coverage->all_opaque
            ? *coverage->all_opaque : framebuffer_opaque(source_pixels))) {
        if (pixels.data() == source_pixels.data())
            return;
        if constexpr (std::is_same_v<Source, std::vector<std::uint32_t>>)
            pixels = std::move(source_pixels);
        else
            std::copy(source_pixels.begin(), source_pixels.end(), pixels.begin());
        return;
    }
    // With very tall sources float pixel centers may round into a neighbor.
    if (coverage && full_layer && geometry.height <= (1U << 20)) {
        destination_top = std::max(destination_top, static_cast<int>(coverage->first_nonzero_row));
        destination_bottom = std::min(destination_bottom,
            static_cast<int>(coverage->last_nonzero_row_exclusive));
        if (destination_top >= destination_bottom)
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
    // Prove contiguity from the original rounded coordinates, including
    // fractional offsets and clipping. Scaled rows retain their gather map.
    bool contiguous = true;
    for (std::size_t i = 1; i < source_columns.size(); ++i)
        if (source_columns[i] != source_columns.front() + i) {
            contiguous = false;
            break;
        }
    for (auto y = destination_top; y < destination_bottom; ++y) {
        const auto vertical =
            (static_cast<float>(y) + 0.5F - destination.y) / destination.height;
        const auto source_y = static_cast<std::uint32_t>(std::floor(
            std::clamp(static_cast<double>(source.y) + vertical * source.height,
                0.0, static_cast<double>(source_geometry.height - 1U))));
        const auto* row = source_pixels.data() + std::size_t { source_y } * source_geometry.width;
        auto* output = pixels.data() + static_cast<std::size_t>(y) * geometry.width + destination_left;
        const auto* first = row + source_columns.front();
        const auto width = source_columns.size();
        const auto blend = [&](std::size_t x) {
            const auto source_pixel = contiguous ? first[x] : row[source_columns[x]];
            // Zero alpha alone is insufficient for non-premultiplied input.
            if (!source_pixel)
                return;
            auto& destination_pixel = output[x];
            const auto alpha = source_pixel >> 24U;
            if (alpha == 255U) {
                destination_pixel = source_pixel;
                return;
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
        };
        std::size_t x = 0;
        if (contiguous && pixels.data() != source_pixels.data()) {
            for (; x + 32 <= width; x += 32) {
                std::uint32_t any = 0, mask = 0xff000000U;
                for (std::size_t i = 0; i < 32; ++i) {
                    any |= first[x + i];
                    mask &= first[x + i];
                }
                if (!any)
                    continue;
                if ((mask >> 24U) == 255U)
                    std::copy_n(first + x, 32, output + x);
                else
                    for (std::size_t i = 0; i < 32; ++i)
                        blend(x + i);
            }
        }
        for (; x < width; ++x)
            blend(x);
    }
}

void blend_framebuffer_layer(std::vector<std::uint32_t>& pixels,
    DisplayGeometry geometry, std::vector<std::uint32_t>& source_pixels,
    DisplayGeometry source_geometry, const FramebufferRectangle& source,
    const FramebufferRectangle& destination, std::uint32_t background)
{
    blend_layer(pixels, geometry, source_pixels, source_geometry, source, destination, background);
}

void blend_framebuffer_layer(std::vector<std::uint32_t>& pixels,
    DisplayGeometry geometry, std::span<const std::uint32_t> source_pixels,
    DisplayGeometry source_geometry, const FramebufferRectangle& source,
    const FramebufferRectangle& destination, std::uint32_t background,
    const FramebufferCoverage* coverage)
{
    blend_layer(pixels, geometry, source_pixels, source_geometry, source, destination, background, coverage);
}

} // namespace ilemu
