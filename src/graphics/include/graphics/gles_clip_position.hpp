// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <string_view>

namespace ilemu {

struct GlesClipPositionAttribute {
    std::string_view name;
    bool xy_only;
    bool matrix_position;
};

// Certify the attribute copied to gl_Position by a restricted ES 1.00
// vertex shader. The attribute name is a view into the supplied source.
[[nodiscard]] std::optional<GlesClipPositionAttribute> gles_clip_position_attribute(
    std::string_view vertex_source);

} // namespace ilemu
