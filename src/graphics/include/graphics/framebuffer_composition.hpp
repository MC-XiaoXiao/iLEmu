// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "foundation/display_geometry.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ilemu {

struct FramebufferRectangle {
    float x { };
    float y { };
    float width { };
    float height { };

    bool operator==(const FramebufferRectangle&) const = default;
};

// Both buffers use premultiplied ARGB and contain their full geometry.
// An opaque full-size layer can transfer the source storage to the panel.
void blend_framebuffer_layer(std::vector<std::uint32_t>& pixels,
    DisplayGeometry geometry, std::vector<std::uint32_t>& source_pixels,
    DisplayGeometry source_geometry, const FramebufferRectangle& source,
    const FramebufferRectangle& destination);

// An empty destination starts with the given solid premultiplied ARGB background.
void blend_framebuffer_layer(std::vector<std::uint32_t>& pixels,
    DisplayGeometry geometry, std::vector<std::uint32_t>& source_pixels,
    DisplayGeometry source_geometry, const FramebufferRectangle& source,
    const FramebufferRectangle& destination, std::uint32_t background);

struct FramebufferCoverage {
    std::optional<bool> all_opaque;
    // Conservative half-open bounds on rows containing nonzero ARGB words.
    std::uint32_t first_nonzero_row {}, last_nonzero_row_exclusive {};
};

FramebufferCoverage framebuffer_coverage(std::span<const std::uint32_t> pixels,
    DisplayGeometry geometry);
bool framebuffer_opaque(std::span<const std::uint32_t> pixels);

void blend_framebuffer_layer(std::vector<std::uint32_t>& pixels,
    DisplayGeometry geometry, std::span<const std::uint32_t> source_pixels,
    DisplayGeometry source_geometry, const FramebufferRectangle& source,
    const FramebufferRectangle& destination, std::uint32_t background = 0,
    const FramebufferCoverage* coverage = nullptr);

} // namespace ilemu
