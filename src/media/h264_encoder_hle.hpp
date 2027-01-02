// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "media/core_media_hle.hpp"

namespace ilemu {
class UserlandHleRegistry;
void register_h264_encoder_hle(
    UserlandHleRegistry&, CoreMediaHle::CameraSource);
} // namespace ilemu
