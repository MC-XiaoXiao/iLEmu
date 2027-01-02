// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "graphics/framebuffer_composition.hpp"
#include <algorithm>
#include <bit>
#include <cstring>

namespace ilemu::readback {

// Reduce whole rows so the pixel loops can vectorize. Transparent RGB still
// counts toward the nonzero extent, independently of the alpha reduction.
struct Coverage {
    struct Row {
        std::uint32_t any {}, all { 0xff000000U };
        void add(std::uint32_t pixel)
        {
            any |= pixel;
            all &= pixel;
        }
    };
    bool opaque { true };
    std::uint32_t first { UINT32_MAX }, end {};
    void add(std::uint32_t y, Row row)
    {
        opaque &= row.all == 0xff000000U;
        if (row.any) {
            first = std::min(first, y);
            end = std::max(end, y + 1);
        }
    }
    FramebufferCoverage result(DisplayGeometry geometry) const
    {
        if (!geometry.valid())
            return { false, 0, geometry.height };
        return { opaque, end ? first : 0, end };
    }
};

template<bool Deferred>
FramebufferCoverage native(std::span<std::uint32_t> pixels, DisplayGeometry size, bool inverted)
{
    if (inverted)
        return Deferred ? framebuffer_coverage(pixels, size) : FramebufferCoverage {};
    Coverage coverage;
    for (std::uint32_t y = 0; y < size.height / 2; ++y) {
        const auto opposite = size.height - 1 - y;
        auto top = pixels.subspan(static_cast<std::size_t>(y) * size.width, size.width);
        auto bottom = pixels.subspan(static_cast<std::size_t>(opposite) * size.width, size.width);
        Coverage::Row a, b;
        for (std::size_t x = 0; x < size.width; ++x) {
            std::swap(top[x], bottom[x]);
            if constexpr (Deferred) {
                a.add(top[x]);
                b.add(bottom[x]);
            }
        }
        if constexpr (Deferred) {
            coverage.add(y, a);
            coverage.add(opposite, b);
        }
    }
    if constexpr (Deferred) {
        if (size.height % 2) {
            const auto y = size.height / 2;
            Coverage::Row middle;
            for (auto pixel : pixels.subspan(static_cast<std::size_t>(y) * size.width, size.width))
                middle.add(pixel);
            coverage.add(y, middle);
        }
    }
    return coverage.result(size);
}

template<bool Deferred>
FramebufferCoverage rgba(std::span<std::uint32_t> pixels, std::span<const std::uint8_t> input,
    DisplayGeometry size, bool inverted)
{
    Coverage coverage;
    for (std::uint32_t y = 0; y < size.height; ++y) {
        const auto source_y = inverted ? y : size.height - 1U - y;
        Coverage::Row row;
        for (std::uint32_t x = 0; x < size.width; ++x) {
            const auto offset = (static_cast<std::size_t>(source_y) * size.width + x) * 4U;
            auto& pixel = pixels[static_cast<std::size_t>(y) * size.width + x];
            if constexpr (std::endian::native == std::endian::little) {
                std::uint32_t word;
                std::memcpy(&word, input.data() + offset, sizeof(word));
                pixel = (word & 0xff00ff00U) | ((word & 0xffU) << 16U) | ((word >> 16U) & 0xffU);
            } else {
                pixel = (std::uint32_t { input[offset + 3] } << 24U) |
                    (std::uint32_t { input[offset] } << 16U) |
                    (std::uint32_t { input[offset + 1] } << 8U) | input[offset + 2];
            }
            if constexpr (Deferred)
                row.add(pixel);
        }
        if constexpr (Deferred)
            coverage.add(y, row);
    }
    return coverage.result(size);
}
} // namespace ilemu::readback
