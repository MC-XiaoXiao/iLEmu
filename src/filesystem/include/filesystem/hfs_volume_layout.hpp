// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Discover guest HFS mount identities and geometry from the firmware
// filesystem.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "filesystem/hfs_metadata.hpp"
#include "filesystem/hfs_quota.hpp"

namespace ilemu::hfs {

// XNU uses this wire layout for statfs64 on both ILP32 and LP64.
[[nodiscard]] std::array<std::byte, 2168> pack_statfs64(
    const VolumeMetadata& volume);

// Guest-visible HFS volumes discovered from the firmware's own fstab. This
// keeps partition identity in the filesystem layer and avoids leaking host
// filesystem geometry through statfs/getattrlist.
class VolumeLayout {
public:
    VolumeLayout(std::filesystem::path rootfs, std::uint64_t storage_bytes);

    // The directory backend has no HFS allocation/catalog blocks. Expose its
    // volume header for native filesystem identification and quick checks;
    // requests for on-disk file records remain unsupported.
    [[nodiscard]] static std::optional<std::vector<std::byte>> read_device(
        const VolumeMetadata& volume, std::uint64_t offset, std::size_t size);
    [[nodiscard]] static std::uint64_t device_size(const VolumeMetadata& volume);
    [[nodiscard]] std::optional<VolumeMetadata> for_guest_path(
        std::string_view path) const;
    [[nodiscard]] VolumeMetadata volume_for_path(std::string_view path) const
    {
        // Construction always installs a root volume.
        return for_guest_path(path).value();
    }
    [[nodiscard]] VolumeMetadata for_host_path(
        const std::filesystem::path& path) const;
    [[nodiscard]] VolumeMetadata for_mounted_device(
        std::string_view device) const;
    [[nodiscard]] const VolumeMetadata* find_device(std::string_view device) const;
    [[nodiscard]] const VolumeMetadata* find_filesystem(
        std::uint32_t device, std::uint32_t type) const;
    [[nodiscard]] bool is_mount_root(std::string_view path) const;
    // Host namespace work keeps its own volume records while sharing the
    // quota ledger, whose updates are serialized internally.
    [[nodiscard]] VolumeLayout snapshot() const
    {
        auto result = *this;
        result.volumes_ = std::make_shared<std::vector<VolumeMetadata>>(*volumes_);
        return result;
    }
    [[nodiscard]] std::span<const VolumeMetadata> volumes() const
    {
        return *volumes_;
    }
    Quotas quotas;

private:
    std::filesystem::path rootfs_;
    std::shared_ptr<std::vector<VolumeMetadata>> volumes_ {
        std::make_shared<std::vector<VolumeMetadata>>() };
};

} // namespace ilemu::hfs
