// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "graphics/camera_scanout.hpp"
#include "graphics/gles_program_renderer.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ilemu {

// QuartzCore may composite a bi-planar camera image directly into a panel
// drawable instead of submitting a separate video layer. Only recognize its
// untransformed, opaque, full-width quad. Partial redraws must match the
// existing projection. Filters and transitions use normal guest rendering.
inline std::shared_ptr<const CameraScanout> camera_quad(
    const DisplayFrame& frame, const GlesProgramDraw& draw, unsigned mode,
    const GlesRasterState& raster, const SurfaceStore& surfaces)
{
    constexpr std::array<std::uint16_t, 6> quad { 0, 1, 2, 2, 3, 0 };
    if (!frame.width || !frame.height || !draw.state || !draw.textures[0] ||
        !raster.resources || mode != gles_abi::triangles ||
        draw.vertex_count != 6 || draw.instance_count != 1 || draw.depth_test ||
        raster.stencil_test || raster.cull_enabled || raster.scissor_enabled ||
        !raster.render_target_inverted_vertical || raster.viewport_x ||
        raster.viewport_y || raster.viewport_width != frame.width ||
        raster.viewport_height != frame.height || !draw.color_outputs.empty() ||
        !std::ranges::all_of(raster.color_mask, [](bool b) { return b; }) ||
        !std::ranges::equal(draw.indices, quad) || !draw.indices_u32.empty())
        return { };
    const auto uniform = [&](std::string_view name,
                             std::span<const float> expected) {
        for (const auto& [location, u] : draw.state->uniforms) {
            if (u.name == name)
                return std::ranges::equal(u.values, expected,
                    [](float a, float b) { return std::abs(a - b) < 1e-6F; });
        }
        return false;
    };
    const std::array<float, 16> projection { 2.0F / float(frame.width), 0, 0, 0,
        0, 2.0F / float(frame.height), 0, 0, 0, 0, 0, 0, -1, -1, 0, 1 };
    constexpr std::array<float, 4> identity { 1, 1, 0, 0 };
    if (!uniform("vertex_matrix", projection) ||
        draw.state->vertex_source.find(
            "gl_Position = vertex_matrix * vertex_position;") ==
            std::string::npos)
        return { };
    const auto read = [&](unsigned location, std::span<float> values) {
        for (const auto& a : draw.attributes) {
            if (a.location != location)
                continue;
            const auto bytes = a.buffer.empty()
                                   ? std::span<const std::byte> { a.client }
                                   : a.buffer;
            if (a.type != gles_abi::float_type || a.size * 4 != values.size() ||
                a.stride != a.size * sizeof(float) || a.divisor ||
                bytes.size() < values.size_bytes())
                return false;
            std::memcpy(values.data(), bytes.data(), values.size_bytes());
            return std::ranges::all_of(
                values, [](float f) { return std::isfinite(f); });
        }
        return false;
    };
    std::array<float, 16> pos;
    std::array<float, 8> tex;
    if (!read(0, pos))
        return { };
    const auto left = pos[0], right = pos[4], top = pos[1], bottom = pos[9];
    const auto width = float(frame.width);
    if (pos != std::array<float, 16> { left, top, 0, 1, right, top, 0, 1, right,
                   bottom, 0, 1, left, bottom, 0, 1 } ||
        left < 0 || right > width || left >= right || top < 0 ||
        bottom > float(frame.height) || top >= bottom ||
        top != std::floor(top) || bottom != std::floor(bottom))
        return { };
    const auto previous =
        frame.host_surface ? frame.host_surface->camera_scanout() : nullptr;
    // QuartzCore also draws a textured thumbnail below the preview.
    if (previous && !previous->preview.lease.expired() &&
        top >= float(previous->destination.y) +
                   float(previous->destination.height))
        return previous;
    if (!draw.textures[1])
        return { };
    const auto plane =
        [&](unsigned unit) -> const GlesResourceStore::TextureLevel* {
        const auto* t = raster.resources->texture(draw.textures[unit]);
        if (!t || !t->levels.contains(0))
            return nullptr;
        return &t->levels.at(0);
    };
    const auto* y = plane(0);
    const auto* uv = plane(1);
    if (!y || !uv || !y->surface_id || uv->surface_id != y->surface_id ||
        y->width != uv->width * 2 || y->height != uv->height * 2 || !y->width ||
        !y->height)
        return { };
    const auto preview = surfaces.camera_preview(*y->surface_id);
    if (!preview || raster.blend_enabled ||
        draw.state->fragment_source.find("vec3(t0.r, t1.ba)") ==
            std::string::npos ||
        draw.state->fragment_source.find("ycbcr_matrix0") ==
            std::string::npos ||
        draw.state->uniforms.size() != 6)
        return { };
    // Video-range planes may use a half-pixel chroma siting offset.
    const std::array<float, 4> cosited { 1, 1, 0.5F / float(y->width), 0 };
    if (!uniform("texmat0", identity) ||
        (!uniform("chroma_matrix0", identity) &&
            !uniform("chroma_matrix0", cosited)) ||
        !read(3, tex) ||
        tex != std::array<float, 8> { tex[0], tex[1], tex[2], tex[1], tex[2],
                   tex[5], tex[0], tex[5] } ||
        tex[1] < -1e-5F || tex[5] > 1.00001F || tex[1] >= tex[5])
        return { };
    if (left != 0 || right != width || bottom - top < float(frame.height) / 2) {
        // Damage-only redraws retain the old projection. Require both corners
        // to sample the exact same camera mapping before reusing that panel.
        if (!previous || previous->width != y->width ||
            previous->height != y->height ||
            previous->preview.lease.owner_before(preview->lease) ||
            preview->lease.owner_before(previous->preview.lease))
            return { };
        const auto& dst = previous->destination;
        const auto& src = previous->source;
        const auto match = [&](float x, float v, float u, float t) {
            const double row = (v - double(dst.y)) / dst.height;
            return row >= 0 && row <= 1 && std::abs(x - width * u) < 0.02 &&
                   std::abs(t * double(y->height) -
                            (src.y + row * src.height)) < 0.55;
        };
        if (!match(left, top, tex[0], tex[1]) ||
            !match(right, bottom, tex[2], tex[5]))
            return { };
        auto camera = std::make_shared<CameraScanout>(*previous);
        camera->preview = *preview;
        std::erase_if(camera->controls, [&](const auto& rect) {
            return double(rect.x) >= left - 1 && double(rect.y) >= top - 1 &&
                   double(rect.x) + rect.width <= right + 1 &&
                   double(rect.y) + rect.height <= bottom + 1;
        });
        return camera;
    }
    if (std::abs(tex[0]) > 1e-5F || std::abs(tex[2] - 1) > 1e-5F)
        return { };
    const auto first = std::lround(tex[1] * float(y->height));
    const auto end = std::lround(tex[5] * float(y->height));
    if (end <= first)
        return { };
    auto camera = std::make_shared<CameraScanout>();
    camera->preview = *preview;
    camera->width = y->width;
    camera->height = y->height;
    camera->source = { 0, std::int32_t(first), y->width,
        unsigned(end - first) };
    camera->destination = { 0, std::int32_t(top), frame.width,
        unsigned(bottom - top) };
    return camera;
}

} // namespace ilemu
