// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Implement guest GLES shader, program, uniform and attribute call
// adapters.

#include "kernel/opengles_hle.hpp"

#include "foundation/address_space.hpp"
#include "foundation/output.hpp"
#include "foundation/userland_hle.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ilemu {
namespace {

    constexpr std::string_view opengles_image {
        "/OpenGLES.framework/OpenGLES"
    };

    std::optional<std::vector<float>> read_floats(
        UserlandHleCall& call, std::uint32_t address, std::size_t count)
    {
        if (address == 0U ||
            count > GlesProgramState::maximum_uniform_components ||
            count > ((std::uint64_t { 1 } << 32U) - address) / 4U)
            return std::nullopt;
        std::vector<float> values(count);
        if constexpr (std::endian::native == std::endian::little) {
            if (!call.memory().copy_out(address, std::as_writable_bytes(std::span { values })))
                return std::nullopt;
            return values;
        }
        for (std::size_t index = 0; index < count; ++index) {
            const auto word = call.memory().read32(
                address + static_cast<std::uint32_t>(index * 4U));
            if (!word)
                return std::nullopt;
            values[index] = std::bit_cast<float>(*word);
        }
        return values;
    }

    void set_previous_times_texture_alpha(
        GlesTextureEnvironment& environment, bool inverted)
    {
        environment.mode = gles_abi::combine;
        environment.combine_rgb = gles_abi::modulate;
        environment.combine_alpha = gles_abi::modulate;
        environment.rgb_sources[0] = gles_abi::previous;
        environment.rgb_sources[1] = gles_abi::texture_source;
        environment.rgb_operands[0] = gles_abi::source_color;
        environment.rgb_operands[1] = inverted
                                          ? gles_abi::one_minus_source_alpha
                                          : gles_abi::source_alpha;
        environment.alpha_sources[0] = gles_abi::previous;
        environment.alpha_sources[1] = gles_abi::texture_source;
        environment.alpha_operands[0] = gles_abi::source_alpha;
        environment.alpha_operands[1] = inverted
                                            ? gles_abi::one_minus_source_alpha
                                            : gles_abi::source_alpha;
    }

    void set_interpolation(GlesTextureEnvironment& environment,
        bool previous_is_first, std::uint32_t factor_source, float factor = 0.0F)
    {
        environment.mode = gles_abi::combine;
        environment.combine_rgb = gles_abi::interpolate;
        environment.combine_alpha = gles_abi::interpolate;
        environment.color = { factor, factor, factor, factor };
        environment.rgb_sources[0] =
            previous_is_first ? gles_abi::previous : gles_abi::texture_source;
        environment.rgb_sources[1] =
            previous_is_first ? gles_abi::texture_source : gles_abi::previous;
        environment.rgb_sources[2] = factor_source;
        environment.alpha_sources = environment.rgb_sources;
    }

    float scalar_uniform(const GlesProgramState& programs,
        std::uint32_t program, std::string_view name, float fallback)
    {
        const auto* uniform = programs.uniform(program, name);
        return uniform != nullptr && uniform->values.size() != 0U
                   ? uniform->values[0]
                   : fallback;
    }

} // namespace

bool OpenGlesHle::can_rasterize_simple_program(const ContextState& context,
    const GlesProgramState::Program& program) const
{
    const auto& profile = program.interface_profile;
    if (context.client_api != 2 || context.bound_samplers[0] ||
        context.bound_samplers[1] || !program.uniform_blocks.empty() ||
        !program.feedback_varyings.empty() || profile.requires_glsl_execution ||
        profile.position_attribute != "vertex_position" || !program.linked ||
        !program.draw_attributes.position)
        return false;

    // programmable_draw_state needs an enabled position and, for fetch,
    // a spare texture unit after resolving projected inputs. Avoid building
    // all the texture environments twice on ordinary draws.
    const auto& arrays = context.vertex_arrays().generic_arrays;
    const auto position = arrays.find(*program.draw_attributes.position);
    return position != arrays.end() && position->second.enabled &&
           (!profile.framebuffer_fetch || programmable_draw_state(context).has_value());
}

bool OpenGlesHle::can_copy_opaque_texture(const ContextState& context,
    const GlesProgramState::Program& program) const
{
    return program.interface_profile.opaque_texture_copy &&
           has_simple_texture_inputs(context, program);
}

