// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>

namespace ilemu {
struct DeviceModel;

namespace kernel_bsd::platform {

[[nodiscard]] std::array<std::byte, 16> uuid(const DeviceModel& profile);

} // namespace kernel_bsd::platform
} // namespace ilemu
