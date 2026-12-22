// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Shade Vulkan fragments using the emulated GLES texture, color and
// alpha state.

#version 450

// A nonzero upper bound admits only MODULATE and REPLACE, without
// filtering effects, destination operations or an alpha test.
layout(constant_id = 0) const int simple_units = 0;
const bool simple_texture = simple_units != 0;

const int GL_ADD = 0x0104;
const int GL_LESS = 0x0201;
const int GL_EQUAL = 0x0202;
const int GL_LEQUAL = 0x0203;
const int GL_GREATER = 0x0204;
const int GL_NOTEQUAL = 0x0205;
const int GL_GEQUAL = 0x0206;
const int GL_ALWAYS = 0x0207;
const int GL_BLEND = 0x0be2;
const int GL_SRC_COLOR = 0x0300;
const int GL_ONE_MINUS_SRC_COLOR = 0x0301;
const int GL_SRC_ALPHA = 0x0302;
const int GL_ONE_MINUS_SRC_ALPHA = 0x0303;
const int GL_REPLACE = 0x1e01;
const int GL_MODULATE = 0x2100;
const int GL_DECAL = 0x2101;
const int GL_TEXTURE = 0x1702;
const int GL_ALPHA = 0x1906;
const int GL_RGB = 0x1907;
const int GL_LUMINANCE = 0x1909;
const int GL_COMBINE = 0x8570;
const int GL_COMBINE_RGB = 0x8571;
const int GL_COMBINE_ALPHA = 0x8572;
const int GL_ADD_SIGNED = 0x8574;
const int GL_INTERPOLATE = 0x8575;
const int GL_CONSTANT = 0x8576;
const int GL_PRIMARY_COLOR = 0x8577;
const int GL_PREVIOUS = 0x8578;
const int GL_SUBTRACT = 0x84e7;
const int GL_DOT3_RGB = 0x86ae;
const int GL_DOT3_RGBA = 0x86af;
const int FRAGMENT_COLOR_DODGE = 1;
const int FRAGMENT_PLUS_LIGHTER = 2;
const int FRAGMENT_LUMINANCE_SOURCE_OVER = 3;
const int FRAGMENT_SCREEN = 4;
const int FRAGMENT_LINEAR_LIGHT = 5;
const int FRAGMENT_DARKEN = 6;
const int FRAGMENT_OVERLAY = 7;
const int FRAGMENT_COLOR_BURN = 8;
const int FRAGMENT_INVERSE_LUMINANCE_SOURCE_OVER = 9;
const int FRAGMENT_ADDITIVE_SOURCE_OVER = 10;
const int FRAGMENT_COLOR_DODGE_THEN_INVERSE_LUMINANCE = 11;

struct TextureEnvironment {
    ivec4 mode_combine_enabled;
    vec4 color;
    ivec4 rgb_sources;
    ivec4 alpha_sources_base_format;
    ivec4 rgb_operands;
    ivec4 alpha_operands;
    vec4 scales_rectangle;
    vec4 clamp_rectangle;
};

layout(std140, binding = 0) uniform FixedFunctionState {
    TextureEnvironment units[4];
    ivec4 target_flags;
    ivec4 filter_flags;
    vec4 filter_taps[16];
    vec4 filter_color_columns[4];
    int alpha_function;
    int alpha_reference;
} fixed_state;
layout(binding = 1) uniform sampler2D image0;
layout(binding = 2) uniform sampler2D image1;
layout(binding = 3) uniform sampler2D image2;
layout(binding = 4) uniform sampler2D image3;
#ifdef ILEMU_INPUT_ATTACHMENT
layout(input_attachment_index = 0, binding = 5) uniform subpassInput current_color;
#endif

