// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace ilemu {

// Only for ordinary absolute, following, read-only opens.
std::filesystem::path resolve_read_only_open(
    const std::filesystem::path& root, std::string_view path);
// Zero means the parent chain is outside the current directory watches.
std::uint64_t watched_parent_epoch(const std::filesystem::path& root,
    const std::filesystem::path& path, int fd = -1,
    std::uint64_t device = 0, std::uint64_t inode = 0);
void invalidate_open_paths();

// An open description owns its host fd until final close. Store its proof
// out of line so that even a large descriptor table has a fixed cache cost.
void bind_open_path(int fd, const std::filesystem::path& root,
    const std::filesystem::path& path, std::uint64_t device, std::uint64_t inode);
void forget_open_path(int fd);
std::optional<std::string> canonical_open_path(int fd,
    const std::filesystem::path& path,
    std::uint64_t device, std::uint64_t inode);

} // namespace ilemu
