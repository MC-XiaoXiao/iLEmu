/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <span>

#include "device_state/application_installation.hpp"

namespace ilemu {

// The frontend owns the temporary directory until the guest owner has either
// moved the bundle into the data volume or rejected the request.
struct ApplicationInstallRequest {
    std::mutex mutex;
    bool expired { };
    bool published { };
    std::filesystem::path stage;
    std::promise<ApplicationInstallStatus> result;
};

class Output;
namespace runtime_detail {
    struct Runtime;

    // Called only by the control owner between guest execution windows.
    void install_session_application(
        const std::shared_ptr<ApplicationInstallRequest>& request,
        const std::filesystem::path& rootfs, DarwinVersion version,
        ArmArchitectureVersion architecture,
        std::span<const std::unique_ptr<Runtime>> runtimes, Output& output);

} // namespace runtime_detail
} // namespace ilemu
