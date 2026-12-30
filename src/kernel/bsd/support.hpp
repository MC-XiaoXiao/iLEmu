// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Declare shared BSD dispatch helpers for filesystem and descriptor
// operations.

#pragma once

#include "filesystem/hfs_metadata.hpp"
#include "foundation/rootfs_path_resolver.hpp"
#include "foundation/virtual_clock.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace ilemu::bsd_support {

[[nodiscard]] bool is_virtual_character_device(std::string_view descriptor_kind);
[[nodiscard]] std::filesystem::path resolve_guest_path(
    const RootfsPathResolver& resolver, const std::filesystem::path& directory,
    std::string_view path, bool follow_final_symlink);

inline constexpr std::uint32_t carry_flag = 1U << 29U;
inline constexpr std::uint32_t bad_file_descriptor = 9;
inline constexpr std::uint32_t bad_address = 14;
inline constexpr std::uint32_t invalid_argument = 22;
inline constexpr std::uint32_t would_block = 35;
inline constexpr std::uint32_t operation_in_progress = 36;
inline constexpr std::uint32_t address_in_use = 48;
inline constexpr std::uint32_t already_connected = 56;
inline constexpr std::uint32_t not_connected = 57;
inline constexpr std::uint32_t connection_refused = 61;
inline constexpr std::uint32_t not_implemented = 78;
inline constexpr std::uint32_t maximum_socket_address_size = 255;
inline constexpr std::size_t maximum_io = 16U * 1024U * 1024U;

inline std::array<std::uint32_t, 2> get_time_of_day(const VirtualClock& clock)
{
    const auto wall_time = clock.wall_time();
    return { static_cast<std::uint32_t>(wall_time / 1'000'000'000ULL),
        static_cast<std::uint32_t>((wall_time / 1'000ULL) % 1'000'000ULL) };
}

[[nodiscard]] hfs::Timestamp guest_filesystem_timestamp(
    const VirtualClock& clock);

[[nodiscard]] std::uint32_t darwin_filesystem_error(
    const std::error_code& error, std::uint32_t fallback = 5U);

[[nodiscard]] std::string format_payload_prefix(
    std::span<const std::byte> bytes);

} // namespace ilemu::bsd_support
