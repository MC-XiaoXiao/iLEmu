// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace ilemu::bsd {

inline constexpr std::size_t fsevent_type_count = 13;
inline constexpr std::uint32_t fsevents_node_mode = 0020644U;
inline constexpr std::string_view fsevents_device_path = "/dev/fsevents";

enum class FseventType : std::uint32_t {
    CreateFile = 0,
    Delete = 1,
    StatChanged = 2,
    Rename = 3,
    ContentModified = 4,
    CreateDirectory = 7,
    ChangeOwner = 8,
    SetAttribute = 9,
    RemoveAttribute = 10,
    EventsDropped = 999,
};

struct FseventVnode {
    std::string path;
    std::uint64_t inode;
    std::uint32_t device;
    std::uint32_t mode;
    std::uint32_t uid;
    std::uint32_t gid;
};

struct Fsevent {
    FseventType type;
    std::uint32_t pid;
    std::uint64_t time;
    FseventVnode vnode;
    std::optional<FseventVnode> destination;
};

// All operations are serialized with KernelSharedState::filesystem_mutex.
struct FseventWatch {
    struct QueueEntry {
        std::shared_ptr<const Fsevent> event;
        bool combined {};
    };
    std::array<bool, fsevent_type_count> report {};
    std::set<std::uint32_t> excluded_devices;
    std::deque<QueueEntry> queue;
    std::uint64_t max_event_id {};
    std::uint64_t generation {};
    std::size_t capacity {};
    bool compact {};
    bool extended {};
    bool dropped {};
    bool system_service {};
    std::optional<std::pair<std::uint32_t, std::uint32_t>> reader;
};

} // namespace ilemu::bsd
