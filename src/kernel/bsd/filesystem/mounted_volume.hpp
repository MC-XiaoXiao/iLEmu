// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
#include "filesystem/hfs_volume_layout.hpp"
#include "kernel/kernel_shared_state.hpp"
#include <span>

namespace ilemu::kernel_bsd {

// The caller resolves symlinks according to the operation (stat follows its
// final component; lstat does not). Configured fstab volumes are not mounted
// until userland has successfully mounted them.
// Mount-table access is on the executor, or under filesystem_mutex when a
// final open-description release runs on another host thread.
inline const KernelSharedState::MountEntry* mounted_entry_for_host_path(
    const std::filesystem::path& root,
    std::span<const KernelSharedState::MountEntry> mounts,
    const std::filesystem::path& path)
{
    auto root_name = std::string_view { root.native() };
    auto path_name = std::string_view { path.native() };
    const auto standard = [](std::string_view value) {
        return value.find("//") == std::string_view::npos &&
            value.find("/./") == std::string_view::npos &&
            value.find("/../") == std::string_view::npos &&
            !value.ends_with("/.") && !value.ends_with("/..");
    };
    std::string normalized_root, normalized_path;
    if (!standard(root_name) || !standard(path_name)) {
        normalized_root = root.lexically_normal().generic_string();
        normalized_path = path.lexically_normal().generic_string();
        root_name = normalized_root;
        path_name = normalized_path;
    }
    while (root_name.size() > 1U && root_name.back() == '/')
        root_name.remove_suffix(1);
    std::string_view guest = "/";
    if (root_name == "/")
        guest = path_name;
    else if (path_name.starts_with(root_name) &&
        path_name.size() > root_name.size() && path_name[root_name.size()] == '/')
        guest = path_name.substr(root_name.size());
    const KernelSharedState::MountEntry* selected = nullptr;
    for (const auto& mount : mounts) {
        const auto& point = mount.path;
        if ((selected && point.size() <= selected->path.size()) ||
            !guest.starts_with(point))
            continue;
        if (point == "/" || guest.size() == point.size() || guest[point.size()] == '/')
            selected = &mount;
    }
    return selected;
}

inline const hfs::VolumeMetadata& mounted_volume_for_host_path(
    const hfs::VolumeLayout& volumes, const std::filesystem::path& root,
    std::span<const KernelSharedState::MountEntry> mounts,
    const std::filesystem::path& path)
{
    const auto* selected = mounted_entry_for_host_path(root, mounts, path);
    if (selected) {
        if (const auto* device = volumes.find_device(selected->source))
            return *device;
    }
    return volumes.for_guest_path(selected ? selected->path : "/");
}

inline void set_volume_identity(
    hfs::Metadata& metadata, const hfs::VolumeMetadata& volume)
{
    metadata.device_number = volume.device_number;
    metadata.filesystem_type = volume.filesystem_type;
}

inline bool matches_filesystem_id(
    const hfs::VolumeMetadata& volume, std::uint32_t device, std::uint32_t type)
{
    return volume.device_number == device && volume.filesystem_type == type;
}

inline const hfs::VolumeMetadata* mounted_volume_for_filesystem_id(
    const hfs::VolumeLayout& volumes,
    std::span<const KernelSharedState::MountEntry> mounts,
    std::uint32_t device, std::uint32_t type)
{
    for (const auto& mount : mounts) {
        const auto* source = volumes.find_device(mount.source);
        const auto& volume = source ? *source : volumes.for_guest_path(mount.path);
        if (matches_filesystem_id(volume, device, type))
            return &volume;
    }
    return nullptr;
}

} // namespace ilemu::kernel_bsd
