// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "graphics/gles_rasterizer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <span>

namespace ilemu {

// A framebuffer fetch reads exactly the sample being written. Triangles with
// disjoint coverage can use the same pre-draw image. Recognize the compositor's
// two-triangle rectangles and nine-slice grids, with bounded work on arbitrary
// input. Anything else keeps the per-primitive ordering.
inline std::size_t fetch_batch_vertices(std::span<const GlesRasterVertex> vertices)
{
    struct Rect {
        float left, bottom, right, top;
    };
    std::array<Rect, 16> rects;
    std::size_t count = 0;
    while (vertices.size() >= 6 && count < rects.size()) {
        const auto& a = vertices[0].position;
        const auto& b = vertices[1].position;
        const auto& c = vertices[2].position;
        const auto& d = vertices[4].position;
        // Exact shared diagonal and axis-aligned sides. With no clipping or
        // perspective, Vulkan's edge rule assigns each shared sample once.
        if (a != vertices[5].position || c != vertices[3].position ||
            a[1] != b[1] || b[0] != c[0] || c[1] != d[1] || d[0] != a[0] ||
            a[0] == c[0] || a[1] == c[1] ||
            !std::ranges::all_of(vertices.first(6), [](const auto& v) {
                const auto& p = v.position;
                return p[3] == 1 && p[2] == 0 && std::abs(p[0]) <= 1 &&
                       std::abs(p[1]) <= 1;
            }))
            break;
        const Rect next { std::min(a[0], c[0]), std::min(a[1], c[1]),
            std::max(a[0], c[0]), std::max(a[1], c[1]) };
        if (std::ranges::any_of(std::span(rects).first(count), [&](const Rect& r) {
                return r.left < next.right && next.left < r.right &&
                       r.bottom < next.top && next.bottom < r.top;
            }))
            break;
        rects[count++] = next;
        vertices = vertices.subspan(6);
    }
    return count ? count * 6 : std::min<std::size_t>(3, vertices.size());
}

} // namespace ilemu
