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

#include "mach/receive_queue_generation.hpp"
#include <tsl/robin_map.h>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>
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
    struct Space;
    struct ObjectHash {
        std::size_t operator()(MachObject object) const noexcept
        {
            // Synthetic object IDs advance in steps of 0x100.
            return object ^ (object >> 8U);
        }
    };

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

    // Borrow only under mach_mutex. Mutating the space can rehash its
    // entries, and destroying the task invalidates the entire view.
    [[nodiscard]] const NameEntry* lookup_ptr(
        TaskId task, MachName name) const noexcept
    {
        return find_entry(task, name);
    }
    struct TaskLookup {
        [[nodiscard]] explicit operator bool() const noexcept
        {
            return space_ != nullptr;
        }
        [[nodiscard]] std::uint64_t generation() const noexcept
        {
            return space_ ? space_->generation : 0;
        }
        [[nodiscard]] const NameEntry* lookup_ptr(MachName name) const noexcept
        {
            return space_ ? space_->entries.find(name) : nullptr;
        }
        [[nodiscard]] bool owns_right(MachObject object, Right right) const
        {
            return space_ && (space_->rights_for(object) & type_mask(right)) != 0U;
        }
        // An unresolved knote cannot become ready until this space
        // changes. Arm a one-shot wake in the same serialized operation
        // as the failed lookup. The queue registry outlives all spaces.
        [[nodiscard]] MachObject watch_missing_names(ReceiveQueueGeneration& queues) const
        {
            if (!space_ || !space_->task)
                return 0;
            space_->name_wake = &queues;
            return space_->task;
        }
        [[nodiscard]] std::optional<MachName> name_for(MachObject object) const;

    private:
        friend class MachNamespaceTable;
        const Space* space_ { nullptr };
    };
    [[nodiscard]] TaskLookup task_lookup(TaskId task) const noexcept;
    // Avoid a second out-of-line lookup on the scheduler's dense PID path.
    [[nodiscard]] TaskLookup ipc_task(TaskId task) const noexcept
    {
        TaskLookup result;
        result.space_ = task < fast_spaces_.size() ? fast_spaces_[task] : find_space(task);
        return result;
    }
    // Lock-free reader stamp for observers outside mach_mutex. Each
    // mutation publishes a distinct value, even after task destruction.
    [[nodiscard]] std::uint64_t published_generation(TaskId task) const noexcept
    {
        return references_.published[task % references_.published.size()].load(std::memory_order_acquire);
    }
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
    // Under mach_mutex, borrow the same reverse index used by port death.
    // Filter the live union of aliases: an ordinary Send may survive the
    // last SendOnce, and in-flight or kernel tokens have no space at all.
    // The visitor must not mutate the namespace. Return false if truncated.
    template<class Visitor>
    bool visit_send_once_holders(MachObject object, std::size_t limit, Visitor&& visit) const
    {
        const auto found = send_or_send_once_spaces_.find(object);
        if (found == send_or_send_once_spaces_.end())
            return true;
        // A sole sending space with no ordinary Send necessarily holds
        // SendOnce. The live reverse index handles MOVE and copyout even
        // when the port's total number of tokens has not changed.
        if (limit && found->second.size() == 1 && !has_send_rights(object)) {
            visit(*found->second.begin());
            return true;
        }
        for (const auto task : found->second) {
            if (!limit)
                return false;
            --limit;
            if (ipc_task(task).owns_right(object, Right::SendOnce))
                visit(task);
        }
        return true;
    }
    // Includes alias changes, MOVE/copyout and task destruction, even
    // when the global port token count is unchanged. Zero means no names.
    [[nodiscard]] std::uint64_t rights_revision(MachObject object) const noexcept
    {
        references_.commit();
        const auto it = references_.totals.find(object);
        return it == references_.totals.end() ? 0 : it->second.revision;
    }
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
    [[nodiscard]] std::size_t indexed_reference_count(MachObject object, Right right) const
    {
        return references_.count(object, right);
    }
    [[nodiscard]] std::size_t right_reference_count(MachObject object, Right right)
    {
        return indexed_reference_count(object, right);
    }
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

    // Reverse lookups alternate between many objects during receive and
    // dependency scans. Probe contiguous keys, but keep the alias lists
    // stable across insertions, backward-shift erases and rehashes. Space
    // borrows the last hit and indexed_names can return a singleton span.
    class ObjectIndex {
        using Entry = std::pair<const MachObject, ObjectNames>;
        struct Node {
            explicit Node(MachObject object)
                : entry(std::make_unique<Entry>(object, ObjectNames {})) {}
            std::unique_ptr<Entry> entry;
        };
        using Table = tsl::robin_map<MachObject, Node, ObjectHash>;
        Table table_;

        template<class Value>
        struct Iterator {
            Table::const_iterator position;
            Value* operator->() const { return position->second.entry.get(); }
            Value& operator*() const { return *position->second.entry; }
            Iterator& operator++() { ++position; return *this; }
            bool operator==(const Iterator&) const = default;
        };

    public:
        Iterator<Entry> begin() { return { table_.begin() }; }
        Iterator<Entry> end() { return { table_.end() }; }
        Iterator<const Entry> end() const { return { table_.end() }; }
        Iterator<Entry> find(MachObject object) { return { table_.find(object) }; }
        Iterator<const Entry> find(MachObject object) const { return { table_.find(object) }; }
        ObjectNames& at(MachObject object) { return table_.at(object).entry->second; }
        std::pair<Iterator<Entry>, bool> try_emplace(MachObject object)
        {
            const auto [it, inserted] = table_.try_emplace(object, object);
            return { { it }, inserted };
        }
        void erase(Iterator<Entry> it) { table_.erase(it.position); }
    };

    // All writers are serialized by mach_mutex and edit one NameEntry at
    // a time. A mutable borrow ends at the next mutable access. Fold its
    // delta before handing out another borrow, relocating storage, erasing
    // a slot, or observing a count. Read-only lookups never touch this state.
    // Track urefs separately from the alias union (which ignores uref edits).
    struct ReferenceIndex {
        struct Totals {
            std::array<std::size_t, 5> refs {};
            std::size_t names {};
            std::uint64_t revision {};
        };
        tsl::robin_map<MachObject, Totals, ObjectHash> totals;
        std::uint64_t sequence { 1 };
        std::array<std::atomic_uint64_t, 256> published {};
        std::uint64_t publish(TaskId task)
        {
            published[task % published.size()].store(++sequence, std::memory_order_release);
            return sequence;
        }
        const NameEntry* edit {};
        std::array<std::uint32_t, 5> before {};

        void commit() noexcept
        {
            const auto* entry = std::exchange(edit, nullptr);
            if (!entry || entry->user_references == before)
                return;
            auto& total = totals.at(entry->object);
            total.revision = ++sequence;
            auto& refs = total.refs;
            for (std::size_t i = 0; i < refs.size(); ++i)
                refs[i] += static_cast<std::size_t>(entry->user_references[i]) - before[i];
        }
        NameEntry* borrow(NameEntry* entry) noexcept
        {
            commit();
            if (entry) {
                before = entry->user_references;
                edit = entry;
            }
            return entry;
        }
        void add(const NameEntry& entry)
        {
            commit();
            auto& total = totals[entry.object];
            total.revision = ++sequence;
            ++total.names;
            for (std::size_t i = 0; i < total.refs.size(); ++i)
                total.refs[i] += entry.user_references[i];
        }
        void remove(const NameEntry& entry) noexcept
        {
            commit();
            auto found = totals.find(entry.object);
            auto& total = found.value();
            total.revision = ++sequence;
            if (!--total.names) {
                totals.erase(found);
                return;
            }
            for (std::size_t i = 0; i < total.refs.size(); ++i)
                total.refs[i] -= entry.user_references[i];
        }
        std::size_t count(MachObject object, Right right)
        {
            commit();
            const auto it = totals.find(object);
            return it == totals.end() ? 0 : it->second.refs[static_cast<std::size_t>(right)];
        }
    };
    mutable ReferenceIndex references_;

    // Compact open-addressed table keyed by valid MachName (neither null_name
    // nor dead_name). Multiplicative hashing avoids collisions from Darwin's
    // 0x100 name stride and eliminates per-entry heap node chasing.
    class EntryTable {
        ReferenceIndex& references_;
    public:
        explicit EntryTable(ReferenceIndex& references) : references_(references) {}
        EntryTable(const EntryTable&) = delete;
        ~EntryTable()
        {
            for (const auto& slot : slots_)
                if (slot.name != null_name && slot.name != dead_name)
                    references_.remove(slot.entry);
        }
        struct Slot {
            MachName name { null_name };
            NameEntry entry;
        };

        [[nodiscard]] std::size_t size() const noexcept { return size_; }
        [[nodiscard]] bool contains(MachName name) const noexcept
        {
            return find(name) != nullptr;
        }
        [[nodiscard]] const NameEntry* find(MachName name) const noexcept
        {
            const auto* slot = find_slot(name);
            return slot ? &slot->entry : nullptr;
        }
        [[nodiscard]] const NameEntry* find_without_caching(MachName name) const noexcept
        {
            const auto* slot = find_slot(name, false);
            return slot ? &slot->entry : nullptr;
        }
        [[nodiscard]] NameEntry* find(MachName name) noexcept
        {
            return references_.borrow(const_cast<NameEntry*>(std::as_const(*this).find(name)));
        }
        [[nodiscard]] NameEntry& at(MachName name)
        {
            return *references_.borrow(const_cast<NameEntry*>(&std::as_const(*this).at(name)));
        }
        [[nodiscard]] const NameEntry& at(MachName name) const
        {
            if (const auto* ptr = find(name))
                return *ptr;
            throw std::out_of_range("Mach name not found");
        }
        // Callers already checked absence. Take the entry by value because
        // rename can pass an entry from this table across a rehash.
        void insert_absent(MachName name, NameEntry entry)
        {
            if (slots_.empty() || (used_ + 1U) * 10U >= slots_.size() * 7U) {
                const std::size_t next_cap =
                    slots_.empty() ? 32U
                                   : (size_ * 2U < slots_.size() ? slots_.size()
                                                                 : slots_.size() * 2U);
                rehash(next_cap);
            }
            const std::size_t mask = slots_.size() - 1U;
            std::size_t idx =
                static_cast<std::size_t>((name * 0x9e3779b1U) >> shift_);
            while (slots_[idx].name != null_name && slots_[idx].name != dead_name)
                idx = (idx + 1U) & mask;
            references_.add(entry);
            if (slots_[idx].name == null_name)
                ++used_;
            slots_[idx] = { name, std::move(entry) };
            ++size_;
        }
        void erase(MachName name) noexcept
        {
            if (auto* slot = const_cast<Slot*>(find_slot(name, false))) {
                auto& hint = cache_for(name);
                if (hint.name == name)
                    hint = {};
                references_.remove(slot->entry);
                slot->name = dead_name;
                --size_;
            }
        }
        [[nodiscard]] const std::vector<Slot>& slots() const noexcept
        {
            return slots_;
        }

    private:
        // Slots stay put until rehash. Erase retires just the matching
        // hint, and rights/uref updates remain visible through the index.
        struct LookupHint {
            std::uint64_t generation {};
            MachName name {};
            std::uint32_t index {};
        };
        mutable std::array<LookupHint, 64> lookup_cache_ {};
        std::uint64_t table_generation_ {};

        LookupHint& cache_for(MachName name) const noexcept
        {
            return lookup_cache_[((name >> 8U) ^ name) & (lookup_cache_.size() - 1U)];
        }

        [[nodiscard]] const Slot* find_slot(
            MachName name, bool populate_cache = true) const noexcept
        {
            if (name == null_name || name == dead_name || slots_.empty())
                return nullptr;
            auto& hint = cache_for(name);
            if (hint.name == name && hint.generation == table_generation_)
                return &slots_[hint.index];
            const auto mask = slots_.size() - 1U;
            for (std::size_t i = (name * 0x9e3779b1U) >> shift_;; i = (i + 1U) & mask) {
                const auto key = slots_[i].name;
                if (key == name) {
                    if (populate_cache)
                        hint = { table_generation_, name, static_cast<std::uint32_t>(i) };
                    return &slots_[i];
                }
                if (key == null_name)
                    return nullptr;
            }
        }

        void rehash(std::size_t new_capacity)
        {
            // Allocate before exchanging storage so a failed allocation
            // leaves all primary entries and reverse indexes intact.
            std::vector<Slot> old(new_capacity);
            references_.commit();
            slots_.swap(old);
            ++table_generation_;
            shift_ = 32U - static_cast<unsigned>(std::countr_zero(new_capacity));
            const std::size_t mask = new_capacity - 1U;
            used_ = 0;
            size_ = 0;
            for (auto& slot : old) {
                if (slot.name == null_name || slot.name == dead_name)
                    continue;
                std::size_t idx = static_cast<std::size_t>(
                    (slot.name * 0x9e3779b1U) >> shift_);
                while (slots_[idx].name != null_name)
                    idx = (idx + 1U) & mask;
                slots_[idx] = std::move(slot);
                ++used_;
                ++size_;
            }
        }

        std::vector<Slot> slots_;
        std::size_t size_ { };
        std::size_t used_ { };
        unsigned shift_ { 27U };
    };

    struct Space {
        ReferenceIndex& index;
        explicit Space(ReferenceIndex& references) : index(references), entries(references) {}
        mutable ReceiveQueueGeneration* name_wake {};
        TaskId task { };
        std::uint64_t generation { 1 };
        void note_topology_change()
        {
            generation = index.publish(task);
            // PID is just a bucket key. A collision with a real port can
            // only trigger an additional probe. Never resolve it as a name.
            if (auto* queues = std::exchange(name_wake, nullptr))
                queues->note_enqueue(task);
        }
        MachName next_name { first_dynamic_name };
        EntryTable entries;
        // Most ipc objects have one name in a task, but aliases are legal. Keep
        // the names sorted so name_for/copyout preserve the same lowest-name
        // result as namespace enumeration without scanning the name table.
        // Union of alias rights, maintained at namespace mutations, avoids
        // re-reading every ipc_entry for blocked receive capability checks.
        ObjectIndex names_by_object;
        // Direct receives check ownership, then translate the same object.
        mutable MachObject last_object {};
        mutable const ObjectNames* last_names {};
        const ObjectNames* find_object(MachObject object) const;

        // A dependency pass alternates between many receive and reply
        // objects. Cache the alias union by value, including misses. The
        // space generation changes on name and right changes, not uref
        // increments. No entry pointer survives an erase or task teardown.
        struct RightsHint {
            std::uint64_t generation {};
            MachObject object {};
            MachTypeMask rights {};
        };
        mutable std::array<RightsHint, 16> rights_hints {};
        [[nodiscard]] MachTypeMask rights_for(MachObject object) const
        {
            auto& hint = rights_hints[(object * 0x9e3779b1U) >> 28U];
            if (hint.object != object || hint.generation != generation) {
                const auto* indexed = find_object(object);
                hint = { generation, object, indexed ? indexed->rights : 0U };
            }
            return hint.rights;
        }
    };

    const NameEntry* find_entry(TaskId task, MachName name) const noexcept;
    void index_name(Space& space, MachName name, const NameEntry& entry);
    void unindex_name(Space& space, MachObject object, MachName name);
    void refresh_indexed_rights(Space& space, MachObject object);
    [[nodiscard]] static std::span<const MachName> indexed_names(
        const Space& space, MachObject object);
    [[nodiscard]] static bool valid_name(MachName name);
    void add_indexed_rights(TaskId task, ObjectNames& indexed, MachObject object, MachTypeMask type);
    void remove_send_space(MachObject object);
    // Serialized by mach_mutex. Rehash of spaces_ preserves Space addresses.
    struct SpaceHint {
        TaskId task {};
        const Space* space {};
    };
    mutable std::array<SpaceHint, 256> hints_ {};
    Space& ensure_space(TaskId task);
    const Space* find_space(TaskId task) const;
    void unindex_task(MachObject object, TaskId task);
    // Only ensure_space creates a Space. Keep addresses stable and bind
    // every new name table to this namespace's aggregate, including PID reuse.
    struct Spaces : std::unordered_map<TaskId, Space> {
        ReferenceIndex& references;
        Space& operator[](TaskId task) { return try_emplace(task, references).first->second; }
        void erase(iterator task)
        {
            task->second.note_topology_change();
            std::unordered_map<TaskId, Space>::erase(task);
        }
    } spaces_ { {}, references_ };
    std::vector<Space*> fast_spaces_;
    std::unordered_map<MachObject, Ids> object_tasks_;
    void remove_sender(TaskId task, MachObject object);
    std::unordered_map<MachObject, std::unordered_set<TaskId>> send_or_send_once_spaces_;
    // Count spaces with at least one send alias, independent of urefs.
    tsl::robin_map<MachObject, std::size_t, ObjectHash> send_spaces_;
};

// The base const enumeration remains available to namespace diagnostics.
// Kernel readers, including const lane preflights, use the live aggregate.
struct IndexedMachNamespaceTable final : MachNamespaceTable {
    [[nodiscard]] std::size_t right_reference_count(MachObject object, Right right) const
    {
        return indexed_reference_count(object, right);
    }
    [[nodiscard]] bool owns_right(TaskId task, MachObject object, Right right) const
    {
        return ipc_task(task).owns_right(object, right);
    }
};

} // namespace ilemu::xnu::ipc
