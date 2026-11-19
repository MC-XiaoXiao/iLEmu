// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage task-local Mach names, rights and user-reference counts.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/ipc/ipc_entry.h
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/ipc/ipc_space.h

#include "mach/mach_namespace.hpp"

#include <algorithm>
#include <cassert>
#include <limits>
#include <utility>

namespace ilemu::xnu::ipc {
namespace {

    constexpr std::size_t right_count = 5;
    constexpr MachTypeMask reference_counted_types =
        type_mask(Right::Send) | type_mask(Right::DeadName);

    constexpr std::size_t right_index(Right right)
    {
        return static_cast<std::size_t>(right);
    }

    NameEntry make_entry(
        MachObject object, MachTypeMask type, std::uint32_t references)
    {
        NameEntry entry;
        entry.object = object;
        entry.type = type;
        for (std::size_t index = 0; index < right_count; ++index) {
            const auto right = static_cast<Right>(index);
            if ((type & type_mask(right)) != 0) {
                entry.user_references[index] = std::max(1U, references);
            }
        }
        return entry;
    }

    void add_types(NameEntry& entry, MachTypeMask type,
        std::uint32_t references, bool copyout)
    {
        for (std::size_t index = 0; index < right_count; ++index) {
            const auto right = static_cast<Right>(index);
            const auto mask = type_mask(right);
            if ((type & mask) == 0)
                continue;
            if ((entry.type & mask) == 0) {
                entry.user_references[index] = std::max(1U, references);
            } else if ((mask & reference_counted_types) != 0 && copyout) {
                // ipc_right_copyout(overflow=TRUE) leaves urefs pegged.
                const auto maximum = right == Right::Send
                    ? maximum_send_user_references : maximum_user_references;
                if (entry.user_references[index] < maximum)
                    ++entry.user_references[index];
            } else {
                entry.user_references[index] =
                    std::max(entry.user_references[index], references);
            }
        }
        entry.type |= type;
    }

} // namespace

MachNamespaceTable::LockedSpace::LockedSpace(TaskId task, std::shared_ptr<Space> space)
    : task_ { task }, space_ { std::move(space) }
{
    if (space_)
        lock_ = std::unique_lock { space_->mutex };
}

MachNamespaceTable::LockedSpace& MachNamespaceTable::LockedSpace::operator=(
    LockedSpace&& other) noexcept
{
    lock_ = std::move(other.lock_);
    space_ = std::move(other.space_);
    task_ = other.task_;
    return *this;
}

MachNamespaceTable::LockedSpace::operator bool() const
{
    return space_ && space_->active;
}

MachNamespaceTable::LockedSpace MachNamespaceTable::lock(TaskId task) const
{
    std::shared_ptr<Space> space;
    {
        const std::lock_guard registry_lock { registry_mutex_ };
        if (const auto found = spaces_.find(task); found != spaces_.end())
            space = found->second;
    }
    return LockedSpace { task, std::move(space) };
}

std::vector<MachNamespaceTable::LockedSpace> MachNamespaceTable::lock(
    std::span<const TaskId> tasks) const
{
    std::vector<TaskId> ordered { tasks.begin(), tasks.end() };
    std::ranges::sort(ordered);
    ordered.erase(std::unique(ordered.begin(), ordered.end()), ordered.end());
    std::vector<SpaceHandle> spaces;
    spaces.reserve(ordered.size());
    {
        const std::lock_guard registry_lock { registry_mutex_ };
        for (const auto task : ordered) {
            const auto found = spaces_.find(task);
            spaces.emplace_back(task, found == spaces_.end() ? nullptr : found->second);
        }
    }
    std::vector<LockedSpace> locked;
    locked.reserve(spaces.size());
    for (auto& [task, space] : spaces)
        locked.push_back(LockedSpace { task, std::move(space) });
    return locked;
}

std::vector<MachNamespaceTable::SpaceHandle> MachNamespaceTable::spaces_snapshot() const
{
    std::vector<SpaceHandle> spaces;
    {
        const std::lock_guard registry_lock { registry_mutex_ };
        spaces.reserve(spaces_.size());
        for (const auto& entry : spaces_)
            spaces.push_back(entry);
    }
    std::ranges::sort(spaces, {}, &SpaceHandle::first);
    return spaces;
}

void MachNamespaceTable::create_task(TaskId task)
{
    const std::lock_guard registry_lock { registry_mutex_ };
    if (!spaces_.contains(task))
        spaces_.emplace(task, std::make_shared<Space>());
}

void MachNamespaceTable::destroy_task(TaskId task)
{
    auto space = lock(task);
    if (!space)
        return;
    space.space_->active = false;
    const std::lock_guard registry_lock { registry_mutex_ };
    const auto found = spaces_.find(task);
    if (found != spaces_.end() && found->second == space.space_)
        spaces_.erase(found);
}

// ipc_entry.c: index the task table, then validate generation and rights.
const NameEntry* MachNamespaceTable::find_entry(const Space& space, MachName name)
{
    const auto index = name >> 8U;
    if (index == 0U || index >= space.entries.size())
        return nullptr;
    const auto& slot = space.entries[index];
    return slot.entry.type != 0U && slot.generation == (name & 0xffU)
        ? &slot.entry : nullptr;
}

NameEntry* MachNamespaceTable::find_entry(Space& space, MachName name)
{
    return const_cast<NameEntry*>(find_entry(std::as_const(space), name));
}

bool MachNamespaceTable::index_occupied(const Space& space, MachName name)
{
    const auto index = name >> 8U;
    return index < space.entries.size() && space.entries[index].entry.type != 0U;
}

void MachNamespaceTable::insert_entry(Space& space, MachName name, NameEntry entry)
{
    const auto index = name >> 8U;
    if (index >= space.entries.size())
        space.entries.resize(index + 1U);
    auto& slot = space.entries[index];
    assert(slot.entry.type == 0U);
    if (slot.free_position) {
        const auto position = *slot.free_position;
        const auto moved = space.free_indices.back();
        space.free_indices[position] = moved;
        space.entries[moved].free_position = position;
        space.free_indices.pop_back();
        slot.free_position.reset();
    }
    slot.generation = static_cast<std::uint8_t>(name & 0xffU);
    slot.entry = std::move(entry);
    ++space.entry_count;
}

void MachNamespaceTable::erase_entry(Space& space, MachName name)
{
    const auto index = name >> 8U;
    auto& slot = space.entries[index];
    assert(slot.generation == (name & 0xffU) && !slot.free_position);
    slot.entry = {};
    slot.generation = static_cast<std::uint8_t>((slot.generation + 4U) | 3U);
    if (((index << 8U) | slot.generation) == dead_name)
        slot.generation = 3U;
    --space.entry_count;
    if (index >= (first_dynamic_name >> 8U)) {
        slot.free_position = space.free_indices.size();
        space.free_indices.push_back(index);
    }
}

void MachNamespaceTable::index_name(
    Space& space, MachObject object, MachName name)
{
    auto& indexed = space.names_by_object[object];
    auto& names = indexed.names;
    const auto position = std::lower_bound(names.begin(), names.end(), name);
    if (position == names.end() || *position != name)
        names.insert(position, name);
    indexed.rights |= find_entry(space, name)->type;
}

void MachNamespaceTable::unindex_name(
    Space& space, MachObject object, MachName name)
{
    const auto object_names = space.names_by_object.find(object);
    if (object_names == space.names_by_object.end())
        return;
    auto& names = object_names->second.names;
    const auto position = std::lower_bound(names.begin(), names.end(), name);
    if (position != names.end() && *position == name)
        names.erase(position);
    if (names.empty())
        space.names_by_object.erase(object_names);
    else
        refresh_indexed_rights(space, object);
}

void MachNamespaceTable::refresh_indexed_rights(Space& space, MachObject object)
{
    const auto found = space.names_by_object.find(object);
    if (found == space.names_by_object.end())
        return;
    auto& indexed = found->second;
    const auto previous_rights = indexed.rights;
    indexed.rights = 0;
    for (const auto name : indexed.names) {
        indexed.rights |= find_entry(space, name)->type;
        // Removal usually leaves another alias with the same rights. Once
        // every previous right is found, no further alias can add one.
        if ((indexed.rights & previous_rights) == previous_rights)
            break;
    }
}

const std::vector<MachName>* MachNamespaceTable::indexed_names(
    const Space& space, MachObject object)
{
    const auto names = space.names_by_object.find(object);
    return names == space.names_by_object.end() ? nullptr : &names->second.names;
}

bool MachNamespaceTable::LockedSpace::install(MachName name, MachObject object,
    MachTypeMask type, std::uint32_t user_references)
{
    if (!valid_name(name) || object == null_name || type == 0)
        return false;
    if (!*this)
        return false;
    auto& space = *space_;
    const auto existing = find_entry(space, name);
    if (existing != nullptr) {
        if (existing->object != object)
            return false;
        add_types(*existing, type, user_references, true);
        space.names_by_object.at(object).rights |= type;
        return true;
    }
    if (index_occupied(space, name))
        return false;
    insert_entry(space, name, make_entry(object, type, user_references));
    index_name(space, object, name);
    return true;
}

std::optional<MachName> MachNamespaceTable::LockedSpace::allocate(
    MachObject object, MachTypeMask type)
{
    if (object == null_name || type == 0)
        return std::nullopt;
    if (!*this)
        return std::nullopt;
    auto& space = *space_;
    std::uint32_t index;
    if (!space.free_indices.empty())
        index = space.free_indices.back();
    else {
        index = space.next_index;
        while (index < space.entries.size() && space.entries[index].entry.type != 0U)
            ++index;
        if (index >= (std::uint32_t { 1 } << 24U))
            return std::nullopt;
        space.next_index = index + 1U;
    }
    const auto generation = index < space.entries.size()
        ? space.entries[index].generation : 3U;
    const auto name = (index << 8U) | generation;
    insert_entry(space, name, make_entry(object, type, 1U));
    index_name(space, object, name);
    return name;
}

std::optional<MachName> MachNamespaceTable::LockedSpace::copyout(
    MachObject object, MachTypeMask type)
{
    if (!*this)
        return std::nullopt;
    auto& space = *space_;
    // Unlike ordinary Send rights, SendOnce rights never coalesce in an
    // ipc_space and always have exactly one user reference. Distinct
    // outstanding RPC reply rights to the same receive object therefore need
    // distinct task-local names.
    if ((type & type_mask(Right::SendOnce)) != 0)
        return allocate(object, type);
    if (const auto names = indexed_names(space, object);
        names && !names->empty()) {
        for (const auto name : *names) {
            auto& entry = *find_entry(space, name);
            // ipc_right_reverse never coalesces an ordinary capability into
            // a send-once alias. Its token must retain an independent name.
            if ((entry.type & type_mask(Right::SendOnce)) != 0U)
                continue;
            add_types(entry, type, 1, true);
            space.names_by_object.at(object).rights |= type;
            return name;
        }
    }
    return allocate(object, type);
}

std::optional<MachName> MachNamespaceTable::LockedSpace::copyout_at_name(
    MachObject object, MachTypeMask type, MachName preferred_name)
{
    if (!*this)
        return std::nullopt;
    auto& space = *space_;
    if ((type & type_mask(Right::SendOnce)) != 0) {
        if (object != null_name && type != 0 && valid_name(preferred_name) &&
            !index_occupied(space, preferred_name)) {
            insert_entry(space, preferred_name, make_entry(object, type, 1));
            index_name(space, object, preferred_name);
            return preferred_name;
        }
        return allocate(object, type);
    }
    if (const auto names = indexed_names(space, object);
        names && !names->empty()) {
        for (const auto name : *names) {
            auto& entry = *find_entry(space, name);
            // ipc_right_reverse never coalesces an ordinary capability into
            // a send-once alias. Its token must retain an independent name.
            if ((entry.type & type_mask(Right::SendOnce)) != 0U)
                continue;
            add_types(entry, type, 1, true);
            space.names_by_object.at(object).rights |= type;
            return name;
        }
    }
    if (object == null_name || type == 0 || !valid_name(preferred_name) ||
        index_occupied(space, preferred_name)) {
        return allocate(object, type);
    }
    insert_entry(space, preferred_name, make_entry(object, type, 1));
    index_name(space, object, preferred_name);
    return preferred_name;
}

std::optional<NameEntry> MachNamespaceTable::LockedSpace::lookup(
    MachName name) const
{
    if (!*this)
        return std::nullopt;
    auto& space = *space_;
    const auto entry = find_entry(space, name);
    if (entry == nullptr)
        return std::nullopt;
    return *entry;
}

std::optional<MachObject> MachNamespaceTable::LockedSpace::resolve(
    MachName name) const
{
    const auto entry = lookup(name);
    return entry ? std::optional { entry->object } : std::nullopt;
}

std::optional<MachName> MachNamespaceTable::LockedSpace::name_for(
    MachObject object) const
{
    if (!*this)
        return std::nullopt;
    auto& space = *space_;
    const auto names = indexed_names(space, object);
    return names && !names->empty() ? std::optional { names->front() }
                                    : std::nullopt;
}

std::optional<MachName> MachNamespaceTable::LockedSpace::name_for(
    MachObject object, Right right) const
{
    if (!*this)
        return std::nullopt;
    auto& space = *space_;
    const auto names = indexed_names(space, object);
    if (names) {
        for (const auto name : *names) {
            const auto entry = find_entry(space, name);
            if ((entry->type & type_mask(right)) != 0U)
                return name;
        }
    }
    return std::nullopt;
}

std::optional<MachTypeMask> MachNamespaceTable::LockedSpace::type(
    MachName name) const
{
    if (!*this)
        return std::nullopt;
    if (name == dead_name)
        return type_mask(Right::DeadName);
    const auto entry = lookup(name);
    return entry ? std::optional { entry->type } : std::nullopt;
}

bool MachNamespaceTable::LockedSpace::owns_right(
    MachObject object, Right right) const
{
    if (!*this)
        return false;
    auto& space = *space_;
    const auto names = space.names_by_object.find(object);
    return names != space.names_by_object.end() &&
           (names->second.rights & type_mask(right)) != 0U;
}

std::vector<NamedEntry> MachNamespaceTable::LockedSpace::entries() const
{
    std::vector<NamedEntry> result;
    if (!*this)
        return result;
    auto& space = *space_;
    result.reserve(space.entry_count);
    for (std::size_t index = 1U; index < space.entries.size(); ++index) {
        const auto& slot = space.entries[index];
        if (slot.entry.type != 0U)
            result.push_back(NamedEntry { task_,
                static_cast<MachName>((index << 8U) | slot.generation), slot.entry });
    }
    return result;
}

bool MachNamespaceTable::LockedSpace::contains(MachName name) const
{
    return lookup(name).has_value();
}

std::size_t MachNamespaceTable::LockedSpace::right_reference_count(
    MachObject object, Right right) const
{
    if (!*this)
        return 0U;
    const auto& space = *space_;
    const auto names = indexed_names(space, object);
    if (!names)
        return 0U;
    const auto mask = type_mask(right);
    std::size_t count = 0;
    for (const auto name : *names) {
        const auto& entry = *find_entry(space, name);
        if ((entry.type & mask) != 0)
            count += entry.user_references[right_index(right)];
    }
    return count;
}

std::optional<std::uint32_t> MachNamespaceTable::LockedSpace::user_references(
    MachName name, Right right) const
{
    const auto entry = lookup(name);
    if (!entry || (entry->type & type_mask(right)) == 0) {
        return std::nullopt;
    }
    return entry->user_references[right_index(right)];
}

bool MachNamespaceTable::LockedSpace::rename(
    MachName old_name, MachName new_name)
{
    if (!valid_name(old_name) || !valid_name(new_name))
        return false;
    if (!*this || index_occupied(*space_, new_name))
        return false;
    auto& space = *space_;
    const auto old_entry = find_entry(space, old_name);
    if (old_entry == nullptr)
        return false;
    auto entry = *old_entry;
    const auto object = entry.object;
    erase_entry(space, old_name);
    insert_entry(space, new_name, std::move(entry));
    unindex_name(space, object, old_name);
    index_name(space, object, new_name);
    return true;
}

bool MachNamespaceTable::LockedSpace::modify_references(
    MachName name, Right right, std::int32_t delta)
{
    if (!*this)
        return false;
    auto& space = *space_;
    const auto entry = find_entry(space, name);
    const auto mask = type_mask(right);
    if (entry == nullptr ||
        (entry->type & mask) == 0) {
        return false;
    }
    if (delta > 0 && right != Right::Send && right != Right::DeadName) {
        return false;
    }
    auto& references = entry->user_references[right_index(right)];
    if (delta > 0) {
        const auto amount = static_cast<std::uint32_t>(delta);
        const auto maximum = right == Right::Send ? maximum_send_user_references
                                                  : maximum_user_references;
        if (references > maximum || amount > maximum - references) {
            return false;
        }
        references += amount;
        return true;
    }
    const auto magnitude =
        static_cast<std::uint64_t>(-static_cast<std::int64_t>(delta));
    if (magnitude > references)
        return false;
    references -= static_cast<std::uint32_t>(magnitude);
    if (references == 0) {
        entry->type &= ~mask;
        if (entry->type == 0) {
            unindex_name(space, entry->object, name);
            erase_entry(space, name);
        } else {
            refresh_indexed_rights(space, entry->object);
        }
    }
    return true;
}

std::optional<NameEntry> MachNamespaceTable::LockedSpace::destroy_name(
    MachName name)
{
    if (!*this)
        return std::nullopt;
    auto& space = *space_;
    const auto entry = find_entry(space, name);
    if (entry == nullptr)
        return std::nullopt;
    auto removed = *entry;
    unindex_name(space, removed.object, name);
    erase_entry(space, name);
    return removed;
}

std::vector<NamedEntry> MachNamespaceTable::LockedSpace::mark_object_dead(MachObject object)
{
    std::vector<NamedEntry> affected;
    if (!*this)
        return affected;
    auto& space = *space_;
    const auto names = indexed_names(space, object);
    if (!names)
        return affected;
    const auto send_index = right_index(Right::Send);
    const auto send_once_index = right_index(Right::SendOnce);
    const auto dead_index = right_index(Right::DeadName);
    for (const auto name : *names) {
        auto& entry = *find_entry(space, name);
        if ((entry.type & (type_mask(Right::Send) |
                              type_mask(Right::SendOnce))) == 0)
            continue;
        affected.push_back(NamedEntry { task_, name, entry });
        const auto combined =
            static_cast<std::uint64_t>(entry.user_references[send_index]) +
            entry.user_references[send_once_index];
        const auto references = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(
            combined, 1, std::numeric_limits<std::uint32_t>::max()));
        entry.type &= ~(type_mask(Right::Send) | type_mask(Right::SendOnce));
        entry.type |= type_mask(Right::DeadName);
        entry.user_references[send_index] = 0;
        entry.user_references[send_once_index] = 0;
        entry.user_references[dead_index] = references;
    }
    auto& rights = space.names_by_object.at(object).rights;
    constexpr auto converted = type_mask(Right::Send) | type_mask(Right::SendOnce);
    if ((rights & converted) != 0U)
        rights = (rights & ~converted) | type_mask(Right::DeadName);
    return affected;
}