layout(location = 0) in vec4 primary_color;
layout(location = 1) in vec2 texture0;
layout(location = 2) in vec2 texture1;
layout(location = 3) in vec2 texture2;
layout(location = 4) in vec2 texture3;
layout(location = 5) noperspective in vec2 projected_texture0;
layout(location = 6) noperspective in vec2 projected_texture1;
layout(location = 7) noperspective in vec2 projected_texture2;
layout(location = 8) noperspective in vec2 projected_texture3;
layout(location = 0) out vec4 output_color;

vec4 select_source(
    int source, vec4 texture_color, vec4 constant_color,
    vec4 primary, vec4 previous) {
    if (source == GL_TEXTURE) return texture_color;
    if (source == GL_CONSTANT) return constant_color;
    if (source == GL_PRIMARY_COLOR) return primary;
    if (source == GL_PREVIOUS) return previous;
    return vec4(0.0);
}

vec4 apply_rgb_operand(vec4 source, int operand) {
    if (operand == GL_SRC_ALPHA) return vec4(source.a);
    if (operand == GL_ONE_MINUS_SRC_ALPHA) return vec4(1.0 - source.a);
    if (operand == GL_ONE_MINUS_SRC_COLOR) return vec4(1.0) - source;
    return source;
}

float apply_alpha_operand(vec4 source, int operand) {
    return operand == GL_ONE_MINUS_SRC_ALPHA ? 1.0 - source.a : source.a;
}

float combine_component(int mode, float a, float b, float c) {
    if (mode == GL_REPLACE) return a;
    if (mode == GL_MODULATE) return a * b;
    if (mode == GL_ADD) return a + b;
    if (mode == GL_ADD_SIGNED) return a + b - 0.5;
    if (mode == GL_INTERPOLATE) return a * c + b * (1.0 - c);
    if (mode == GL_SUBTRACT) return a - b;
    return 0.0;
}

vec4 sample_image(
    sampler2D image, vec2 coordinate, bool rectangle_coordinates,
    bool clamp_coordinates, vec4 clamp_rectangle) {
    if (!rectangle_coordinates) return texture(image, coordinate);
    if (clamp_coordinates) {
        coordinate = clamp(
            coordinate, clamp_rectangle.xy, clamp_rectangle.zw);
    }
    vec2 size = vec2(textureSize(image, 0));
    vec2 texel = coordinate / size;
    return texture(image, texel);
}

vec4 apply_environment(
    TextureEnvironment environment, vec4 sampled, vec4 primary,
    vec4 previous) {
    int mode = environment.mode_combine_enabled.x;
    int base_format = environment.alpha_sources_base_format.w;
    if (base_format == GL_ALPHA) {
        if (mode != GL_COMBINE) {
            if (mode == GL_DECAL) return previous;
            float alpha = mode == GL_REPLACE ? sampled.a : previous.a * sampled.a;
            return vec4(previous.rgb, alpha);
        }
        sampled.rgb = vec3(0.0);
    }
    bool has_alpha = base_format != GL_RGB && base_format != GL_LUMINANCE;
    if (!has_alpha) sampled.a = 1.0;
    if (mode == GL_REPLACE) {
        return vec4(sampled.rgb, has_alpha ? sampled.a : previous.a);
    }
    if (simple_texture || mode == GL_MODULATE) return previous * sampled;
    if (mode == GL_DECAL) {
        return vec4(
            mix(previous.rgb, sampled.rgb, sampled.a), previous.a);
    }
    if (mode == GL_BLEND) {
        return vec4(
            mix(previous.rgb, environment.color.rgb, sampled.rgb),
            previous.a * sampled.a);
    }
    if (mode == GL_ADD) {
        return vec4(previous.rgb + sampled.rgb, previous.a * sampled.a);
    }
    if (mode != GL_COMBINE) return previous;

    vec4 rgb_arguments[3];
    float alpha_arguments[3];
    for (int argument = 0; argument < 3; ++argument) {
        vec4 rgb_source = select_source(
            environment.rgb_sources[argument], sampled,
            environment.color, primary, previous);
        rgb_arguments[argument] = apply_rgb_operand(
            rgb_source, environment.rgb_operands[argument]);
        vec4 alpha_source = select_source(
            environment.alpha_sources_base_format[argument], sampled,
            environment.color, primary, previous);
        alpha_arguments[argument] = apply_alpha_operand(
            alpha_source, environment.alpha_operands[argument]);
    }

    int rgb_mode = environment.mode_combine_enabled.y;
    int alpha_mode = environment.mode_combine_enabled.z;
    vec4 result = previous;
    if (rgb_mode == GL_DOT3_RGB || rgb_mode == GL_DOT3_RGBA) {
        float value = 4.0 * dot(
            rgb_arguments[0].rgb - vec3(0.5),
            rgb_arguments[1].rgb - vec3(0.5));
        result.rgb = vec3(value);
        if (rgb_mode == GL_DOT3_RGBA) result.a = value;
    } else {
        for (int component = 0; component < 3; ++component) {
            result[component] = combine_component(
                rgb_mode, rgb_arguments[0][component],
                rgb_arguments[1][component],
                rgb_arguments[2][component]);
        }
    }
    if (rgb_mode != GL_DOT3_RGBA) {
        result.a = combine_component(
            alpha_mode, alpha_arguments[0], alpha_arguments[1],
            alpha_arguments[2]);
    }
    result.rgb *= environment.scales_rectangle.x;
    result.a *= environment.scales_rectangle.y;
    return result;
}

