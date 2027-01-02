// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>

namespace ilemu {

struct DeviceModel;
struct KernelSharedState;

void configure_kernel_display(KernelSharedState& state,
    const std::filesystem::path& rootfs, const DeviceModel& device);

} // namespace ilemu
