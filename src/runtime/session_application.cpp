/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "runtime/application_installation.hpp"

#include <algorithm>

#include "foundation/output.hpp"
#include "process.hpp"

namespace ilemu::runtime_detail {

void install_session_application(
    const std::shared_ptr<ApplicationInstallRequest>& request,
    const std::filesystem::path& rootfs, DarwinVersion version,
    ArmArchitectureVersion architecture,
    std::span<const std::unique_ptr<Runtime>> runtimes, Output& output)
{
    using Status = ApplicationInstallStatus;
    if (!request)
        return;
    const std::lock_guard lock { request->mutex };
    if (request->expired)
        return;
    if (!supports_application_installation(version, architecture)) {
        request->result.set_value(Status::Unsupported);
        return;
    }

    const auto owner = std::ranges::find_if(runtimes, [](const auto& runtime) {
        return runtime && runtime->kernel->can_register_application();
    });
    if (owner == runtimes.end()) {
        request->result.set_value(Status::NotReady);
        return;
    }

    try {
        auto& kernel = *(*owner)->kernel;
        const auto processes = kernel.process_snapshots();
        const auto running = [&](std::string_view path) {
            return std::ranges::any_of(processes, [path](const auto& process) {
                std::string_view executable = process.executable_path;
                if (executable.starts_with("/private/"))
                    executable.remove_prefix(
                        std::string_view { "/private" }.size());
                return !process.exited && executable.starts_with(path) &&
                       executable.substr(path.size()).starts_with('/');
            });
        };
        const auto app = install_application_bundle(
            rootfs, request->stage, version, architecture, running);
        if (app.status != Status::Installed) {
            output.marker("[install] rejected status=" +
                          std::to_string(static_cast<int>(app.status)));
            request->result.set_value(app.status);
            return;
        }

        request->published = true;
        output.marker("[install] published " + app.path);
        const auto registered = [request, &output](bool success) {
            output.marker(success ? "[install] registered"
                                  : "[install] registration failed");
            request->result.set_value(
                success ? Status::Installed : Status::RegistrationFailed);
        };
        if (!kernel.register_installed_application(app, registered))
            registered(false);
    } catch (const std::exception& error) {
        output.marker(std::string { "[install] " } + error.what());
        request->result.set_value(request->published
                                      ? Status::RegistrationFailed
                                      : Status::StorageError);
    }
}

} // namespace ilemu::runtime_detail