vec4 apply_unit(int unit, sampler2D image, vec2 coordinate, vec4 previous) {
    TextureEnvironment environment = fixed_state.units[unit];
    if (environment.mode_combine_enabled.w == 0) return previous;
    vec4 sampled = sample_image(image, coordinate,
        environment.scales_rectangle.z != 0.0,
        environment.scales_rectangle.w != 0.0, environment.clamp_rectangle);
    return clamp(
        apply_environment(environment, sampled, primary_color, previous),
        0.0, 1.0);
}

vec4 sample_unit_offset(int unit, vec2 offset) {
    TextureEnvironment environment = fixed_state.units[unit];
    if (environment.mode_combine_enabled.w == 3) {
#ifdef ILEMU_INPUT_ATTACHMENT
        return subpassLoad(current_color);
#else
        ivec2 pixel = ivec2(gl_FragCoord.xy);
        if (unit == 0) return texelFetch(image0, pixel, 0);
        if (unit == 1) return texelFetch(image1, pixel, 0);
        if (unit == 2) return texelFetch(image2, pixel, 0);
        return texelFetch(image3, pixel, 0);
#endif
    }
    bool projected = environment.mode_combine_enabled.w > 1;
    if (unit == 0) return sample_image(image0,
        (projected ? projected_texture0 : texture0) + offset,
        environment.scales_rectangle.z != 0.0,
        environment.scales_rectangle.w != 0.0, environment.clamp_rectangle);
    if (unit == 1) return sample_image(image1,
        (projected ? projected_texture1 : texture1) + offset,
        environment.scales_rectangle.z != 0.0,
        environment.scales_rectangle.w != 0.0, environment.clamp_rectangle);
    if (unit == 2) return sample_image(image2,
        (projected ? projected_texture2 : texture2) + offset,
        environment.scales_rectangle.z != 0.0,
        environment.scales_rectangle.w != 0.0, environment.clamp_rectangle);
    return sample_image(image3,
        (projected ? projected_texture3 : texture3) + offset,
        environment.scales_rectangle.z != 0.0,
        environment.scales_rectangle.w != 0.0, environment.clamp_rectangle);
}

vec4 color_dodge(vec4 source, vec4 destination) {
    vec4 result = destination * (1.0 - source.a) +
                  source * (1.0 - destination.a);
    result.rgb += mix(vec3(source.a),
        destination.rgb * source.a * source.a /
            max(source.a - source.rgb, vec3(0.005)),
        step(vec3(0.005), source.a - source.rgb));
    result.a += destination.a * source.a;
    result.rgb = min(result.rgb, vec3(result.a));
    return result;
}

