// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Rasterize guest GLES primitives and texture blends in software.

#include "graphics/gles_rasterizer.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "graphics/display.hpp"
#include "graphics/gles_abi.hpp"
#include "graphics/gles_primitive_assembler.hpp"
#include "graphics/gles_resources.hpp"
#include "graphics/gles_sampler_state.hpp"

namespace ilemu {
namespace {

    struct ScreenVertex {
        float x { };
        float y { };
        float depth { };
        float inverse_w { 1.0F };
        std::array<float, 4> color { };
        std::array<std::array<float, 2>, gles_abi::texture_unit_count>
            texture { };
        std::array<std::array<float, 2>, gles_abi::texture_unit_count>
            projected_texture { };
    };

    float edge(const ScreenVertex& a, const ScreenVertex& b, float x, float y)
    {
        return (x - a.x) * (b.y - a.y) - (y - a.y) * (b.x - a.x);
    }

    bool includes_triangle_boundary(
        const ScreenVertex& a, const ScreenVertex& b, float orientation)
    {
        const auto dx = orientation * (b.x - a.x);
        const auto dy = orientation * (b.y - a.y);
        return dy > 0.0F || (dy == 0.0F && dx < 0.0F);
    }

    bool comparison_passes(
        std::uint32_t function, float fragment, float reference)
    {
        switch (function) {
        case gles_abi::less:
            return fragment < reference;
        case gles_abi::equal:
            return fragment == reference;
        case gles_abi::less_or_equal:
            return fragment <= reference;
        case gles_abi::greater:
            return fragment > reference;
        case gles_abi::not_equal:
            return fragment != reference;
        case gles_abi::greater_or_equal:
            return fragment >= reference;
        case gles_abi::always:
            return true;
        default:
            return false;
        }
    }

    std::uint32_t modulate(
        std::uint32_t pixel, const std::array<float, 4>& color)
    {
        const auto multiply = [&](std::uint32_t shift, std::size_t component) {
            return static_cast<std::uint32_t>(
                std::lround(static_cast<float>((pixel >> shift) & 0xffU) *
                            std::clamp(color[component], 0.0F, 1.0F)));
        };
        return (multiply(24U, 3) << 24U) | (multiply(16U, 0) << 16U) |
               (multiply(8U, 1) << 8U) | multiply(0U, 2);
    }

    using Color = std::array<float, 4>;

    Color unpack_color(std::uint32_t pixel)
    {
        return { static_cast<float>((pixel >> 16U) & 0xffU) / 255.0F,
            static_cast<float>((pixel >> 8U) & 0xffU) / 255.0F,
            static_cast<float>(pixel & 0xffU) / 255.0F,
            static_cast<float>((pixel >> 24U) & 0xffU) / 255.0F };
    }

    std::uint32_t pack_color(const Color& color)
    {
        const auto channel = [&](std::size_t component) {
            return static_cast<std::uint32_t>(
                std::lround(std::clamp(color[component], 0.0F, 1.0F) * 255.0F));
        };
        return (channel(3) << 24U) | (channel(0) << 16U) | (channel(1) << 8U) |
               channel(2);
    }

    Color select_source(std::uint32_t source, const Color& texture,
        const Color& constant, const Color& primary, const Color& previous)
    {
        switch (source) {
        case gles_abi::texture_source:
            return texture;
        case gles_abi::constant:
            return constant;
        case gles_abi::primary_color:
            return primary;
        case gles_abi::previous:
            return previous;
        default:
            return { };
        }
    }

    Color apply_rgb_operand(Color source, std::uint32_t operand)
    {
        if (operand == gles_abi::source_alpha ||
            operand == gles_abi::one_minus_source_alpha) {
            const auto alpha = operand == gles_abi::source_alpha
                                   ? source[3]
                                   : 1.0F - source[3];
            return { alpha, alpha, alpha, alpha };
        }
        if (operand == gles_abi::one_minus_source_color) {
            for (auto& component : source)
                component = 1.0F - component;
        }
        return source;
    }

    float apply_alpha_operand(const Color& source, std::uint32_t operand)
    {
        return operand == gles_abi::one_minus_source_alpha ? 1.0F - source[3]
                                                           : source[3];
    }

    float combine_component(
        std::uint32_t mode, float argument0, float argument1, float argument2)
    {
        switch (mode) {
        case gles_abi::replace:
            return argument0;
        case gles_abi::modulate:
            return argument0 * argument1;
        case gles_abi::add:
            return argument0 + argument1;
        case gles_abi::add_signed:
            return argument0 + argument1 - 0.5F;
        case gles_abi::interpolate:
            return argument0 * argument2 + argument1 * (1.0F - argument2);
        case gles_abi::subtract:
            return argument0 - argument1;
        default:
            return 0.0F;
        }
    }