bool OpenGlesHle::can_composite_texture(const ContextState& context,
    const GlesProgramState::Program& program) const
{
    if (program.interface_profile.fragment_operation !=
            GlesFragmentOperation::ColorDodgeThenInverseLuminance ||
        !has_simple_texture_inputs(context, program))
        return false;
    for (const auto* name : { "color_dodge", "color_lighten" }) {
        const auto* tint = programs_.uniform(context.current_program, name);
        if (!tint || tint->values.size() != 4U)
            return false;
    }
    return true;
}

bool OpenGlesHle::has_simple_texture_inputs(const ContextState& context,
    const GlesProgramState::Program& program) const
{
    if (context.client_api != 2 ||
        context.bound_samplers[0] || !program.uniform_blocks.empty() ||
        !program.feedback_varyings.empty() || program.attributes.size() != 2)
        return false;
    // Adreno also reflects uniforms feeding unused vertex outputs. Validate
    // the inputs consumed by this expression instead of the total count.
    const auto* matrix = program.uniform_at(program.draw_uniforms.vertex_matrix);
    const auto* transform = program.uniform_at(program.draw_uniforms.transforms[0]);
    if (!matrix || matrix->values.size() != 16 || !transform ||
        transform->values.size() != 4)
        return false;
    const auto* sampler = program.uniform_at(program.draw_uniforms.texture0);
    if (!sampler || sampler->type != 0x8b5eU || sampler->integers.size() != 1 ||
        sampler->integers.front() != 0)
        return false;
    const auto& arrays = context.vertex_arrays().generic_arrays;
    const auto enabled = [&](const auto& location) {
        if (!location)
            return false;
        const auto it = arrays.find(*location);
        return it != arrays.end() && it->second.enabled && !it->second.divisor &&
               !it->second.integer;
    };
    return enabled(program.draw_attributes.position) &&
           enabled(program.draw_attributes.textures[0]);
}

