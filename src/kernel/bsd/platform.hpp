// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <array>
#include <cstddef>

namespace ilemu {
struct DeviceModel;

namespace kernel_bsd::platform {

[[nodiscard]] std::array<std::byte, 16> uuid(const DeviceModel& profile);

} // namespace kernel_bsd::platform
} // namespace ilemu
