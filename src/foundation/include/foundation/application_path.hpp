// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Classify system and data-volume application bundle paths.

#pragma once

#include <array>
#include <cstddef>
#include <string_view>

namespace ilemu {

// SpringBoard system applications live directly under /Applications on the
// early firmware images. MobileInstallation places user applications below
// the writable data volume, using either the historical /var alias or its
// canonical /private/var spelling. Keep this boundary in one place so every
// UI/graphics/lifecycle service treats an installed application uniformly.
inline constexpr std::array<std::string_view, 3> application_path_prefixes {
    "/Applications/", "/var/mobile/Applications/",
    "/private/var/mobile/Applications/"
};

[[nodiscard]] constexpr bool is_application_path(std::string_view path)
{
    for (const auto prefix : application_path_prefixes) {
        if (path.starts_with(prefix))
            return true;
    }
    return false;
}

[[nodiscard]] constexpr bool is_application_executable_path(
    std::string_view path)
{
    if (!is_application_path(path))
        return false;
    // An iOS application's executable is at the top of its .app bundle.
    // Embedded extensions, frameworks and helpers belong to that installation
    // but are not the containing application's fullscreen/event-route owner.
    const auto bundle = path.find(".app/");
    return bundle != std::string_view::npos && bundle + 5U < path.size() &&
           path.find('/', bundle + 5U) == std::string_view::npos;
}

[[nodiscard]] constexpr bool is_container_uuid(std::string_view value)
{
    if (value.size() != 36U)
        return false;
    for (std::size_t index = 0; index < value.size(); ++index) {
        const auto character = value[index];
        if (index == 8U || index == 13U || index == 18U || index == 23U) {
            if (character != '-')
                return false;
        } else if (std::string_view { "0123456789abcdefABCDEF" }.find(
                       character) == std::string_view::npos) {
            return false;
        }
    }
    return true;
}

// MobileContainerManager separates installed bundles and writable data
// starting with iOS 8. A group directory is not an application's home.
[[nodiscard]] constexpr bool is_application_data_container(std::string_view path)
{
    if (path.starts_with("/private/"))
        path.remove_prefix(std::string_view { "/private" }.size());
    constexpr std::string_view roots[] {
        "/var/mobile/Containers/Data/Application/",
        "/var/mobile/Containers/Data/PluginKitPlugin/"
    };
    for (const auto root : roots) {
        if (path.starts_with(root))
            return is_container_uuid(path.substr(root.size()));
    }
    return false;
}

// The setup assistant is a system-owned display client during foreground
// handoff, before SpringBoard has published its replacement scene.
[[nodiscard]] constexpr bool is_setup_assistant_executable_path(
    std::string_view path)
{
    return path == "/Applications/Setup.app/Setup";
}

} // namespace ilemu
