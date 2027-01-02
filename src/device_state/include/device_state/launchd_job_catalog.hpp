// SPDX-License-Identifier: GPL-3.0-or-later
//
// Index firmware launchd job declarations and their advertised Mach
// services.

#pragma once

#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <string_view>

namespace ilemu {

// Read-only view of launchd's firmware-owned provider declarations. It keeps
// bootstrap ownership derived from Program/ProgramArguments and MachServices
// instead of assigning service identities in the compatibility kernel.
class LaunchdJobCatalog {
public:
    [[nodiscard]] static LaunchdJobCatalog load(
        const std::filesystem::path& rootfs);

    [[nodiscard]] bool executable_provides_service(
        std::string_view executable, std::string_view service) const;

private:
    void add_job(const std::filesystem::path& path);
    std::map<std::string, std::set<std::string, std::less<>>, std::less<>>
        services_by_executable_;
};

} // namespace ilemu