std::optional<OpenGlesHle::ProgrammableDrawState>
OpenGlesHle::programmable_draw_state(const ContextState& context) const
{
    if (context.current_program == 0U)
        return std::nullopt;
    const auto* program = programs_.program(context.current_program);
    if (program == nullptr || !program->linked)
        return std::nullopt;

    ProgrammableDrawState result;
    const auto array_for = [&](std::optional<std::uint32_t> location)
        -> const ContextState::ArrayPointer* {
        if (!location)
            return nullptr;
        const auto& arrays = context.vertex_arrays().generic_arrays;
        const auto array = arrays.find(*location);
        return array == arrays.end() ? nullptr : &array->second;
    };
    const auto& attributes = program->draw_attributes;
    const auto* position = array_for(attributes.position);
    if (position == nullptr || !position->enabled)
        return std::nullopt;
    result.position_array = *position;
    if (const auto color_location = attributes.color;
        color_location &&
        *color_location < context.current_generic_attributes.size()) {
        result.current_color =
            context.current_generic_attributes[*color_location];
        const auto& arrays = context.vertex_arrays().generic_arrays;
        const auto color = arrays.find(*color_location);
        if (color != arrays.end())
            result.color_array = color->second;
    }
    const auto& uniforms = program->draw_uniforms;
    for (std::size_t unit = 0; unit < result.texture_arrays.size(); ++unit) {
        if (const auto* texture = array_for(attributes.textures[unit])) {
            result.texture_arrays[unit] = *texture;
        }
        if (const auto* transform = program->uniform_at(uniforms.transforms[unit]);
            transform != nullptr && transform->values.size() >= 4U) {
            result.texture_transforms[unit] = { transform->values[0],
                transform->values[1], transform->values[2],
                transform->values[3] };
        } else if (const auto* scale =
                       program->uniform_at(uniforms.scales[unit]);
            scale != nullptr && scale->values.size() >= 2U) {
            result.texture_transforms[unit][0] = scale->values[0];
            result.texture_transforms[unit][1] = scale->values[1];
        }
    }
    if (const auto* matrix = program->uniform_at(uniforms.vertex_matrix);
        matrix != nullptr && matrix->values.size() == 16U) {
        std::array<float, 16> values;
        std::copy_n(matrix->values.begin(), values.size(), values.begin());
        result.vertex_matrix = GlesMatrix { values };
    }

    if (program->native_execution && can_composite_texture(context, *program)) {
        // The two tints belong to different stages of a single framebuffer
        // fetch. Preserve both in the corresponding texture environment
        // constants, without quantizing the intermediate color to RGBA8.
        result.color_array.enabled = false;
        result.sampled_textures[0] = result.sampled_textures[1] = true;
        result.texture_environments[0].mode = gles_abi::replace;
        const auto tint = [&](std::size_t unit, const char* name) {
            const auto* value = programs_.uniform(context.current_program, name);
            std::copy_n(value->values.begin(), 4U,
                result.texture_environments[unit].color.begin());
        };
        tint(0, "color_dodge");
        tint(1, "color_lighten");
        result.fragment_operation = program->interface_profile.fragment_operation;
        result.fragment_operation_texture_unit = 1;
        result.framebuffer_fetch = true;
        return result;
    }
    if (program->native_execution && can_copy_opaque_texture(context, *program)) {
        // RGB REPLACE preserves the incoming alpha. The fragment explicitly
        // writes one, independent of both texture alpha and vertex color.
        result.color_array.enabled = false;
        result.current_color[3] = 1.0F;
        result.sampled_textures[0] = true;
        result.texture_environments[0].mode = gles_abi::replace;
        return result;
    }
    const auto& profile = program->interface_profile;
    result.sampled_textures = profile.sampled_textures;
    result.rectangle_textures = profile.rectangle_textures;
    auto& unit0 = result.texture_environments[0];
    auto& unit1 = result.texture_environments[1];
    using Expression = GlesProgramInterfaceProfile::TextureExpression;
    switch (profile.texture_expression) {
    case Expression::MixTexturesByVertexAlpha:
        // mix(s1, s0, color.a) uses the original interpolated vertex alpha
        // even after the first texture has replaced the primary color.
        unit0.mode = gles_abi::replace;
        set_interpolation(unit1, true, gles_abi::primary_color);
        break;
    case Expression::MixTextures:
        unit0.mode = gles_abi::replace;
        set_interpolation(unit1, true, gles_abi::constant,
            scalar_uniform(programs_, context.current_program, "function_arg", 0.0F));
        break;
    case Expression::MixColor:
        set_interpolation(unit0, false, gles_abi::constant,
            scalar_uniform(programs_, context.current_program, "function_arg", 0.0F));
        break;
    case Expression::InverseMask:
    case Expression::Mask:
        set_previous_times_texture_alpha(unit1,
            profile.texture_expression == Expression::InverseMask);
        break;
    case Expression::Alpha:
        set_previous_times_texture_alpha(unit0, false);
        break;
    case Expression::Replace:
        unit0.mode = gles_abi::replace;
        break;
    case Expression::Modulate:
        break;
    }

    for (std::size_t index = 0; index < attributes.matrix_textures.size();
        ++index) {
        const auto& input =
            program->interface_profile.matrix_texture_inputs[index];
        if (!input.valid())
            continue;
        const auto* sampler =
            programs_.uniform(context.current_program, input.sampler);
        const auto sampled_unit = sampler && !sampler->integers.empty()
                                      ? sampler->integers.front()
                                      : 0;
        if (sampled_unit < 0 || static_cast<std::size_t>(sampled_unit) >=
                                    result.sampled_textures.size()) {
            continue;
        }
        const auto unit = static_cast<std::size_t>(sampled_unit);
        const auto* texture_array =
            array_for(attributes.matrix_textures[index]);
        if (texture_array != nullptr)
            result.texture_arrays[unit] = *texture_array;
        result.sampled_textures[unit] = true;
        result.rectangle_textures[unit] = input.rectangle;

        const auto assign_matrix =
            [&](std::size_t stage, std::string_view name,
                GlesProgramInterfaceProfile::MatrixOrder order) {
                const auto* matrix =
                    programs_.uniform(context.current_program, name);
                if (matrix == nullptr || matrix->values.size() != 9U ||
                    order == GlesProgramInterfaceProfile::MatrixOrder::None) {
                    return;
                }
                std::copy_n(matrix->values.begin(), 9U,
                    result.texture_matrices[unit][stage].values.begin());
                result.texture_matrices[unit][stage].order = order;
            };
        assign_matrix(0U, input.vertex_matrix, input.vertex_matrix_order);
        assign_matrix(1U, input.fragment_matrix, input.fragment_matrix_order);

        const auto* color_uniform =
            programs_.uniform(context.current_program, input.color_uniform);
        if (color_uniform != nullptr && color_uniform->values.size() >= 4U) {
            auto& environment = result.texture_environments[unit];
            environment.mode = gles_abi::combine;
            environment.combine_rgb = gles_abi::modulate;
            environment.combine_alpha = gles_abi::modulate;
            environment.color = { color_uniform->values[0],
                color_uniform->values[1], color_uniform->values[2],
                color_uniform->values[3] };
            environment.rgb_sources[0] = gles_abi::texture_source;
            environment.rgb_sources[1] = gles_abi::constant;
            environment.alpha_sources[0] = gles_abi::texture_source;
            environment.alpha_sources[1] = gles_abi::constant;
        }
    }
    for (const auto& input :
        program->interface_profile.projected_texture_inputs) {
        if (!input.valid())
            continue;
        const auto* sampler =
            programs_.uniform(context.current_program, input.sampler);
        const auto sampled_unit = sampler && !sampler->integers.empty()
                                      ? sampler->integers.front()
                                      : 0;
        if (sampled_unit < 0 || static_cast<std::size_t>(sampled_unit) >=
                                    result.sampled_textures.size()) {
            continue;
        }
        const auto unit = static_cast<std::size_t>(sampled_unit);
        const auto* transform =
            programs_.uniform(context.current_program, input.transform_uniform);
        if (transform == nullptr || transform->values.size() < 4U)
            continue;
        result.sampled_textures[unit] = true;
        result.rectangle_textures[unit] = input.rectangle;
        result.projected_textures[unit] = true;
        result.projection_transforms[unit] = { transform->values[0],
            transform->values[1], transform->values[2], transform->values[3] };
        if (program->interface_profile.fragment_operation !=
            GlesFragmentOperation::TextureEnvironment) {
            result.fragment_operation =
                program->interface_profile.fragment_operation;
            result.fragment_operation_texture_unit = unit;
        }
    }
    for (const auto& name : program->interface_profile.alpha_sample_samplers) {
        if (name.empty())
            continue;
        const auto* sampler = programs_.uniform(context.current_program, name);
        const auto unit = sampler && !sampler->integers.empty()
                              ? sampler->integers.front()
                              : 0;
        if (unit < 0 || static_cast<std::size_t>(unit) >=
                            result.texture_environments.size())
            continue;
        auto& environment =
            result.texture_environments[static_cast<std::size_t>(unit)];
        if (environment.mode == gles_abi::modulate) {
            set_previous_times_texture_alpha(environment, false);
        } else if (environment.mode == gles_abi::replace) {
            environment.mode = gles_abi::combine;
            environment.combine_rgb = gles_abi::replace;
            environment.combine_alpha = gles_abi::replace;
            environment.rgb_sources[0] = gles_abi::texture_source;
            environment.alpha_sources[0] = gles_abi::texture_source;
            environment.rgb_operands[0] = gles_abi::source_alpha;
            environment.alpha_operands[0] = gles_abi::source_alpha;
        } else if (environment.mode == gles_abi::combine) {
            for (std::size_t operand = 0;
                operand < environment.rgb_sources.size(); ++operand) {
                if (environment.rgb_sources[operand] !=
                    gles_abi::texture_source)
                    continue;
                if (environment.rgb_operands[operand] == gles_abi::source_color)
                    environment.rgb_operands[operand] = gles_abi::source_alpha;
                else if (environment.rgb_operands[operand] ==
                         gles_abi::one_minus_source_color)
                    environment.rgb_operands[operand] =
                        gles_abi::one_minus_source_alpha;
            }
        }
    }
    if (program->interface_profile.framebuffer_fetch) {
        const auto free_unit = std::find(result.sampled_textures.begin(),
            result.sampled_textures.end(), false);
        if (free_unit == result.sampled_textures.end())
            return std::nullopt;
        result.fragment_operation_texture_unit = static_cast<std::size_t>(
            std::distance(result.sampled_textures.begin(), free_unit));
        result.fragment_operation =
            program->interface_profile.fragment_operation;
        result.framebuffer_fetch = true;
        *free_unit = true;
    }
    if (program->interface_profile.transparent_output) {
        result.current_color = { 0.0F, 0.0F, 0.0F, 0.0F };
        result.color_array.enabled = false;
        result.sampled_textures.fill(false);
        result.fragment_operation = GlesFragmentOperation::TextureEnvironment;
        return result;
    }
    const auto& filter = program->interface_profile.filter;
    if (filter.operation != GlesFilterProfile::Operation::None) {
        const auto* sampler =
            programs_.uniform(context.current_program, filter.sampler);
        const auto unit_index = sampler && !sampler->integers.empty()
                                    ? sampler->integers.front()
                                    : 0;
        if (unit_index >= 0 && static_cast<std::size_t>(unit_index) <
                                   result.sampled_textures.size()) {
            const auto unit = static_cast<std::size_t>(unit_index);
            result.filter.operation = filter.operation;
            result.filter.texture_unit = unit;
            result.sampled_textures[unit] = true;
            if (filter.operation ==
                GlesFilterProfile::Operation::WeightedSamples) {
                if (const auto* array = array_for(attributes.filter_coordinate))
                    result.texture_arrays[unit] = *array;
                const auto* transform = programs_.uniform(
                    context.current_program, filter.coordinate_transform);
                if (transform && transform->values.size() >= 4U)
                    std::copy_n(transform->values.begin(), 4U,
                        result.texture_transforms[unit].begin());
                const auto* offsets =
                    programs_.uniform(context.current_program, filter.offsets);
                const auto* weights =
                    programs_.uniform(context.current_program, filter.weights);
                for (const auto& tap : filter.taps) {
                    auto& resolved =
                        result.filter.taps[result.filter.tap_count++];
                    if (offsets &&
                        tap.offset_index * 2U + 1U < offsets->values.size()) {
                        resolved[0] = tap.offset_sign *
                                      offsets->values[tap.offset_index * 2U] *
                                      result.texture_transforms[unit][0];
                        resolved[1] =
                            tap.offset_sign *
                            offsets->values[tap.offset_index * 2U + 1U] *
                            result.texture_transforms[unit][1];
                    }
                    if (weights && tap.weight_index < weights->values.size())
                        resolved[2] = weights->values[tap.weight_index];
                }
            } else if (filter.operation ==
                       GlesFilterProfile::Operation::ColorMatrix) {
                const auto* matrix = programs_.uniform(
                    context.current_program, filter.color_matrix);
                if (matrix && matrix->values.size() >= 12U) {
                    for (std::size_t column = 0; column < 4U; ++column)
                        std::copy_n(matrix->values.data() + column * 3U, 3U,
                            result.filter.color_columns[column].begin());
                }
                result.filter.color_columns[3][3] = 1.0F;
            }
        }
    }
    return result;
}

