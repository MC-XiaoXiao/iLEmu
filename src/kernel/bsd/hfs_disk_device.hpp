// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>

namespace ilemu::bsd::hfs_disk {

inline constexpr std::uint32_t sector_size = 512;
inline constexpr std::uint32_t node_mode = 0640;
inline constexpr std::uint32_t device_major = 14;

struct Partition {
    std::uint32_t minor;
    bool character;

    [[nodiscard]] std::uint32_t device() const
    {
        return (device_major << 24U) | minor;
    }

    [[nodiscard]] std::string_view block_name() const
    {
        return minor == 1U ? "/dev/disk0s1" : "/dev/disk0s2";
    }

    [[nodiscard]] std::filesystem::path backing(
        const std::filesystem::path& rootfs) const
    {
        return rootfs.parent_path() / "firmware" /
               (minor == 1U ? "system.hfsx" : "data-partition.hfsplus");
    }
};

[[nodiscard]] inline std::optional<Partition> partition(std::string_view name)
{
    if (name == "/dev/disk0s1" || name == "/dev/rdisk0s1")
        return Partition { 1U, name.starts_with("/dev/r") };
    if (name == "/dev/disk0s2" || name == "/dev/rdisk0s2")
        return Partition { 2U, name.starts_with("/dev/r") };
    return std::nullopt;
}

} // namespace ilemu::bsd::hfs_disk
