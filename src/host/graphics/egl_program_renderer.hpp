// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "graphics/gles_program_renderer.hpp"

namespace ilemu {
[[nodiscard]] std::unique_ptr<GlesProgramRenderer> create_egl_program_renderer(
    std::string* error);
}
