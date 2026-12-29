// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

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
