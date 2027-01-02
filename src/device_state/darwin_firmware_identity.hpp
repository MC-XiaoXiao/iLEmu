// SPDX-License-Identifier: GPL-3.0-or-later
//
// Read firmware metadata used to identify the guest Darwin
// environment.

#pragma once

#include <filesystem>
#include <string>

namespace ilemu {

[[nodiscard]] std::string read_darwin_build_version(
    const std::filesystem::path& rootfs);

} // namespace ilemu
