/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

#include "foundation/arm_cpu_model.hpp"
#include "foundation/darwin_version.hpp"

namespace ilemu {

// Values are shared with the Android installer.
enum class ApplicationInstallStatus {
    Installed = 0,
    InvalidPackage = 1,
    Encrypted = 2,
    Incompatible = 3,
    Running = 4,
    NotReady = 5,
    Unsupported = 6,
    RegistrationFailed = 7,
    StorageError = 8,
    TooLarge = 9,
};

struct InstalledApplication {
    ApplicationInstallStatus status;
    std::string path;
    std::string identifier { };
};

[[nodiscard]] inline bool supports_application_installation(
    DarwinVersion version, ArmArchitectureVersion architecture)
{
    return version.known() && version >= DarwinGeneration::IphoneOs2 &&
           version < DarwinGeneration::Ios8 &&
           architecture != ArmArchitectureVersion::Armv8;
}

[[nodiscard]] InstalledApplication install_application_bundle(
    const std::filesystem::path& rootfs, const std::filesystem::path& stage,
    DarwinVersion version, ArmArchitectureVersion architecture,
    const std::function<bool(std::string_view)>& running);

} // namespace ilemu
