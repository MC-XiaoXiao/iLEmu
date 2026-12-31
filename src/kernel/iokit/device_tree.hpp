// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <vector>

namespace ilemu {

struct KernelSharedState;

namespace kernel_iokit {

    // The caller holds KernelSharedState::mach_mutex.
    [[nodiscard]] std::vector<std::byte> virtual_chip_id(
        const KernelSharedState& state);
    void publish_firmware_device_tree_locked(
        KernelSharedState& state, const std::filesystem::path& rootfs);
    [[nodiscard]] std::uint32_t find_registry_path_locked(
        const KernelSharedState& state, std::string_view path);

} // namespace kernel_iokit
} // namespace ilemu