void OpenGlesHle::set_depth_func(const StateCall& call)
{
    auto* context = call.context;
    const auto function = call.argument(0);
    if (!context)
        set_gl_error(call.processor, gles_abi::invalid_operation);
    else if (function < 0x0200U || function > 0x0207U)
        set_gl_error(call.processor, gles_abi::invalid_enum);
    else
        context->depth_function = function;
}

void OpenGlesHle::set_use_program(const StateCall& call)
{
    auto* context = call.context;
    const auto name = call.argument(0);
    const auto* program = programs_.program(name);
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
    } else if (context->feedback().capturing() ||
               (name != 0U && (program == nullptr || !program->linked))) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
    } else if (context->current_program != name) {
        // A queue drain can run without a live call. Defer host erases
        // until the next graphics call owns the renderer gate.
        if (!call.live)
            return change_program_binding(
                context->current_program, name, retired_guest_programs_);
        std::vector<std::uint32_t> retired;
        change_program_binding(context->current_program, name, retired);
        sync_guest_frontend(call.live->memory());
        erase_host_programs(*call.live, std::move(retired));
    }
}

void OpenGlesHle::set_attribute_pointer(const StateCall& call)
{
    auto* context = call.context;
    const auto index = call.argument(0);
    const auto size = static_cast<std::int32_t>(call.argument(1));
    const auto type = call.argument(2);
    const auto normalized = call.argument(3) != 0U;
    const auto stride = static_cast<std::int32_t>(call.argument(4));
    const bool packed =
        type == gles_abi::int_2101010 || type == gles_abi::unsigned_int_2101010;
    const auto valid_type =
        packed || type == gles_abi::int_type ||
        type == gles_abi::unsigned_int || type == gles_abi::half_float ||
        type == gles_abi::byte || type == gles_abi::unsigned_byte ||
        type == gles_abi::short_type || type == gles_abi::unsigned_short ||
        type == gles_abi::fixed || type == gles_abi::float_type;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
    } else if (index >= gles_abi::maximum_vertex_attributes || size < 1 ||
               size > 4 || stride < 0 || !valid_type) {
        set_gl_error(call.processor,
            !valid_type ? gles_abi::invalid_enum : gles_abi::invalid_value);
    } else if (packed && size != 4) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
    } else if (context->bound_vertex_array != 0 &&
               context->bound_array_buffer == 0 && call.argument(5) != 0) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
    } else {
        auto& array = context->vertex_arrays().generic_arrays[index];
        const auto enabled = array.enabled;
        array = ContextState::ArrayPointer { static_cast<std::uint32_t>(size),
            type, static_cast<std::uint32_t>(stride), call.argument(5),
            context->bound_array_buffer, normalized, enabled, false,
            array.divisor };
    }
}