    std::uint32_t apply_texture_environment(
        const GlesRasterTextureUnit& unit, std::uint32_t sampled,
        std::uint32_t primary_pixel, std::uint32_t previous_pixel)
    {
        const auto& environment = unit.environment;
        auto texture = unpack_color(sampled);
        const auto primary = unpack_color(primary_pixel);
        const auto previous = unpack_color(previous_pixel);
        const auto constant = environment.color;
        if (unit.base_format == gles_abi::alpha) {
            if (environment.mode != gles_abi::combine) {
                if (environment.mode == gles_abi::decal)
                    return previous_pixel;
                const auto alpha = environment.mode == gles_abi::replace
                                       ? texture[3]
                                       : previous[3] * texture[3];
                return pack_color(
                    { previous[0], previous[1], previous[2], alpha });
            }
            texture[0] = texture[1] = texture[2] = 0.0F;
        }
        const auto has_alpha = unit.base_format != gles_abi::rgb &&
                               unit.base_format != gles_abi::luminance;
        if (!has_alpha)
            texture[3] = 1.0F;
        Color result = previous;
        switch (environment.mode) {
        case gles_abi::replace:
            result = texture;
            if (!has_alpha)
                result[3] = previous[3];
            break;
        case gles_abi::modulate:
            for (std::size_t component = 0; component < result.size();
                ++component) {
                result[component] = previous[component] * texture[component];
            }
            break;
        case gles_abi::decal:
            for (std::size_t component = 0; component < 3; ++component) {
                result[component] = previous[component] * (1.0F - texture[3]) +
                                    texture[component] * texture[3];
            }
            break;
        case gles_abi::blend:
            for (std::size_t component = 0; component < 3; ++component) {
                result[component] =
                    previous[component] * (1.0F - texture[component]) +
                    constant[component] * texture[component];
            }
            result[3] = previous[3] * texture[3];
            break;
        case gles_abi::add:
            for (std::size_t component = 0; component < 3; ++component) {
                result[component] = previous[component] + texture[component];
            }
            result[3] = previous[3] * texture[3];
            break;
        case gles_abi::combine: {
            std::array<Color, 3> rgb_arguments;
            std::array<float, 3> alpha_arguments { };
            for (std::size_t argument = 0; argument < 3; ++argument) {
                rgb_arguments[argument] = apply_rgb_operand(
                    select_source(environment.rgb_sources[argument], texture,
                        constant, primary, previous),
                    environment.rgb_operands[argument]);
                alpha_arguments[argument] = apply_alpha_operand(
                    select_source(environment.alpha_sources[argument], texture,
                        constant, primary, previous),
                    environment.alpha_operands[argument]);
            }
            if (environment.combine_rgb == gles_abi::dot3_rgb ||
                environment.combine_rgb == gles_abi::dot3_rgba) {
                auto dot = 0.0F;
                for (std::size_t component = 0; component < 3; ++component) {
                    dot += (rgb_arguments[0][component] - 0.5F) *
                           (rgb_arguments[1][component] - 0.5F);
                }
                dot *= 4.0F;
                result[0] = dot;
                result[1] = dot;
                result[2] = dot;
                if (environment.combine_rgb == gles_abi::dot3_rgba) {
                    result[3] = dot;
                }
            } else {
                for (std::size_t component = 0; component < 3; ++component) {
                    result[component] = combine_component(
                        environment.combine_rgb, rgb_arguments[0][component],
                        rgb_arguments[1][component],
                        rgb_arguments[2][component]);
                }
            }
            if (environment.combine_rgb != gles_abi::dot3_rgba) {
                result[3] = combine_component(environment.combine_alpha,
                    alpha_arguments[0], alpha_arguments[1], alpha_arguments[2]);
            }
            for (std::size_t component = 0; component < 3; ++component) {
                result[component] *= environment.rgb_scale;
            }
            result[3] *= environment.alpha_scale;
            break;
        }
        default:
            break;
        }
        return pack_color(result);
    }

    std::optional<Color> blend_factor(std::uint32_t factor, const Color& source,
        const Color& destination, const Color& constant)
    {
        const auto broadcast = [](float value) {
            return Color { value, value, value, value };
        };
        const auto inverse = [](Color color) {
            for (auto& channel : color)
                channel = 1.0F - channel;
            return color;
        };
        switch (factor) {
        case gles_abi::zero:
            return Color { };
        case gles_abi::one:
            return broadcast(1.0F);
        case gles_abi::source_color:
            return source;
        case gles_abi::one_minus_source_color:
            return inverse(source);
        case gles_abi::source_alpha:
            return broadcast(source[3]);
        case gles_abi::one_minus_source_alpha:
            return broadcast(1.0F - source[3]);
        case gles_abi::destination_alpha:
            return broadcast(destination[3]);
        case gles_abi::one_minus_destination_alpha:
            return broadcast(1.0F - destination[3]);
        case gles_abi::destination_color:
            return destination;
        case gles_abi::one_minus_destination_color:
            return inverse(destination);
        case 0x8001U:
            return constant;
        case 0x8002U:
            return inverse(constant);
        case 0x8003U:
            return broadcast(constant[3]);
        case 0x8004U:
            return broadcast(1.0F - constant[3]);
        case gles_abi::source_alpha_saturate: {
            const auto rgb = std::min(source[3], 1.0F - destination[3]);
            return Color { rgb, rgb, rgb, 1.0F };
        }
        default:
            return std::nullopt;
        }
    }

    std::uint32_t blend_pixel(const GlesRasterState& state,
        std::uint32_t source_pixel, std::uint32_t destination_pixel)
    {
        const auto source = unpack_color(source_pixel);
        const auto destination = unpack_color(destination_pixel);
        auto source_factor = blend_factor(
            state.blend_source, source, destination, state.blend_color);
        auto destination_factor = blend_factor(
            state.blend_destination, source, destination, state.blend_color);
        if (!source_factor || !destination_factor)
            return source_pixel;
        // Composited premultiplied targets retain coverage when drawing
        // straight-alpha source-over content into their backing image.
        if (state.blend_alpha) {
            const auto src = blend_factor((*state.blend_alpha)[0], source,
                destination, state.blend_color);
            const auto dst = blend_factor((*state.blend_alpha)[1], source,
                destination, state.blend_color);
            if (!src || !dst)
                return source_pixel;
            (*source_factor)[3] = (*src)[3];
            (*destination_factor)[3] = (*dst)[3];
        } else if (state.render_target_premultiplied &&
                   state.blend_equation_rgb == gles_abi::func_add &&
                   state.blend_equation_alpha == gles_abi::func_add &&
                   state.blend_source == gles_abi::source_alpha &&
                   state.blend_destination == gles_abi::one_minus_source_alpha)
            (*source_factor)[3] = 1.0F;
        Color result;
        for (std::size_t channel = 0; channel < result.size(); ++channel) {
            const auto equation = channel == 3U ? state.blend_equation_alpha
                                                : state.blend_equation_rgb;
            const auto src = source[channel] * (*source_factor)[channel];
            const auto dst =
                destination[channel] * (*destination_factor)[channel];
            switch (equation) {
            case gles_abi::func_subtract:
                result[channel] = src - dst;
                break;
            case gles_abi::func_reverse_subtract:
                result[channel] = dst - src;
                break;
            default:
                result[channel] = src + dst;
                break;
            }
        }
        return pack_color(result);
    }