vec4 apply_fragment_operation(int operation, vec4 source, vec4 destination) {
    if (operation == FRAGMENT_ADDITIVE_SOURCE_OVER) {
        vec4 result = destination * (1.0 - source.a) +
                      source * (1.0 - destination.a);
        result.rgb += destination.rgb * source.a +
                      source.rgb * destination.a;
        result.a += destination.a * source.a;
        return result;
    }
    if (operation == FRAGMENT_SCREEN)
        return destination * (1.0 - source.a) +
               source * (1.0 - destination.a) + destination * source;
    if (operation == FRAGMENT_DARKEN) {
        vec4 result = destination * (1.0 - source.a) +
                      source * (1.0 - destination.a);
        result.rgb += min(destination.rgb * source.a,
                          source.rgb * destination.a);
        result.a += destination.a * source.a;
        return result;
    }
    if (operation == FRAGMENT_OVERLAY) {
        vec4 result = destination * (1.0 - source.a) +
                      source * (1.0 - destination.a);
        result.rgb += mix(2.0 * destination.rgb * source.rgb,
            2.0 * (source.rgb * destination.a +
                   destination.rgb * (source.a - source.rgb)) -
                source.a * destination.a,
            step(0.5 * destination.a, destination.rgb));
        result.a += destination.a * source.a;
        return result;
    }
    if (operation == FRAGMENT_LINEAR_LIGHT) {
        vec4 result = destination * (1.0 - source.a) +
                      source * (1.0 - destination.a);
        result.rgb += destination.rgb * source.a -
                      destination.a * (source.a - 2.0 * source.rgb);
        result.a += destination.a * source.a;
        result.rgb = min(result.rgb, vec3(result.a));
        return result;
    }
    if (operation == FRAGMENT_COLOR_DODGE)
        return color_dodge(source, destination);
    if (operation == FRAGMENT_COLOR_DODGE_THEN_INVERSE_LUMINANCE) {
        destination = color_dodge(source * fixed_state.units[0].color, destination);
        source *= fixed_state.units[1].color;
        operation = FRAGMENT_INVERSE_LUMINANCE_SOURCE_OVER;
    }
    if (operation == FRAGMENT_COLOR_BURN) {
        vec4 result = destination * (1.0 - source.a) +
                      source * (1.0 - destination.a);
        result.rgb += step(vec3(0.005), source.rgb) *
                      (destination.a * source.a -
                       source.a * source.a *
                           (destination.a - destination.rgb) /
                           max(source.rgb, vec3(0.005)));
        result.a += destination.a * source.a;
        result.rgb = min(result.rgb, vec3(result.a));
        return result;
    }
    if (operation == FRAGMENT_LUMINANCE_SOURCE_OVER ||
        operation == FRAGMENT_INVERSE_LUMINANCE_SOURCE_OVER) {
        float luminance = dot(destination.rgb, vec3(0.2125, 0.7154, 0.0721));
        float intensity = operation == FRAGMENT_INVERSE_LUMINANCE_SOURCE_OVER
                              ? 1.0 - luminance
                              : luminance;
        float squared = intensity * intensity;
        source *= squared * squared;
        return destination * (1.0 - source.a) + source;
    }
    vec4 result = source + destination;
    result.rgb = result.a - result.rgb;
    result = clamp(result, 0.0, 1.0);
    result.rgb = result.a - result.rgb;
    return result;
}

