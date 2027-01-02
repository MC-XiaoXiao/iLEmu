// SPDX-License-Identifier: GPL-3.0-or-later
//
// Report the selected firmware ABI and device capabilities from the
// CLI.

#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace ilemu {

class Output;

void inspect_abi(const std::optional<std::filesystem::path>& rootfs,
    const std::optional<std::string>& ios_build, Output& output,
    bool all = false);

} // namespace ilemu