bool MachNamespaceTable::LockedSpace::remove_type(
    MachName name, MachTypeMask type)
{
    if (!*this)
        return false;
    auto& space = *space_;
    const auto entry = find_entry(space, name);
    if (entry == nullptr ||
        (entry->type & type) == 0) {
        return false;
    }
    entry->type &= ~type;
    for (std::size_t index = 0; index < right_count; ++index) {
        const auto right = static_cast<Right>(index);
        if ((type & type_mask(right)) != 0) {
            entry->user_references[index] = 0;
        }
    }
    if (entry->type == 0) {
        unindex_name(space, entry->object, name);
        erase_entry(space, name);
    } else {
        refresh_indexed_rights(space, entry->object);
    }
    return true;
}

bool MachNamespaceTable::LockedSpace::deallocate(MachName name)
{
    if (!*this)
        return false;
    auto& space = *space_;
    const auto entry = find_entry(space, name);
    if (entry == nullptr)
        return false;
    constexpr auto releasable = type_mask(Right::Send) |
                                type_mask(Right::SendOnce) |
                                type_mask(Right::DeadName);
    const auto available = entry->type & releasable;
    if (available == 0)
        return false;
    const auto released =
        (available & type_mask(Right::Send)) != 0       ? Right::Send
        : (available & type_mask(Right::SendOnce)) != 0 ? Right::SendOnce
                                                        : Right::DeadName;
    auto& references = entry->user_references[right_index(released)];
    if (references > 1) {
        --references;
        return true;
    }
    references = 0;
    entry->type &= ~type_mask(released);
    if (entry->type == 0) {
        unindex_name(space, entry->object, name);
        erase_entry(space, name);
    } else {
        refresh_indexed_rights(space, entry->object);
    }
    return true;
}

