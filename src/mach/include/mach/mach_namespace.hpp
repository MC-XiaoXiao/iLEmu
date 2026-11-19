// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage task-local Mach names, rights and user-reference counts.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/ipc/ipc_entry.h
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/ipc/ipc_space.h

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ilemu::xnu::ipc {

using TaskId = std::uint32_t;
using MachName = std::uint32_t;
using MachObject = std::uint32_t;
using MachTypeMask = std::uint32_t;

inline constexpr MachName null_name = 0;
inline constexpr MachName dead_name = 0xffff'ffffU;
// Darwin user locks reserve the low two bits of a thread port name.
// ipc_entry.h advances generations by four so those bits remain 3.
inline constexpr MachName first_dynamic_name = 0x0001'0003U;
// XNU stores ipc_entry user references in a 16-bit field. A live send
// right reserves the all-ones value for dead-name conversion.
inline constexpr std::uint32_t maximum_user_references = 0xffffU;
inline constexpr std::uint32_t maximum_send_user_references =
    maximum_user_references - 1U;

enum class Right : std::uint32_t {
    Send = 0,
    Receive = 1,
    SendOnce = 2,
    PortSet = 3,
    DeadName = 4,
};

[[nodiscard]] constexpr MachTypeMask type_mask(Right right)
{
    return 1U << (static_cast<std::uint32_t>(right) + 16U);
}

struct NameEntry {
    MachObject object { };
    MachTypeMask type { };
    std::array<std::uint32_t, 5> user_references { };
};

struct NamedEntry {
    TaskId task { };
    MachName name { };
    NameEntry entry;
};

// Models the ipc_space/ipc_entry boundary from XNU. A Mach name is only
// meaningful in one task; queues and receive ownership use the separate port
// object identifier.
class MachNamespaceTable {
    struct Space;

public:
    class LockedSpace {
    public:
        LockedSpace(LockedSpace&&) = default;
        LockedSpace& operator=(LockedSpace&& other) noexcept;
        [[nodiscard]] explicit operator bool() const;
        [[nodiscard]] TaskId task() const { return task_; }

        bool install(MachName name, MachObject object, MachTypeMask type,
            std::uint32_t user_references = 1);
        [[nodiscard]] std::optional<MachName> allocate(
            MachObject object, MachTypeMask type);
        [[nodiscard]] std::optional<MachName> copyout(
            MachObject object, MachTypeMask type);
        [[nodiscard]] std::optional<MachName> copyout_at_name(
            MachObject object, MachTypeMask type, MachName preferred_name);
        [[nodiscard]] std::optional<NameEntry> lookup(MachName name) const;
        [[nodiscard]] std::optional<MachObject> resolve(MachName name) const;
        [[nodiscard]] std::optional<MachName> name_for(MachObject object) const;
        [[nodiscard]] std::optional<MachName> name_for(
            MachObject object, Right right) const;
        [[nodiscard]] std::optional<MachTypeMask> type(MachName name) const;
        [[nodiscard]] bool owns_right(MachObject object, Right right) const;
        [[nodiscard]] std::vector<NamedEntry> entries() const;
        [[nodiscard]] bool contains(MachName name) const;
        [[nodiscard]] std::size_t right_reference_count(
            MachObject object, Right right) const;
        [[nodiscard]] std::optional<std::uint32_t> user_references(
            MachName name, Right right) const;
        bool rename(MachName old_name, MachName new_name);
        bool modify_references(MachName name, Right right, std::int32_t delta);
        [[nodiscard]] std::optional<NameEntry> destroy_name(MachName name);
        [[nodiscard]] std::vector<NamedEntry> mark_object_dead(MachObject object);
        bool remove_type(MachName name, MachTypeMask type);
        bool deallocate(MachName name);

    private:
        friend class MachNamespaceTable;
        LockedSpace(TaskId task, std::shared_ptr<Space> space);
        TaskId task_;
        std::shared_ptr<Space> space_;
        std::unique_lock<std::mutex> lock_;
    };

    [[nodiscard]] LockedSpace lock(TaskId task) const;
    [[nodiscard]] std::vector<LockedSpace> lock(std::span<const TaskId> tasks) const;
    void create_task(TaskId task);
    void destroy_task(TaskId task);

    bool install(TaskId task, MachName name, MachObject object,
        MachTypeMask type, std::uint32_t user_references = 1);
    [[nodiscard]] std::optional<MachName> allocate(
        TaskId task, MachObject object, MachTypeMask type);
    [[nodiscard]] std::optional<MachName> copyout(
        TaskId task, MachObject object, MachTypeMask type);
    // Used only when an ABI explicitly restores a task-local name, such as a
    // forked task inheriting the userspace bootstrap_port variable. Generic
    // right copyout must never use a global MachObject as a preferred name.
    [[nodiscard]] std::optional<MachName> copyout_at_name(TaskId task,
        MachObject object, MachTypeMask type, MachName preferred_name);

    [[nodiscard]] std::optional<NameEntry> lookup(
        TaskId task, MachName name) const;
    [[nodiscard]] std::optional<MachObject> resolve(
        TaskId task, MachName name) const;
    [[nodiscard]] std::optional<MachName> name_for(
        TaskId task, MachObject object) const;
    [[nodiscard]] std::optional<MachName> name_for(
        TaskId task, MachObject object, Right right) const;
    [[nodiscard]] std::optional<MachTypeMask> type(
        TaskId task, MachName name) const;
    [[nodiscard]] bool owns_right(
        TaskId task, MachObject object, Right right) const;
    [[nodiscard]] std::vector<NamedEntry> entries(TaskId task) const;
    [[nodiscard]] bool contains_task(TaskId task) const;
    [[nodiscard]] bool contains(TaskId task, MachName name) const;
    [[nodiscard]] std::size_t right_reference_count(
        MachObject object, Right right) const;
    [[nodiscard]] std::optional<std::uint32_t> user_references(
        TaskId task, MachName name, Right right) const;
    bool rename(TaskId task, MachName old_name, MachName new_name);
    bool modify_references(
        TaskId task, MachName name, Right right, std::int32_t delta);
    [[nodiscard]] std::optional<NameEntry> destroy_name(
        TaskId task, MachName name);
    [[nodiscard]] std::vector<NamedEntry> mark_object_dead(MachObject object);
    bool remove_type(TaskId task, MachName name, MachTypeMask type);
    bool deallocate(TaskId task, MachName name);

private:
    struct ObjectNames {
        std::vector<MachName> names;
        MachTypeMask rights { };
    };

    struct Space {
        struct Slot {
            NameEntry entry;
            std::uint8_t generation { 3U };
            std::optional<std::size_t> free_position;
        };
        std::mutex mutex;
        bool active { true };
        std::uint32_t next_index { first_dynamic_name >> 8U };
        std::size_t entry_count {};
        std::vector<Slot> entries;
        std::vector<std::uint32_t> free_indices;
        // Most ipc objects have one name in a task, but aliases are legal. Keep
        // the names sorted so name_for/copyout preserve the same lowest-name
        // result as namespace enumeration without scanning the name table.
        // Union of alias rights, maintained at namespace mutations, avoids
        // re-reading every ipc_entry for blocked receive capability checks.
        std::unordered_map<MachObject, ObjectNames> names_by_object;
    };

    static NameEntry* find_entry(Space& space, MachName name);
    static const NameEntry* find_entry(const Space& space, MachName name);
    static bool index_occupied(const Space& space, MachName name);
    static void insert_entry(Space& space, MachName name, NameEntry entry);
    static void erase_entry(Space& space, MachName name);
    static void index_name(Space& space, MachObject object, MachName name);
    static void unindex_name(Space& space, MachObject object, MachName name);
    static void refresh_indexed_rights(Space& space, MachObject object);
    [[nodiscard]] static const std::vector<MachName>* indexed_names(
        const Space& space, MachObject object);
    [[nodiscard]] static bool valid_name(MachName name);
    using SpaceHandle = std::pair<TaskId, std::shared_ptr<Space>>;
    [[nodiscard]] std::vector<SpaceHandle> spaces_snapshot() const;
    mutable std::mutex registry_mutex_;
    std::unordered_map<TaskId, std::shared_ptr<Space>> spaces_;
};

} // namespace ilemu::xnu::ipc
