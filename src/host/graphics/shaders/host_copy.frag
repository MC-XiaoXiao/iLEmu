// SPDX-License-Identifier: GPL-3.0-or-later
#version 450

// Host copies modulate one RGBA texture. Subrectangles use texel
// coordinates and must be clamped before normalization.
layout(push_constant) uniform Source {
    vec4 bounds;
} source;
layout(binding = 1) uniform sampler2D image0;
layout(location = 0) in vec4 primary_color;
layout(location = 1) in vec2 texture0;
layout(location = 0) out vec4 output_color;

void main() {
    vec2 coordinate = texture0;
    if (source.bounds.x >= 0.0) {
        coordinate = clamp(coordinate, source.bounds.xy, source.bounds.zw);
        coordinate /= vec2(textureSize(image0, 0));
    }
    output_color = clamp(primary_color * texture(image0, coordinate), 0.0, 1.0);
}