vec4 apply_filter() {
    int operation = fixed_state.filter_flags.x;
    int unit = fixed_state.filter_flags.y;
    if (operation == 1) {
        vec4 result = vec4(0.0);
        for (int tap = 0; tap < fixed_state.filter_flags.z; ++tap) {
            vec4 parameters = fixed_state.filter_taps[tap];
            result += sample_unit_offset(unit, parameters.xy) * parameters.z;
        }
        return result;
    }
    vec4 sampled = sample_unit_offset(unit, vec2(0.0));
    if (operation == 2) {
        return mat4(fixed_state.filter_color_columns[0],
            fixed_state.filter_color_columns[1],
            fixed_state.filter_color_columns[2],
            fixed_state.filter_color_columns[3]) * sampled;
    }
    if (operation == 4) {
        return sampled.a > 0.0 ?
            vec4(sampled.rgb / sampled.a, 1.0) : vec4(0.0);
    }
    if (operation == 5) {
        return primary_color + sampled * (1.0 - primary_color.a);
    }
    float luminance = dot(sampled.rgb, vec3(.2125, .7154, .0721));
    return vec4(sampled.rgb, luminance * luminance);
}

bool alpha_passes(float alpha) {
    int function = fixed_state.alpha_function;
    if (function == GL_ALWAYS) return true;
    int value = int(floor(clamp(alpha, 0.0, 1.0) * 255.0 + 0.5));
    int reference = fixed_state.alpha_reference;
    if (function == GL_LESS) return value < reference;
    if (function == GL_EQUAL) return value == reference;
    if (function == GL_LEQUAL) return value <= reference;
    if (function == GL_GREATER) return value > reference;
    if (function == GL_NOTEQUAL) return value != reference;
    if (function == GL_GEQUAL) return value >= reference;
    return false;
}

bool apply_stage(int unit, bool destination_operation, int destination_unit) {
    if (simple_texture) return unit < simple_units;
    return !destination_operation || destination_unit != unit;
}

void main() {
    if (!simple_texture && fixed_state.filter_flags.x != 0) {
        output_color = clamp(apply_filter(), 0.0, 1.0);
        return;
    }
    int operation = simple_texture ? 0 : fixed_state.target_flags.y;
    int destination_unit = fixed_state.target_flags.z;
    bool destination_operation = operation == FRAGMENT_COLOR_DODGE ||
                                 operation == FRAGMENT_COLOR_DODGE_THEN_INVERSE_LUMINANCE ||
                                 operation == FRAGMENT_PLUS_LIGHTER ||
                                 operation == FRAGMENT_LUMINANCE_SOURCE_OVER ||
                                 operation == FRAGMENT_SCREEN ||
                                 operation == FRAGMENT_LINEAR_LIGHT ||
                                 operation == FRAGMENT_DARKEN ||
                                 operation == FRAGMENT_OVERLAY ||
                                 operation == FRAGMENT_COLOR_BURN ||
                                 operation == FRAGMENT_ADDITIVE_SOURCE_OVER ||
                                 operation ==
                                     FRAGMENT_INVERSE_LUMINANCE_SOURCE_OVER;
    vec4 result = primary_color;
    if (apply_stage(0, destination_operation, destination_unit)) {
        result = apply_unit(0, image0,
            fixed_state.units[0].mode_combine_enabled.w > 1 ?
                projected_texture0 : texture0,
            result);
    }
    if (apply_stage(1, destination_operation, destination_unit)) {
        result = apply_unit(1, image1,
            fixed_state.units[1].mode_combine_enabled.w > 1 ?
                projected_texture1 : texture1,
            result);
    }
    if (apply_stage(2, destination_operation, destination_unit)) {
        result = apply_unit(2, image2,
            fixed_state.units[2].mode_combine_enabled.w > 1 ?
                projected_texture2 : texture2,
            result);
    }
    if (apply_stage(3, destination_operation, destination_unit)) {
        result = apply_unit(3, image3,
            fixed_state.units[3].mode_combine_enabled.w > 1 ?
                projected_texture3 : texture3,
            result);
    }
    if (destination_operation) {
        result = apply_fragment_operation(
            operation, result, sample_unit_offset(destination_unit, vec2(0.0)));
    }
    if (!simple_texture && !alpha_passes(result.a)) discard;
    if (fixed_state.target_flags.x != 0) result.rgb *= result.a;
    output_color = clamp(result, 0.0, 1.0);
}