void OpenGlesHle::set_attribute_enabled(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
    } else if (call.argument(0) >= gles_abi::maximum_vertex_attributes) {
        set_gl_error(call.processor, gles_abi::invalid_value);
    } else {
        auto& array = context->vertex_arrays().generic_arrays[call.argument(0)];
        array.enabled = call.symbol == "_glEnableVertexAttribArray";
        // ES3 enables must preserve the format set by VertexAttribIPointer.
        if (context->client_api < 3U)
            array.integer = false;
    }
}

void OpenGlesHle::set_current_attribute(const StateCall& call)
{
    const bool vector = call.symbol.ends_with("fv");
    const auto components = static_cast<std::size_t>(
        call.symbol[std::string_view { "_glVertexAttrib" }.size()] - '0');
    auto* context = call.context;
    const auto index = call.argument(0);
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    if (index >= gles_abi::maximum_vertex_attributes) {
        set_gl_error(call.processor, gles_abi::invalid_value);
        return;
    }
    std::array<float, 4> value { 0.0F, 0.0F, 0.0F, 1.0F };
    if (vector) {
        const auto source = read_floats(*call.live, call.argument(1), components);
        if (!source) {
            set_gl_error(call.processor, gles_abi::invalid_operation);
            return;
        }
        std::copy(source->begin(), source->end(), value.begin());
    } else {
        for (std::size_t component = 0; component < components;
            ++component) {
            value[component] =
                std::bit_cast<float>(call.argument(component + 1U));
        }
    }
    context->current_integers[index] = { };
    context->current_generic_attributes[index] = value;
}