bool MachNamespaceTable::valid_name(MachName name)
{
    return (name >> 8U) != 0U && name != dead_name;
}

bool MachNamespaceTable::install(TaskId task, MachName name, MachObject object,
    MachTypeMask type, std::uint32_t user_references)
{
    return lock(task).install(name, object, type, user_references);
}

std::optional<MachName> MachNamespaceTable::allocate(
    TaskId task, MachObject object, MachTypeMask type)
{
    return lock(task).allocate(object, type);
}

std::optional<MachName> MachNamespaceTable::copyout(
    TaskId task, MachObject object, MachTypeMask type)
{
    return lock(task).copyout(object, type);
}

std::optional<MachName> MachNamespaceTable::copyout_at_name(
    TaskId task, MachObject object, MachTypeMask type, MachName preferred_name)
{
    return lock(task).copyout_at_name(object, type, preferred_name);
}

std::optional<NameEntry> MachNamespaceTable::lookup(TaskId task, MachName name) const
{
    return lock(task).lookup(name);
}

std::optional<MachObject> MachNamespaceTable::resolve(TaskId task, MachName name) const
{
    return lock(task).resolve(name);
}

std::optional<MachName> MachNamespaceTable::name_for(TaskId task, MachObject object) const
{
    return lock(task).name_for(object);
}

