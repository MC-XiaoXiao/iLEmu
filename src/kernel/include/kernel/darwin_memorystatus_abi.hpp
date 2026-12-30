// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// memorystatus_control wire values shared by Darwin ARM32 and ARM64.
// ARM32 priority properties align uint64_t to four bytes.
// https://github.com/apple-oss-distributions/xnu/blob/xnu-2422.1.72/bsd/sys/kern_memorystatus.h

#pragma once

#include <cstdint>

#include "foundation/darwin_version.hpp"

namespace ilemu::darwin::memorystatus {

inline constexpr std::uint32_t syscall_number = 440;
inline constexpr std::uint32_t get_priority_list = 1;
inline constexpr std::uint32_t set_priority_properties = 2;
// XNU 3789, bsd/sys/kern_memorystatus.h. Command 7 carries two
// (signed megabytes, unsigned attributes) pairs in active-first order.
inline constexpr std::uint32_t set_jetsam_high_water_mark = 5;
inline constexpr std::uint32_t set_jetsam_task_limit = 6;
inline constexpr std::uint32_t set_memlimit_properties = 7;
inline constexpr std::uint32_t memlimit_properties_size = 16;
inline constexpr std::uint32_t memlimit_attr_fatal = 1;
inline constexpr std::int32_t foreground_priority = 10;
inline constexpr std::uint32_t maximum_buffer_size = 65536;
inline constexpr std::uint32_t properties_size = 12;
inline constexpr std::uint32_t arm64_properties_size = 16;
inline constexpr std::uint32_t arm64_properties_user_data = 8;
inline constexpr std::uint32_t maximum_property_count = 2;
inline constexpr std::uint32_t priority_entry_size = 24;
inline constexpr std::uint32_t state_suspended = 0x01;
inline constexpr std::uint32_t state_tracked = 0x08;
inline constexpr std::uint32_t state_supports_idle_exit = 0x10;
inline constexpr std::uint32_t state_dirty = 0x20;
inline constexpr std::int32_t default_band = 18;
inline constexpr std::int32_t maximum_priority = 21;
inline constexpr std::int32_t idle_priority = 0;
inline constexpr std::int32_t deferred_idle_priority = 1;

struct MemoryLimit {
    std::int32_t megabytes { -1 };
    bool fatal { true };
};

struct MemoryLimits {
    MemoryLimit active;
    MemoryLimit inactive;
};

struct ProcessState {
    std::int32_t priority { -100 };
    std::uint64_t user_data { };
    MemoryLimits limits { };
};

[[nodiscard]] constexpr ProcessState initial_state(DarwinVersion version)
{
    return { (version >= DarwinGeneration::Ios7) ? default_band : -100, 0 };
}

} // namespace ilemu::darwin::memorystatus
