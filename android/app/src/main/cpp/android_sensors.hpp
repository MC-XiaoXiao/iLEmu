// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "foundation/sensor_input.hpp"
#include <memory>

namespace ilemu {
std::shared_ptr<SensorInput> android_sensors();
}
