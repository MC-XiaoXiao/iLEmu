// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string_view>
namespace ilemu {
class CameraInput;
class SensorInput;
class Output;
namespace runtime_detail {
    void camera_control(
        CameraInput& input, std::string_view command, Output& output);
    void sensor_control(
        SensorInput& input, std::string_view command, Output& output);
}
}
