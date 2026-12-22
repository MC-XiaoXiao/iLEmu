// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "media/core_media_hle.hpp"

namespace ilemu {
class UserlandHleRegistry;
void register_h264_encoder_hle(
    UserlandHleRegistry&, CoreMediaHle::CameraSource);
} // namespace ilemu