    std::uint32_t apply_color_mask(std::uint32_t source,
        std::uint32_t destination, const std::array<bool, 4>& mask)
    {
        constexpr std::array<std::uint32_t, 4> channel_masks { 0x00ff0000U,
            0x0000ff00U, 0x000000ffU, 0xff000000U };
        auto result = destination;
        for (std::size_t component = 0; component < mask.size(); ++component) {
            if (!mask[component])
                continue;
            result = (result & ~channel_masks[component]) |
                     (source & channel_masks[component]);
        }
        return result;
    }

    Color color_dodge(const Color& source, const Color& destination)
    {
        Color result { };
        for (std::size_t component = 0; component < 3U; ++component) {
            const auto denominator = source[3] - source[component];
            const auto blend = denominator >= 0.005F
                                   ? destination[component] * source[3] *
                                         source[3] /
                                         std::max(denominator, 0.005F)
                                   : source[3];
            result[component] =
                destination[component] * (1.0F - source[3]) +
                source[component] * (1.0F - destination[3]) + blend;
        }
        result[3] = destination[3] * (1.0F - source[3]) +
                    source[3] * (1.0F - destination[3]) +
                    destination[3] * source[3];
        for (std::size_t component = 0; component < 3U; ++component)
            result[component] = std::min(result[component], result[3]);
        return result;
    }

    std::uint32_t apply_fragment_operation(const GlesRasterState& state,
        std::uint32_t source_pixel, std::uint32_t destination_pixel)
    {
        auto operation = state.fragment_operation;
        auto source = unpack_color(source_pixel);
        auto destination = unpack_color(destination_pixel);
        if (operation == GlesFragmentOperation::ColorDodgeThenInverseLuminance) {
            Color tinted;
            for (std::size_t i = 0; i < 4; ++i) {
                tinted[i] = source[i] * state.texture_units[0].environment.color[i];
                source[i] *= state.texture_units[1].environment.color[i];
            }
            destination = color_dodge(tinted, destination);
            operation = GlesFragmentOperation::InverseLuminanceSourceOver;
        }
        Color result { };
        if (operation == GlesFragmentOperation::ColorDodge) {
            result = color_dodge(source, destination);
        } else if (operation == GlesFragmentOperation::ColorBurn) {
            result[3] = destination[3] * (1.0F - source[3]) +
                        source[3] * (1.0F - destination[3]) +
                        destination[3] * source[3];
            for (std::size_t component = 0; component < 3U; ++component) {
                const auto burn = source[component] >= 0.005F
                                      ? destination[3] * source[3] -
                                            source[3] * source[3] *
                                                (destination[3] -
                                                    destination[component]) /
                                                std::max(source[component],
                                                    0.005F)
                                      : 0.0F;
                result[component] = std::min(
                    destination[component] * (1.0F - source[3]) +
                        source[component] * (1.0F - destination[3]) + burn,
                    result[3]);
            }
        } else if (operation == GlesFragmentOperation::PlusLighter) {
            const auto alpha = source[3] + destination[3];
            result[3] = std::clamp(alpha, 0.0F, 1.0F);
            for (std::size_t component = 0; component < 3U; ++component) {
                const auto inverted = std::clamp(
                    alpha - source[component] - destination[component], 0.0F,
                    1.0F);
                result[component] = result[3] - inverted;
            }
        } else if (operation == GlesFragmentOperation::LuminanceSourceOver ||
                   operation ==
                       GlesFragmentOperation::InverseLuminanceSourceOver) {
            const auto luminance = destination[0] * 0.2125F +
                                   destination[1] * 0.7154F +
                                   destination[2] * 0.0721F;
            const auto intensity =
                operation == GlesFragmentOperation::InverseLuminanceSourceOver
                    ? 1.0F - luminance
                    : luminance;
            const auto squared = intensity * intensity;
            const auto scale = squared * squared;
            for (std::size_t component = 0; component < 4U; ++component) {
                result[component] = destination[component] *
                                        (1.0F - source[3] * scale) +
                                    source[component] * scale;
            }
        } else if (operation == GlesFragmentOperation::Screen) {
            for (std::size_t component = 0; component < 4U; ++component)
                result[component] =
                    destination[component] * (1.0F - source[3]) +
                    source[component] * (1.0F - destination[3]) +
                    destination[component] * source[component];
        } else if (operation == GlesFragmentOperation::AdditiveSourceOver) {
            for (std::size_t component = 0; component < 3U; ++component) {
                result[component] = destination[component] *
                                        (1.0F - source[3]) +
                                    source[component] *
                                        (1.0F - destination[3]) +
                                    destination[component] * source[3] +
                                    source[component] * destination[3];
            }
            result[3] = destination[3] * (1.0F - source[3]) +
                        source[3] * (1.0F - destination[3]) +
                        destination[3] * source[3];
        } else if (operation == GlesFragmentOperation::Darken) {
            for (std::size_t component = 0; component < 3U; ++component) {
                result[component] = destination[component] *
                                        (1.0F - source[3]) +
                                    source[component] *
                                        (1.0F - destination[3]) +
                                    std::min(destination[component] * source[3],
                                        source[component] * destination[3]);
            }
            result[3] = destination[3] * (1.0F - source[3]) +
                        source[3] * (1.0F - destination[3]) +
                        destination[3] * source[3];
        } else if (operation == GlesFragmentOperation::Overlay) {
            for (std::size_t component = 0; component < 3U; ++component) {
                const auto blend = destination[component] >=
                                           0.5F * destination[3]
                                       ? 2.0F * (source[component] *
                                                      destination[3] +
                                                 destination[component] *
                                                     (source[3] -
                                                         source[component])) -
                                             source[3] * destination[3]
                                       : 2.0F * destination[component] *
                                             source[component];
                result[component] = destination[component] *
                                        (1.0F - source[3]) +
                                    source[component] *
                                        (1.0F - destination[3]) +
                                    blend;
            }
            result[3] = destination[3] * (1.0F - source[3]) +
                        source[3] * (1.0F - destination[3]) +
                        destination[3] * source[3];
        } else if (operation == GlesFragmentOperation::LinearLight) {
            for (std::size_t component = 0; component < 3U; ++component) {
                result[component] = destination[component] *
                                        (1.0F - source[3]) +
                                    source[component] *
                                        (1.0F - destination[3]) +
                                    destination[component] * source[3] -
                                    destination[3] *
                                        (source[3] - 2.0F * source[component]);
            }
            result[3] = destination[3] * (1.0F - source[3]) +
                        source[3] * (1.0F - destination[3]) +
                        destination[3] * source[3];
            for (std::size_t component = 0; component < 3U; ++component)
                result[component] = std::min(result[component], result[3]);
        } else {
            return source_pixel;
        }
        return pack_color(result);
    }

