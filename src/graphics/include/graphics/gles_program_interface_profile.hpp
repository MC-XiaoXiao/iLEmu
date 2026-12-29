// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Classify compositor shader interfaces by their varying and uniform
// contracts.

#pragma once

#include "graphics/gles_abi.hpp"
#include "graphics/gles_filter_profile.hpp"

#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ilemu {

enum class GlesFragmentOperation : std::uint32_t {
    TextureEnvironment,
    ColorDodge,
    PlusLighter,
    LuminanceSourceOver,
    Screen,
    LinearLight,
    Darken,
    Overlay,
    ColorBurn,
    InverseLuminanceSourceOver,
    AdditiveSourceOver,
    ColorDodgeThenInverseLuminance,
};

// Conventional compositor shaders expose either a single color varying or
// indexed color varyings and fragment outputs. Select from shader declarations,
// independently of the process, device or firmware that supplied the program.
struct GlesProgramInterfaceProfile {
    struct Variable {
        std::string name;
        std::uint32_t type { };
        std::uint32_t size { 1U };
        std::uint32_t block_index { UINT32_MAX }, offset { UINT32_MAX },
            array_stride { UINT32_MAX }, matrix_stride { UINT32_MAX };
        bool row_major { };
    };
    struct UniformBlock {
        std::string name;
        std::uint32_t binding { }, data_size { };
        bool vertex { }, fragment { };
        std::vector<std::uint32_t> indices;
    };
    std::vector<UniformBlock> uniform_blocks;
    static std::vector<std::pair<std::string, std::int32_t>> fragment_outputs(
        std::string_view source);
    std::vector<Variable> uniform_declarations;
    bool requires_glsl_execution { };
    GlesFilterProfile filter;
    bool transparent_output { };
    bool opaque_texture_copy { };
    // Straight-line fragment output with the conventional highp projection.
    // Geometry and all raster tests still have to be checked at draw time.
    bool unconditional_color_write { };
    // Immutable texture-environment choices. Uniform values and attribute
    // bindings remain per-program draw state.
    enum class TextureExpression {
        Modulate, Replace, MixTextures, MixColor, Mask, InverseMask, Alpha,
        MixTexturesByVertexAlpha
    };
    TextureExpression texture_expression { };
    std::array<bool, gles_abi::texture_unit_count> sampled_textures { };
    std::array<bool, gles_abi::texture_unit_count> rectangle_textures { };
    bool framebuffer_fetch { };
    enum class MatrixOrder {
        None,
        VectorTimesMatrix,
        MatrixTimesVector,
    };

    struct MatrixTextureInput {
        std::string attribute;
        std::string sampler;
        std::string vertex_matrix;
        std::string fragment_matrix;
        std::string color_uniform;
        MatrixOrder vertex_matrix_order { MatrixOrder::None };
        MatrixOrder fragment_matrix_order { MatrixOrder::None };
        bool rectangle { };

        [[nodiscard]] bool valid() const
        {
            return !attribute.empty() && !sampler.empty();
        }
    };

    struct ProjectedTextureInput {
        std::string sampler;
        std::string varying;
        std::string transform_uniform;
        bool rectangle { };

        [[nodiscard]] bool valid() const
        {
            return !sampler.empty() && !varying.empty() &&
                   !transform_uniform.empty();
        }
    };

    std::string position_attribute { "vertex_position" };
    std::string_view color_attribute { "vertex_color" };
    std::string_view color_varying { "color" };
    std::string_view fragment_output { "gl_FragColor" };
    std::array<MatrixTextureInput, gles_abi::texture_unit_count>
        matrix_texture_inputs;
    std::array<ProjectedTextureInput, gles_abi::texture_unit_count>
        projected_texture_inputs;
    // Samplers whose sole use replicates sample alpha into all four channels.
    std::array<std::string, gles_abi::texture_unit_count> alpha_sample_samplers;
    GlesFragmentOperation fragment_operation {
        GlesFragmentOperation::TextureEnvironment
    };

    std::vector<Variable> vertex_outputs;
    [[nodiscard]] static GlesProgramInterfaceProfile from_sources(
        std::string_view vertex, std::string_view fragment);
};

} // namespace ilemu
