// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "foundation/battery_input.hpp"
#include <memory>

namespace ilemu {
std::shared_ptr<BatteryInput> android_battery();
}