    std::uint32_t sample_texture(const GlesRasterState& state,
        const GlesRasterTextureUnit& unit, float s, float t,
        const std::array<float, 4>& gradient,
        const DisplayFrame* render_target_snapshot)
    {
        if (!unit.enabled || state.resources == nullptr || unit.texture == 0) {
            return 0xffffffffU;
        }
        const auto* texture = state.resources->texture(unit.texture);
        if (texture == nullptr)
            return 0xffffffffU;
        std::span<const std::uint32_t> pixels;
        std::uint32_t image_width { };
        std::uint32_t image_height { };
        if (unit.samples_render_target && render_target_snapshot != nullptr) {
            pixels = render_target_snapshot->pixels;
            image_width = render_target_snapshot->width;
            image_height = render_target_snapshot->height;
        } else {
            const auto level = texture->levels.find(0);
            if (level == texture->levels.end())
                return 0xffffffffU;
            pixels = level->second.pixels();
            image_width = level->second.width;
            image_height = level->second.height;
        }
        if (image_width == 0U || image_height == 0U ||
            pixels.size() !=
                static_cast<std::size_t>(image_width) * image_height)
            return 0xffffffffU;
        if (!std::isfinite(s) || !std::isfinite(t))
            return 0xffffffffU;
        const auto sampling = GlesSamplerState::from_parameters(
            *texture, unit.rectangle);
        const auto coordinate = [](float value, std::uint32_t dimension,
                                    std::uint32_t wrap, bool rectangle) {
            if (rectangle)
                value /= static_cast<float>(dimension);
            if (wrap == gles_abi::clamp_to_edge) {
                value = std::clamp(value, 0.0F, 1.0F);
            } else if (wrap == gles_abi::mirrored_repeat) {
                value = std::fmod(value, 2.0F);
                if (value < 0.0F)
                    value += 2.0F;
                if (value > 1.0F)
                    value = 2.0F - value;
            } else {
                value -= std::floor(value);
            }
            return value * static_cast<float>(dimension);
        };
        const auto address = [](std::int32_t value, std::uint32_t dimension,
                                 std::uint32_t wrap) {
            const auto size = static_cast<std::int32_t>(dimension);
            if (wrap == gles_abi::clamp_to_edge)
                return static_cast<std::uint32_t>(
                    std::clamp(value, 0, size - 1));
            const auto period =
                wrap == gles_abi::mirrored_repeat ? size * 2 : size;
            auto index = (value % period + period) % period;
            if (index >= size)
                index = period - 1 - index;
            return static_cast<std::uint32_t>(index);
        };
        const auto texel = [&](std::int32_t x, std::int32_t y) {
            return pixels[static_cast<std::size_t>(
                                 address(y, image_height, sampling.wrap_t)) *
                                 image_width +
                             address(x, image_width, sampling.wrap_s)];
        };
        const auto x =
            coordinate(s, image_width, sampling.wrap_s, unit.rectangle);
        const auto y =
            coordinate(t, image_height, sampling.wrap_t, unit.rectangle);
        const auto width =
            unit.rectangle ? 1.0F : static_cast<float>(image_width);
        const auto height =
            unit.rectangle ? 1.0F : static_cast<float>(image_height);
        const auto footprint =
            std::max(std::hypot(gradient[0] * width, gradient[1] * height),
                std::hypot(gradient[2] * width, gradient[3] * height));
        const auto filter =
            footprint > 1.0F ? sampling.min_filter : sampling.mag_filter;
        if (!GlesSamplerState::linear_filter(filter))
            return texel(static_cast<std::int32_t>(std::floor(x)),
                static_cast<std::int32_t>(std::floor(y)));
        const auto left = static_cast<std::int32_t>(std::floor(x - 0.5F));
        const auto top = static_cast<std::int32_t>(std::floor(y - 0.5F));
        const auto fx = x - 0.5F - static_cast<float>(left);
        const auto fy = y - 0.5F - static_cast<float>(top);
        const auto a = unpack_color(texel(left, top));
        const auto b = unpack_color(texel(left + 1, top));
        const auto c = unpack_color(texel(left, top + 1));
        const auto d = unpack_color(texel(left + 1, top + 1));
        Color result;
        for (std::size_t i = 0; i < result.size(); ++i)
            result[i] = std::lerp(
                std::lerp(a[i], b[i], fx), std::lerp(c[i], d[i], fx), fy);
        return pack_color(result);
    }

