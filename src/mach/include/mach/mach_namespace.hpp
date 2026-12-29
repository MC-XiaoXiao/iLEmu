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
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ilemu::xnu::ipc {

using TaskId = std::uint32_t;
using MachName = std::uint32_t;
using MachObject = std::uint32_t;
using MachTypeMask = std::uint32_t;

inline constexpr MachName null_name = 0;
inline constexpr MachName dead_name = 0xffff'ffffU;
// Darwin's user-space lock encodings reserve the low two bits of a thread's
// Mach port name. Keep dynamic names in generation 3, like the initial
// thread-self name, so both unfair locks and libdispatch queue ownership can
// compare the unmasked thread identity.
inline constexpr MachName first_dynamic_name = 0x0001'0003U;
inline constexpr MachName name_index_stride = 0x100U;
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
// object identifier. Callers serialize access with
// KernelSharedState::mach_mutex.
class MachNamespaceTable {
public:
    MachNamespaceTable() = default;
    MachNamespaceTable(const MachNamespaceTable&) = delete;
    MachNamespaceTable& operator=(const MachNamespaceTable&) = delete;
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
    [[nodiscard]] std::optional<MachName> receive_name_for(TaskId task, MachObject object) const;
    [[nodiscard]] std::optional<MachName> name_for(
        TaskId task, MachObject object) const;
    [[nodiscard]] std::optional<MachName> name_for(
        TaskId task, MachObject object, Right right) const;
    [[nodiscard]] std::optional<MachTypeMask> type(
        TaskId task, MachName name) const;
    [[nodiscard]] bool owns_right(
        TaskId task, MachObject object, Right right) const;
    [[nodiscard]] std::vector<NamedEntry> entries(TaskId task) const;
    [[nodiscard]] std::uint64_t generation(TaskId task) const
    {
        const auto* space = find_space(task);
        return space ? space->generation : 0;
    }
    [[nodiscard]] bool contains_task(TaskId task) const;
    [[nodiscard]] bool contains(TaskId task, MachName name) const;
    [[nodiscard]] bool has_send_rights(MachObject object) const
    {
        return send_spaces_.contains(object);
    }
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
    // Store a singleton inline. Only aliases need a contiguous sorted array.
    struct Ids {
        std::uint32_t first {};
        std::unique_ptr<std::vector<std::uint32_t>> many;
        std::span<const std::uint32_t> values() const
        {
            if (many)
                return *many;
            return { &first, 1 };
        }
        void insert(std::uint32_t id);
        bool remove(std::uint32_t id);
    };
    struct ObjectNames {
        Ids names;
        MachTypeMask rights { };
    };

    struct Space {
        TaskId task { };
        std::uint64_t generation { 1 };
        void note_topology_change() { ++generation; }
        MachName next_name { first_dynamic_name };
        using Entries = std::unordered_map<MachName, NameEntry>;
        Entries entries;
        // Node addresses survive rehash and in-place rights/uref changes.
        // Only erase_entry retires a published node. Never cache misses.
        struct LookupCacheSlot {
            MachName name {};
            const NameEntry* entry {};
        };
        mutable std::array<LookupCacheSlot, 64> lookup_cache {};
        LookupCacheSlot& slot_for(MachName name) const
        {
            return lookup_cache[((name >> 8U) ^ name) & (lookup_cache.size() - 1)];
        }
        void erase_entry(Entries::iterator entry);
        // Most ipc objects have one name in a task, but aliases are legal. Keep
        // the names sorted so name_for/copyout preserve the same lowest-name
        // result as namespace enumeration without scanning the name table.
        // Union of alias rights, maintained at namespace mutations, avoids
        // re-reading every ipc_entry for blocked receive capability checks.
        std::unordered_map<MachObject, ObjectNames> names_by_object;
        // Direct receives check ownership, then translate the same object.
        mutable MachObject last_object {};
        mutable const ObjectNames* last_names {};
        const ObjectNames* find_object(MachObject object) const;
    };

    const NameEntry* find_entry(TaskId task, MachName name) const;
    void index_name(Space& space, MachName name, const NameEntry& entry);
    void unindex_name(Space& space, MachObject object, MachName name);
    void refresh_indexed_rights(Space& space, MachObject object);
    [[nodiscard]] static std::span<const MachName> indexed_names(
        const Space& space, MachObject object);
    [[nodiscard]] static bool valid_name(MachName name);
    void add_indexed_rights(TaskId task, ObjectNames& indexed, MachObject object, MachTypeMask type);
    void remove_send_space(MachObject object);
    // Serialized by mach_mutex. Rehash preserves element addresses. Entry values
    // are cached inside their owning space with the full task-local name.
    struct SpaceHint {
        TaskId task {};
        const Space* space {};
    };
    mutable std::array<SpaceHint, 256> hints_ {};
    Space& ensure_space(TaskId task);
    const Space* find_space(TaskId task) const;
    void unindex_task(MachObject object, TaskId task);
    std::unordered_map<TaskId, Space> spaces_;
    std::vector<Space*> fast_spaces_;
    std::unordered_map<MachObject, Ids> object_tasks_;
    void remove_sender(TaskId task, MachObject object);
    std::unordered_map<MachObject, std::unordered_set<TaskId>> send_or_send_once_spaces_;
    // Count spaces with at least one send alias, independent of urefs.
    std::unordered_map<MachObject, std::size_t> send_spaces_;
};

} // namespace ilemu::xnu::ipc