void OpenGlesHle::set_uniform_scalar(const StateCall& call)
{
    using Scalar = GlesProgramState::Scalar;
    const auto scalar =
        call.symbol.ends_with("i") ? Scalar::Int : Scalar::Float;
    set_uniform(call, call.context ? call.context->uniform_program() : 0U, 0,
        scalar, 1, static_cast<std::uint32_t>(call.symbol[call.symbol.size() - 2] - '0'),
        false);
}

void OpenGlesHle::set_uniform_data(const StateCall& call)
{
    const bool matrix = call.symbol.starts_with("_glUniformMatrix");
    const auto width =
        static_cast<std::uint32_t>(call.symbol[call.symbol.size() - 3] - '0');
    set_uniform(call, call.context ? call.context->uniform_program() : 0U, 0,
        call.symbol.ends_with("iv") ? GlesProgramState::Scalar::Int : GlesProgramState::Scalar::Float,
        matrix ? width : 1U, width, true);
}

void OpenGlesHle::register_programmable_gles(UserlandHleRegistry& registry)
{
    const auto add = [&](std::string symbol,
                         UserlandHleRegistry::Handler handler) {
        registry.register_function(std::string { opengles_image },
            std::move(symbol), std::move(handler));
    };

    add("_glCreateShader", [this](UserlandHleCall& call) {
        const auto type = call.argument(0);
        if (type != gles_abi::vertex_shader &&
            type != gles_abi::fragment_shader) {
            set_gl_error(call, gles_abi::invalid_enum);
            call.set_return(0U);
            return;
        }
        call.set_return(programs_.create_shader(type));
    });
    add("_glShaderSource", [this](UserlandHleCall& call) {
        auto* shader = programs_.shader(call.argument(0));
        const auto count = static_cast<std::int32_t>(call.argument(1));
        const auto strings = call.argument(2);
        const auto lengths = call.argument(3);
        if (shader == nullptr) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        if (count < 0 ||
            static_cast<std::size_t>(count) > gles_abi::maximum_shader_strings ||
            (count != 0 && strings == 0U)) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        std::string source;
        for (std::int32_t index = 0; index < count; ++index) {
            const auto address = call.memory().read32(
                strings + static_cast<std::uint32_t>(index) * 4U);
            if (!address || *address == 0U) {
                set_gl_error(call, gles_abi::invalid_value);
                return;
            }
            std::optional<std::string> part;
            if (lengths != 0U) {
                const auto raw_length = call.memory().read32(
                    lengths + static_cast<std::uint32_t>(index) * 4U);
                if (!raw_length) {
                    set_gl_error(call, gles_abi::invalid_value);
                    return;
                }
                const auto length = static_cast<std::int32_t>(*raw_length);
                if (length >= 0) {
                    if (static_cast<std::size_t>(length) >
                        gles_abi::maximum_shader_source_bytes) {
                        set_gl_error(call, gles_abi::invalid_value);
                        return;
                    }
                    const auto bytes = call.memory().read_bytes(
                        *address, static_cast<std::size_t>(length));
                    if (bytes) {
                        part = std::string { reinterpret_cast<const char*>(
                                                 bytes->data()),
                            bytes->size() };
                    }
                }
            }
            if (!part) {
                part = call.memory().read_c_string(
                    *address, gles_abi::maximum_shader_source_bytes);
            }
            if (!part || source.size() > gles_abi::maximum_shader_source_bytes -
                                             part->size()) {
                set_gl_error(call, gles_abi::invalid_value);
                return;
            }
            source += *part;
        }
        shader->source = std::move(source);
        shader->compiled = false;
    });
    registry.register_state_function(std::string { opengles_image },
        "_glDepthFunc", setter(&OpenGlesHle::set_depth_func),
        UserlandHleRegistry::StateAbi::ContextFirst);
    add("_glClearDepthf", [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (!context)
            set_gl_error(call, gles_abi::invalid_operation);
        else
            context->depth_clear =
                std::clamp(std::bit_cast<float>(call.argument(0)), 0.0F, 1.0F);
    });
    add("_glCompileShader", [this](UserlandHleCall& call) {
        auto* shader = programs_.shader(call.argument(0));
        if (shader == nullptr) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        shader->compile();
    });
    add("_glIsShader", [this](UserlandHleCall& call) {
        call.set_return(current_context(call) &&
                        programs_.is_shader(call.argument(0)));
    });
    add("_glIsProgram", [this](UserlandHleCall& call) {
        call.set_return(current_context(call) &&
                        programs_.is_program(call.argument(0)));
    });
    add("_glDeleteShader", [this](UserlandHleCall& call) {
        if (call.argument(0) != 0U &&
            !programs_.is_shader(call.argument(0))) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        programs_.delete_shader(call.argument(0));
    });
    add("_glCreateProgram", [this](UserlandHleCall& call) {
        call.set_return(programs_.create_program());
    });
    add("_glAttachShader", [this](UserlandHleCall& call) {
        const auto program = call.argument(0), shader = call.argument(1);
        if (!programs_.is_program(program) || !programs_.is_shader(shader))
            return set_gl_error(call,
                programs_.is_shader(program) || programs_.is_program(shader)
                    ? gles_abi::invalid_operation
                    : gles_abi::invalid_value);
        if (!programs_.attach_shader(program, shader))
            set_gl_error(call, gles_abi::invalid_operation);
        else
            sync_guest_frontend(call.memory());
    });
    add("_glBindAttribLocation", [this](UserlandHleCall& call) {
        const auto name = call.string_argument(2, 256U);
        if (!name || call.argument(1) >= gles_abi::maximum_vertex_attributes ||
            !programs_.bind_attribute(
                call.argument(0), call.argument(1), *name)) {
            set_gl_error(call, gles_abi::invalid_value);
        }
    });
    add("_glLinkProgram",
        [this](UserlandHleCall& call) { link_program(call); });
    registry.register_state_function(std::string { opengles_image },
        "_glUseProgram", setter(&OpenGlesHle::set_use_program),
        UserlandHleRegistry::StateAbi::ContextFirst);
    add("_glDeleteProgram",
        [this](UserlandHleCall& call) { delete_program(call); });
    add("_glGetUniformLocation", [this](UserlandHleCall& call) {
        const auto* program = programs_.program(call.argument(0));
        if (!program || !program->linked) {
            set_gl_error(call, program || programs_.is_shader(call.argument(0))
                                   ? gles_abi::invalid_operation
                                   : gles_abi::invalid_value);
            call.set_return(UINT32_MAX);
            return;
        }
        const auto name = call.string_argument(1, 256U);
        if (!name) {
            set_gl_error(call, gles_abi::invalid_value);
            call.set_return(std::numeric_limits<std::uint32_t>::max());
            return;
        }
        call.set_return(static_cast<std::uint32_t>(
            programs_.uniform_location(call.argument(0), *name)));
    });
    add("_glGetAttribLocation", [this](UserlandHleCall& call) {
        const auto name = call.string_argument(1, 256U);
        const auto location =
            name ? programs_.attribute(call.argument(0), *name) : std::nullopt;
        call.set_return(
            location ? *location : std::numeric_limits<std::uint32_t>::max());
    });
    registry.register_state_function(std::string { opengles_image },
        "_glVertexAttribPointer", setter(&OpenGlesHle::set_attribute_pointer),
        UserlandHleRegistry::StateAbi::Words6);
    registry.register_state_function(std::string { opengles_image },
        "_glEnableVertexAttribArray", setter(&OpenGlesHle::set_attribute_enabled),
        UserlandHleRegistry::StateAbi::ContextFirst);
    registry.register_state_function(std::string { opengles_image },
        "_glDisableVertexAttribArray", setter(&OpenGlesHle::set_attribute_enabled),
        UserlandHleRegistry::StateAbi::ContextFirst);
    registry.register_state_function(std::string { opengles_image },
        "_glVertexAttrib1f", setter(&OpenGlesHle::set_current_attribute),
        UserlandHleRegistry::StateAbi::ContextFirst);
    registry.register_state_function(std::string { opengles_image },
        "_glVertexAttrib2f", setter(&OpenGlesHle::set_current_attribute),
        UserlandHleRegistry::StateAbi::ContextFirst);
    registry.register_state_function(std::string { opengles_image },
        "_glVertexAttrib3f", setter(&OpenGlesHle::set_current_attribute),
        UserlandHleRegistry::StateAbi::Words4);
    registry.register_state_function(std::string { opengles_image },
        "_glVertexAttrib4f", setter(&OpenGlesHle::set_current_attribute),
        UserlandHleRegistry::StateAbi::Words5);
    add("_glVertexAttrib1fv", setter(&OpenGlesHle::set_current_attribute));
    add("_glVertexAttrib2fv", setter(&OpenGlesHle::set_current_attribute));
    add("_glVertexAttrib3fv", setter(&OpenGlesHle::set_current_attribute));
    add("_glVertexAttrib4fv", setter(&OpenGlesHle::set_current_attribute));

    add("_glValidateProgram", [this](UserlandHleCall& call) {
        auto* program = programs_.program(call.argument(0));
        if (!program)
            return set_gl_error(call, programs_.is_shader(call.argument(0))
                                          ? gles_abi::invalid_operation
                                          : gles_abi::invalid_value);
        programs_.validate(
            *program, program_integer_limit(
                          gles_abi::maximum_combined_texture_image_units)
                          .value_or(gles_abi::programmable_texture_unit_count));
    });
}

} // namespace ilemu