    bool stencil_passes(const GlesRasterState& state, bool front,
        bool depth_pass, std::uint8_t& stored)
    {
        const auto reference = static_cast<std::uint32_t>(
            front ? state.stencil_ref_front : state.stencil_ref_back);
        const auto mask = front ? state.stencil_value_mask_front
                                : state.stencil_value_mask_back;
        const auto write_mask = front ? state.stencil_writemask_front
                                      : state.stencil_writemask_back;
        const auto pass = comparison_passes(
            front ? state.stencil_func_front : state.stencil_func_back,
            static_cast<float>(reference & mask),
            static_cast<float>(stored & mask));
        const auto op =
            !pass ? (front ? state.stencil_fail_front : state.stencil_fail_back)
            : !depth_pass
                ? (front ? state.stencil_zfail_front : state.stencil_zfail_back)
                : (front ? state.stencil_zpass_front
                         : state.stencil_zpass_back);
        std::uint32_t value = stored;
        switch (op) {
        case gles_abi::zero:
            value = 0;
            break;
        case 0x1e01U:
            value = reference;
            break;
        case 0x1e02U:
            value = std::min(255U, value + 1U);
            break;
        case 0x1e03U:
            value = value ? value - 1U : 0U;
            break;
        case 0x150aU:
            value = ~value;
            break;
        case 0x8507U:
            ++value;
            break;
        case 0x8508U:
            --value;
            break;
        default:
            break;
        }
        stored = static_cast<std::uint8_t>(
            (stored & ~write_mask) | (value & write_mask));
        return pass;
    }

