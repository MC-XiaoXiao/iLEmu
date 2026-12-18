// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
#include "foundation/camera_input.hpp"

namespace ilemu {
std::shared_ptr<CameraInput> android_camera();
void enable_camera_microphone(bool permitted);
}
