// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Rasterize guest GLES primitives and texture blends in software.

#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <vector>

#include "graphics/gles_abi.hpp"
#include "graphics/gles_program_interface_profile.hpp"

namespace ilemu {

class DisplayState;
class GlesResourceStore;
struct DisplayFrame;

struct GlesRasterVertex {
    std::array<float, 4> position { 0.0F, 0.0F, 0.0F, 1.0F };
    std::array<float, 4> color { 1.0F, 1.0F, 1.0F, 1.0F };
    std::array<std::array<float, 2>, gles_abi::texture_unit_count> texture { };
    std::array<std::array<float, 2>, gles_abi::texture_unit_count>
        projected_texture { };
};

struct GlesTextureEnvironment {
    std::uint32_t mode { gles_abi::modulate };
    std::array<float, 4> color { };
    std::uint32_t combine_rgb { gles_abi::modulate };
    std::uint32_t combine_alpha { gles_abi::modulate };
    std::array<std::uint32_t, 3> rgb_sources { gles_abi::texture_source,
        gles_abi::previous, gles_abi::constant };
    std::array<std::uint32_t, 3> alpha_sources { gles_abi::texture_source,
        gles_abi::previous, gles_abi::constant };
    std::array<std::uint32_t, 3> rgb_operands { gles_abi::source_color,
        gles_abi::source_color, gles_abi::source_alpha };
    std::array<std::uint32_t, 3> alpha_operands { gles_abi::source_alpha,
        gles_abi::source_alpha, gles_abi::source_alpha };
    float rgb_scale { 1.0F };
    float alpha_scale { 1.0F };
    float lod_bias { };
};

struct GlesRasterTextureUnit {
    std::uint32_t texture { };
    GlesTextureEnvironment environment;
    std::uint32_t base_format { gles_abi::rgba };
    bool enabled { };
    bool rectangle { };
    bool projected { };
    bool samples_render_target { };
    bool framebuffer_fetch { };
};

struct GlesRasterFilter {
    GlesFilterProfile::Operation operation {
        GlesFilterProfile::Operation::None
    };
    std::size_t texture_unit { };
    std::size_t tap_count { };
    // xy: texture-coordinate offset; z: weight; w: reserved.
    std::array<std::array<float, 4>, GlesFilterProfile::maximum_taps> taps { };
    std::array<std::array<float, 4>, 4> color_columns { };
};

struct GlesDepthClear {
    std::uint64_t generation { };
    float value { 1.0F };
    std::optional<std::array<std::int32_t, 4>> scissor;
};

struct GlesStencilClear {
    std::uint64_t generation { };
    std::uint32_t value { }, mask { };
    std::optional<std::array<std::int32_t, 4>> scissor;
};

// Software draws and framebuffer transfers share the attachment's storage.
// The guest gate drains all pending writers before a transfer or fork.
template<class T> struct GlesAttachmentPixels {
    std::vector<T> pixels;
    std::uint64_t generation { };

    using Clear = std::conditional_t<std::is_same_v<T, float>, GlesDepthClear,
        GlesStencilClear>;
    void prepare(std::uint32_t width, std::uint32_t height,
        const std::shared_ptr<const std::vector<Clear>>& clears);
};

struct GlesRasterDepth {
    std::shared_ptr<GlesAttachmentPixels<float>> storage;
    std::shared_ptr<const void> attachment;
    std::shared_ptr<const std::vector<GlesDepthClear>> clears;
    float range_near { };
    float range_far { 1.0F };
    bool test { };
    bool write { true };
    std::uint32_t function { 0x0201U };
};

struct GlesAlphaTest {
    std::uint32_t function { gles_abi::always };
    float reference { };
};

struct GlesFragmentState {
    std::array<float, 4> blend_color { };
    bool stencil_test { };
    std::shared_ptr<const void> stencil_identity;
    std::shared_ptr<GlesAttachmentPixels<std::uint8_t>> stencil_storage;
    std::shared_ptr<const std::vector<GlesStencilClear>> stencil_clears;
    std::uint64_t stencil_generation { };
    std::uint32_t stencil_clear { };
    std::uint32_t stencil_clear_mask { 0xffffffffU };
    std::optional<std::array<std::int32_t, 4>> stencil_clear_scissor;
    std::uint32_t stencil_writemask_front { 0xffffffffU };
    std::uint32_t stencil_writemask_back { 0xffffffffU };
    std::uint32_t stencil_func_front { gles_abi::always };
    std::uint32_t stencil_func_back { gles_abi::always };
    std::int32_t stencil_ref_front { };
    std::int32_t stencil_ref_back { };
    std::uint32_t stencil_value_mask_front { 0xffffffffU };
    std::uint32_t stencil_value_mask_back { 0xffffffffU };
    std::uint32_t stencil_fail_front { 0x1e00U }; // GL_KEEP
    std::uint32_t stencil_zfail_front { 0x1e00U };
    std::uint32_t stencil_zpass_front { 0x1e00U };
    std::uint32_t stencil_fail_back { 0x1e00U };
    std::uint32_t stencil_zfail_back { 0x1e00U };
    std::uint32_t stencil_zpass_back { 0x1e00U };
};

struct GlesRasterState : GlesFragmentState {
    GlesRasterFilter filter;
    GlesRasterDepth depth;
    // Separates per-context texture namespaces from a shared render target.
    std::uint64_t resource_owner { };
    std::int32_t viewport_x { };
    std::int32_t viewport_y { };
    std::uint32_t viewport_width { };
    std::uint32_t viewport_height { };
    const GlesResourceStore* resources { };
    std::array<GlesRasterTextureUnit, gles_abi::texture_unit_count>
        texture_units { };
    bool blend_enabled { };
    bool scissor_enabled { };
    std::array<std::int32_t, 4> scissor_box { };
    std::array<bool, 4> color_mask { true, true, true, true };
    std::optional<std::array<std::uint32_t, 2>> blend_alpha;
    float polygon_factor { };
    float polygon_units { };
    std::uint32_t blend_source { };
    std::uint32_t blend_destination { };
    std::uint32_t blend_equation_rgb { gles_abi::func_add };
    std::uint32_t blend_equation_alpha { gles_abi::func_add };
    std::uint32_t cull_mode { gles_abi::back };
    std::uint32_t front_face { gles_abi::counter_clockwise };
    float line_width { 1.0F };
    bool cull_enabled { };
    bool render_target_inverted_vertical { };
    // Local GLES framebuffer textures are consumed by the firmware as
    // premultiplied source-over images. Keep this target-local so imported
    // CoreSurface scanout layers retain their existing alpha semantics.
    bool render_target_premultiplied { };
    GlesFragmentOperation fragment_operation {
        GlesFragmentOperation::TextureEnvironment
    };
    std::size_t fragment_operation_texture_unit { };
    GlesAlphaTest alpha_test;
};

[[nodiscard]] std::uint32_t premultiply_argb(std::uint32_t pixel);

void clear_gles_frame(DisplayFrame& frame, std::uint32_t color,
    const std::array<bool, 4>& color_mask,
    const std::optional<std::array<std::int32_t, 4>>& scissor, bool inverted);

class GlesSoftwareRasterizer {
public:
    static bool draw(DisplayFrame& frame,
        std::span<const GlesRasterVertex> vertices, std::uint32_t mode,
        const GlesRasterState& state, std::span<float> depth_buffer = { },
        std::span<std::uint8_t> stencil_buffer = { });
    static bool draw(DisplayState& display,
        std::span<const GlesRasterVertex> vertices, std::uint32_t mode,
        const GlesRasterState& state);
};

} // namespace ilemu