    void draw_triangle(DisplayFrame& frame,
        const std::array<ScreenVertex, 3>& triangle,
        const GlesRasterState& state, std::span<float> depth_buffer,
        std::span<std::uint8_t> stencil_buffer, bool front_only,
        const DisplayFrame* render_target_snapshot)
    {
        const auto area =
            edge(triangle[0], triangle[1], triangle[2].x, triangle[2].y);
        if (std::abs(area) < 1.0e-6F)
            return;
        const auto alpha_reference =
            std::round(state.alpha_test.reference * 255.0F);
        const auto facing_area =
            state.render_target_inverted_vertical ? -area : area;
        const auto front_facing =
            state.front_face == gles_abi::counter_clockwise
                ? facing_area > 0.0F
                : facing_area < 0.0F;
        if (state.cull_enabled &&
            (state.cull_mode == gles_abi::front_and_back ||
                (state.cull_mode == gles_abi::front && front_facing) ||
                (state.cull_mode == gles_abi::back && !front_facing))) {
            return;
        }
        const std::array<float, 3> dx { (triangle[2].y - triangle[1].y) / area,
            (triangle[0].y - triangle[2].y) / area,
            (triangle[1].y - triangle[0].y) / area };
        const std::array<float, 3> dy { (triangle[1].x - triangle[2].x) / area,
            (triangle[2].x - triangle[0].x) / area,
            (triangle[0].x - triangle[1].x) / area };
        std::array<float, 2> reciprocal_gradient { };
        std::array<std::array<float, 4>, gles_abi::texture_unit_count>
            numerator_gradient { };
        for (std::size_t i = 0; i < triangle.size(); ++i) {
            const auto qx = triangle[i].inverse_w * dx[i];
            const auto qy = triangle[i].inverse_w * dy[i];
            reciprocal_gradient[0] += qx;
            reciprocal_gradient[1] += qy;
            for (std::size_t unit = 0; unit < numerator_gradient.size();
                ++unit) {
                numerator_gradient[unit][0] +=
                    triangle[i].texture[unit][0] * qx;
                numerator_gradient[unit][1] +=
                    triangle[i].texture[unit][1] * qx;
                numerator_gradient[unit][2] +=
                    triangle[i].texture[unit][0] * qy;
                numerator_gradient[unit][3] +=
                    triangle[i].texture[unit][1] * qy;
            }
        }
        const auto minimum_x = std::max(
            0, static_cast<int>(std::floor(
                   std::min({ triangle[0].x, triangle[1].x, triangle[2].x }))));
        const auto maximum_x = std::min(static_cast<int>(frame.width) - 1,
            static_cast<int>(std::ceil(
                std::max({ triangle[0].x, triangle[1].x, triangle[2].x }))));
        const auto minimum_y = std::max(
            0, static_cast<int>(std::floor(
                   std::min({ triangle[0].y, triangle[1].y, triangle[2].y }))));
        const auto maximum_y = std::min(static_cast<int>(frame.height) - 1,
            static_cast<int>(std::ceil(
                std::max({ triangle[0].y, triangle[1].y, triangle[2].y }))));
        for (int y = minimum_y; y <= maximum_y; ++y) {
            for (int x = minimum_x; x <= maximum_x; ++x) {
                const auto sample_x = static_cast<float>(x) + 0.5F;
                const auto sample_y = static_cast<float>(y) + 0.5F;
                if (state.scissor_enabled) {
                    const auto guest_y =
                        state.render_target_inverted_vertical
                            ? sample_y
                            : static_cast<float>(frame.height) - sample_y;
                    const auto scissor_right =
                        static_cast<float>(state.scissor_box[0]) +
                        static_cast<float>(state.scissor_box[2]);
                    const auto scissor_top =
                        static_cast<float>(state.scissor_box[1]) +
                        static_cast<float>(state.scissor_box[3]);
                    if (sample_x < static_cast<float>(state.scissor_box[0]) ||
                        sample_x >= scissor_right ||
                        guest_y < static_cast<float>(state.scissor_box[1]) ||
                        guest_y >= scissor_top) {
                        continue;
                    }
                }
                const std::array edge_values { edge(triangle[1], triangle[2],
                                                   sample_x, sample_y),
                    edge(triangle[2], triangle[0], sample_x, sample_y),
                    edge(triangle[0], triangle[1], sample_x, sample_y) };
                const auto orientation = area > 0.0F ? 1.0F : -1.0F;
                const std::array boundaries { includes_triangle_boundary(
                                                  triangle[1], triangle[2],
                                                  orientation),
                    includes_triangle_boundary(
                        triangle[2], triangle[0], orientation),
                    includes_triangle_boundary(
                        triangle[0], triangle[1], orientation) };
                auto covered = true;
                for (std::size_t index = 0; index < edge_values.size();
                    ++index) {
                    const auto value = orientation * edge_values[index];
                    if (value < 0.0F || (value == 0.0F && !boundaries[index])) {
                        covered = false;
                        break;
                    }
                }
                if (!covered)
                    continue;
                const auto w0 = edge_values[0] / area;
                const auto w1 = edge_values[1] / area;
                const auto w2 = edge_values[2] / area;
                // GLES varyings are interpolated in homogeneous space. Using
                // screen-space barycentric weights directly makes a textured
                // 3D quad bend at the diagonal where it is split into
                // triangles.
                const auto inverse_w = triangle[0].inverse_w * w0 +
                                       triangle[1].inverse_w * w1 +
                                       triangle[2].inverse_w * w2;
                if (!std::isfinite(inverse_w) || std::abs(inverse_w) <= 1.0e-6F)
                    continue;
                float depth { };
                float* stored_depth = nullptr;
                bool depth_pass = true;
                if (!depth_buffer.empty()) {
                    // Interpolate normalized depth in screen space. Clip before
                    // mapping it into a possibly reversed or collapsed range.
                    const auto base = triangle[2].depth;
                    depth = base + (triangle[0].depth - base) * w0 +
                            (triangle[1].depth - base) * w1;
                    if (!(depth >= 0.0F && depth <= 1.0F))
                        continue;
                    depth = std::lerp(
                        state.depth.range_near, state.depth.range_far, depth);
                    // The color target may be inverted independently of the
                    // bound depth attachment's guest-coordinate storage.
                    const auto guest_y = state.render_target_inverted_vertical
                        ? static_cast<std::uint32_t>(y)
                        : frame.height - 1U - static_cast<std::uint32_t>(y);
                    stored_depth = &depth_buffer[
                        static_cast<std::size_t>(guest_y) * frame.width +
                        static_cast<std::size_t>(x)];
                    depth_pass = comparison_passes(
                        state.depth.function, depth, *stored_depth);
                    if (!depth_pass && stencil_buffer.empty())
                        continue;
                }
                std::array<float, 4> color { };
                for (std::size_t component = 0; component < color.size();
                    ++component) {
                    color[component] = (triangle[0].color[component] *
                                               triangle[0].inverse_w * w0 +
                                           triangle[1].color[component] *
                                               triangle[1].inverse_w * w1 +
                                           triangle[2].color[component] *
                                               triangle[2].inverse_w * w2) /
                                       inverse_w;
                }
                const auto primary = modulate(0xffffffffU, color);
                auto pixel = primary;
                const auto offset = static_cast<std::size_t>(y) * frame.width +
                                    static_cast<std::size_t>(x);
                std::optional<std::uint32_t> operation_destination;
                for (std::size_t unit_index = 0;
                    unit_index < state.texture_units.size(); ++unit_index) {
                    const auto& unit = state.texture_units[unit_index];
                    if (!unit.enabled)
                        continue;
                    if (unit.framebuffer_fetch) {
                        operation_destination = frame.pixels[offset];
                        continue;
                    }
                    float texture_s { };
                    float texture_t { };
                    std::array<float, 4> gradient { };
                    if (unit.projected) {
                        texture_s =
                            triangle[0].projected_texture[unit_index][0] * w0 +
                            triangle[1].projected_texture[unit_index][0] * w1 +
                            triangle[2].projected_texture[unit_index][0] * w2;
                        texture_t =
                            triangle[0].projected_texture[unit_index][1] * w0 +
                            triangle[1].projected_texture[unit_index][1] * w1 +
                            triangle[2].projected_texture[unit_index][1] * w2;
                        for (std::size_t vertex = 0; vertex < triangle.size();
                            ++vertex) {
                            gradient[0] +=
                                triangle[vertex]
                                    .projected_texture[unit_index][0] *
                                dx[vertex];
                            gradient[1] +=
                                triangle[vertex]
                                    .projected_texture[unit_index][1] *
                                dx[vertex];
                            gradient[2] +=
                                triangle[vertex]
                                    .projected_texture[unit_index][0] *
                                dy[vertex];
                            gradient[3] +=
                                triangle[vertex]
                                    .projected_texture[unit_index][1] *
                                dy[vertex];
                        }
                    } else {
                        texture_s = (triangle[0].texture[unit_index][0] *
                                            triangle[0].inverse_w * w0 +
                                        triangle[1].texture[unit_index][0] *
                                            triangle[1].inverse_w * w1 +
                                        triangle[2].texture[unit_index][0] *
                                            triangle[2].inverse_w * w2) /
                                    inverse_w;
                        texture_t = (triangle[0].texture[unit_index][1] *
                                            triangle[0].inverse_w * w0 +
                                        triangle[1].texture[unit_index][1] *
                                            triangle[1].inverse_w * w1 +
                                        triangle[2].texture[unit_index][1] *
                                            triangle[2].inverse_w * w2) /
                                    inverse_w;
                        const auto& numerator = numerator_gradient[unit_index];
                        gradient = { (numerator[0] -
                                         texture_s * reciprocal_gradient[0]) /
                                         inverse_w,
                            (numerator[1] -
                                texture_t * reciprocal_gradient[0]) /
                                inverse_w,
                            (numerator[2] -
                                texture_s * reciprocal_gradient[1]) /
                                inverse_w,
                            (numerator[3] -
                                texture_t * reciprocal_gradient[1]) /
                                inverse_w };
                    }
                    const auto sampled = sample_texture(state, unit, texture_s,
                        texture_t, gradient, render_target_snapshot);
                    if (state.filter.operation !=
                            GlesFilterProfile::Operation::None &&
                        unit_index == state.filter.texture_unit) {
                        Color filtered { };
                        if (state.filter.operation ==
                            GlesFilterProfile::Operation::WeightedSamples) {
                            for (std::size_t index = 0;
                                index < state.filter.tap_count; ++index) {
                                const auto& tap = state.filter.taps[index];
                                const auto sample =
                                    unpack_color(sample_texture(state, unit,
                                        texture_s + tap[0], texture_t + tap[1],
                                        gradient, render_target_snapshot));
                                for (std::size_t component = 0; component < 4U;
                                    ++component)
                                    filtered[component] +=
                                        sample[component] * tap[2];
                            }
                        } else if (state.filter.operation ==
                                   GlesFilterProfile::Operation::ColorMatrix) {
                            const auto sample = unpack_color(sampled);
                            for (std::size_t column = 0; column < 4U; ++column)
                                for (std::size_t row = 0; row < 4U; ++row)
                                    filtered[row] +=
                                        sample[column] *
                                        state.filter.color_columns[column][row];
                        } else if (state.filter.operation ==
                                   GlesFilterProfile::Operation::
                                       LuminanceAlpha) {
                            filtered = unpack_color(sampled);
                            const auto luminance = filtered[0] * .2125F +
                                                   filtered[1] * .7154F +
                                                   filtered[2] * .0721F;
                            filtered[3] = luminance * luminance;
                        } else if (state.filter.operation ==
                                   GlesFilterProfile::Operation::
                                       Unpremultiply) {
                            filtered = unpack_color(sampled);
                            if (filtered[3] > 0.0F) {
                                const auto inverse_alpha = 1.0F / filtered[3];
                                for (std::size_t component = 0;
                                    component < 3U; ++component)
                                    filtered[component] *= inverse_alpha;
                                filtered[3] = 1.0F;
                            }
                        } else if (state.filter.operation ==
                                   GlesFilterProfile::Operation::
                                       PremultipliedColorOverSample) {
                            filtered = unpack_color(primary);
                            const auto sample = unpack_color(sampled);
                            const auto remainder = 1.0F - filtered[3];
                            for (std::size_t component = 0; component < 4U;
                                ++component)
                                filtered[component] +=
                                    sample[component] * remainder;
                        }
                        pixel = pack_color(filtered);
                    } else if (state.fragment_operation !=
                                   GlesFragmentOperation::TextureEnvironment &&
                               unit_index ==
                                   state.fragment_operation_texture_unit) {
                        operation_destination = sampled;
                    } else {
                        pixel = apply_texture_environment(
                            unit, sampled, primary, pixel);
                    }
                }
                if (operation_destination) {
                    pixel = apply_fragment_operation(state,
                        pixel, *operation_destination);
                }
                if (state.alpha_test.function != gles_abi::always &&
                    !comparison_passes(state.alpha_test.function,
                        static_cast<float>(pixel >> 24U), alpha_reference))
                    continue;
                if (!stencil_buffer.empty()) {
                    const auto guest_row =
                        state.render_target_inverted_vertical
                            ? static_cast<std::uint32_t>(y)
                            : frame.height - 1U - static_cast<std::uint32_t>(y);
                    auto& stencil =
                        stencil_buffer[static_cast<std::size_t>(guest_row) *
                                           frame.width +
                                       static_cast<std::uint32_t>(x)];
                    if (!stencil_passes(state, front_only || front_facing,
                            depth_pass, stencil) ||
                        !depth_pass)
                        continue;
                }
                if (stored_depth && state.depth.write)
                    *stored_depth = depth;
                // Blending already applies the source representation selected
                // by its factors. Only a direct replacement needs conversion
                // to the premultiplied render-target representation.
                if (state.render_target_premultiplied && !state.blend_enabled &&
                    !std::ranges::any_of(state.texture_units, [](const auto& unit) {
                        return unit.enabled && unit.framebuffer_fetch;
                    }) && state.filter.operation ==
                        GlesFilterProfile::Operation::None)
                    pixel = premultiply_argb(pixel);
                if (state.blend_enabled)
                    pixel = blend_pixel(state, pixel, frame.pixels[offset]);
                frame.pixels[offset] = apply_color_mask(
                    pixel, frame.pixels[offset], state.color_mask);
            }
        }
    }

} // namespace

std::uint32_t premultiply_argb(std::uint32_t pixel)
{
    const auto alpha = (pixel >> 24U) & 0xffU;
    const auto scale = [alpha](std::uint32_t channel) {
        return (channel * alpha + 127U) / 255U;
    };
    return (alpha << 24U) | (scale((pixel >> 16U) & 0xffU) << 16U) |
           (scale((pixel >> 8U) & 0xffU) << 8U) | scale(pixel & 0xffU);
}

void clear_gles_frame(DisplayFrame& frame, std::uint32_t color,
    const std::array<bool, 4>& color_mask,
    const std::optional<std::array<std::int32_t, 4>>& scissor, bool inverted)
{
    if (!scissor && std::all_of(color_mask.begin(), color_mask.end(),
                        [](bool enabled) { return enabled; })) {
        std::fill(frame.pixels.begin(), frame.pixels.end(), color);
        return;
    }
    constexpr std::array<std::uint32_t, 4> masks { 0x00ff0000U, 0x0000ff00U,
        0x000000ffU, 0xff000000U };
    for (std::uint32_t y = 0; y < frame.height; ++y) {
        const auto host_y = static_cast<float>(y) + 0.5F;
        const auto guest_y =
            inverted ? host_y : static_cast<float>(frame.height) - host_y;
        for (std::uint32_t x = 0; x < frame.width; ++x) {
            const auto guest_x = static_cast<float>(x) + 0.5F;
            if (scissor &&
                (guest_x < static_cast<float>((*scissor)[0]) ||
                    guest_x >= static_cast<float>((*scissor)[0]) +
                                   static_cast<float>((*scissor)[2]) ||
                    guest_y < static_cast<float>((*scissor)[1]) ||
                    guest_y >= static_cast<float>((*scissor)[1]) +
                                   static_cast<float>((*scissor)[3])))
                continue;
            auto& pixel =
                frame.pixels[static_cast<std::size_t>(y) * frame.width + x];
            for (std::size_t component = 0; component < color_mask.size();
                ++component)
                if (color_mask[component])
                    pixel = (pixel & ~masks[component]) |
                            (color & masks[component]);
        }
    }
}

bool GlesSoftwareRasterizer::draw(DisplayFrame& frame,
    std::span<const GlesRasterVertex> vertices, std::uint32_t mode,
    const GlesRasterState& state, std::span<float> depth_buffer,
    std::span<std::uint8_t> stencil_buffer)
{
    if (state.viewport_width == 0 || state.viewport_height == 0) {
        return false;
    }
    if (frame.width == 0 || frame.height == 0 ||
        frame.pixels.size() !=
            static_cast<std::size_t>(frame.width) * frame.height) {
        return false;
    }
    if (!state.stencil_test || !state.stencil_identity)
        stencil_buffer = { };
    else if (stencil_buffer.size() != frame.pixels.size())
        return false;
    if (!state.depth.attachment || !state.depth.test)
        depth_buffer = { };
    else if (depth_buffer.size() != frame.pixels.size())
        return false;
    const auto primitive =
        GlesPrimitiveAssembler::assemble(vertices, mode, state);
    if (!primitive)
        return false;
    const auto primitive_vertices = primitive->vertices();
    if (primitive_vertices.empty())
        return true;
    auto raster_state = state;
    if (primitive->ignores_culling())
        raster_state.cull_enabled = false;
    std::optional<DisplayFrame> render_target_snapshot;
    if (std::ranges::any_of(state.texture_units,
            [](const auto& unit) { return unit.samples_render_target; })) {
        render_target_snapshot = frame;
    }
    std::vector<ScreenVertex> screen;
    screen.reserve(primitive_vertices.size());
    for (const auto& vertex : primitive_vertices) {
        if (vertex.position[3] == 0.0F)
            return false;
        const auto inverse_w = 1.0F / vertex.position[3];
        const auto ndc_x = vertex.position[0] * inverse_w;
        const auto ndc_y = vertex.position[1] * inverse_w;
        const auto depth = vertex.position[2] * inverse_w * 0.5F + 0.5F;
        const auto window_x =
            static_cast<float>(state.viewport_x) +
            (ndc_x * 0.5F + 0.5F) * static_cast<float>(state.viewport_width);
        const auto window_y =
            static_cast<float>(state.viewport_y) +
            (ndc_y * 0.5F + 0.5F) * static_cast<float>(state.viewport_height);
        const auto host_y = state.render_target_inverted_vertical
                                ? window_y
                                : static_cast<float>(frame.height) - window_y;
        screen.push_back(ScreenVertex { window_x, host_y, depth, inverse_w,
            vertex.color, vertex.texture, vertex.projected_texture });
    }
    const auto emit = [&](std::size_t a, std::size_t b, std::size_t c) {
        draw_triangle(frame, { screen[a], screen[b], screen[c] }, raster_state,
            depth_buffer, stencil_buffer, primitive->ignores_culling(),
            render_target_snapshot ? &*render_target_snapshot : nullptr);
    };
    if (primitive->mode() == gles_abi::triangles) {
        for (std::size_t index = 0; index + 2 < screen.size(); index += 3) {
            emit(index, index + 1U, index + 2U);
        }
    } else if (primitive->mode() == gles_abi::triangle_strip) {
        for (std::size_t index = 0; index + 2 < screen.size(); ++index) {
            if ((index & 1U) == 0)
                emit(index, index + 1U, index + 2U);
            else
                emit(index + 1U, index, index + 2U);
        }
    } else {
        for (std::size_t index = 1; index + 1 < screen.size(); ++index) {
            emit(0, index, index + 1U);
        }
    }
    return true;
}

bool GlesSoftwareRasterizer::draw(DisplayState& display,
    std::span<const GlesRasterVertex> vertices, std::uint32_t mode,
    const GlesRasterState& state)
{
    auto frame = display.snapshot();
    if (!draw(frame, vertices, mode, state))
        return false;
    display.replace_pixels(std::move(frame.pixels));
    return true;
}

} // namespace ilemu