std::optional<MachName> MachNamespaceTable::name_for(
    TaskId task, MachObject object, Right right) const
{
    return lock(task).name_for(object, right);
}

std::optional<MachTypeMask> MachNamespaceTable::type(TaskId task, MachName name) const
{
    return lock(task).type(name);
}

bool MachNamespaceTable::owns_right(TaskId task, MachObject object, Right right) const
{
    return lock(task).owns_right(object, right);
}

std::vector<NamedEntry> MachNamespaceTable::entries(TaskId task) const
{
    return lock(task).entries();
}

bool MachNamespaceTable::contains_task(TaskId task) const
{
    return static_cast<bool>(lock(task));
}

bool MachNamespaceTable::contains(TaskId task, MachName name) const
{
    return lock(task).contains(name);
}

std::size_t MachNamespaceTable::right_reference_count(MachObject object, Right right) const
{
    std::size_t count = 0;
    for (auto& [task, space] : spaces_snapshot())
        count += LockedSpace { task, std::move(space) }.right_reference_count(object, right);
    return count;
}

std::optional<std::uint32_t> MachNamespaceTable::user_references(
    TaskId task, MachName name, Right right) const
{
    return lock(task).user_references(name, right);
}

bool MachNamespaceTable::rename(TaskId task, MachName old_name, MachName new_name)
{
    return lock(task).rename(old_name, new_name);
}

bool MachNamespaceTable::modify_references(
    TaskId task, MachName name, Right right, std::int32_t delta)
{
    return lock(task).modify_references(name, right, delta);
}

std::optional<NameEntry> MachNamespaceTable::destroy_name(TaskId task, MachName name)
{
    return lock(task).destroy_name(name);
}

std::vector<NamedEntry> MachNamespaceTable::mark_object_dead(MachObject object)
{
    std::vector<NamedEntry> affected;
    for (auto& [task, space] : spaces_snapshot()) {
        auto entries = LockedSpace { task, std::move(space) }.mark_object_dead(object);
        affected.insert(affected.end(), entries.begin(), entries.end());
    }
    return affected;
}

bool MachNamespaceTable::remove_type(TaskId task, MachName name, MachTypeMask type)
{
    return lock(task).remove_type(name, type);
}

bool MachNamespaceTable::deallocate(TaskId task, MachName name)
{
    return lock(task).deallocate(name);
}

} // namespace ilemu::xnu::ipc
