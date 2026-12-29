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
#include <initializer_list>
#include <limits>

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

void MachNamespaceTable::Ids::insert(std::uint32_t id)
{
    if (!many) {
        if (id != first)
            many = std::make_unique<std::vector<std::uint32_t>>(
                std::initializer_list<std::uint32_t> { std::min(first, id), std::max(first, id) });
        return;
    }
    const auto pos = std::lower_bound(many->begin(), many->end(), id);
    if (pos == many->end() || *pos != id)
        many->insert(pos, id);
}

bool MachNamespaceTable::Ids::remove(std::uint32_t id)
{
    if (!many)
        return first == id;
    const auto pos = std::lower_bound(many->begin(), many->end(), id);
    if (pos != many->end() && *pos == id)
        many->erase(pos);
    if (many->size() == 1) {
        first = many->front();
        many.reset();
    }
    return false;
}

MachNamespaceTable::Space& MachNamespaceTable::ensure_space(TaskId task)
{
    if (task < fast_spaces_.size() && fast_spaces_[task])
        return *fast_spaces_[task];
    if (task < 1024 && task >= fast_spaces_.size())
        fast_spaces_.resize(task + 1);
    auto& space = spaces_[task];
    space.task = task;
    if (task < fast_spaces_.size())
        fast_spaces_[task] = &space;
    return space;
}

const MachNamespaceTable::Space* MachNamespaceTable::find_space(TaskId task) const
{
    if (task < fast_spaces_.size())
        return fast_spaces_[task];
    auto& hint = hints_[(task * 0x9e3779b1U) >> 24U];
    if (hint.task == task && hint.space)
        return hint.space;
    const auto it = spaces_.find(task);
    if (it == spaces_.end())
        return nullptr;
    hint = { task, &it->second };
    return hint.space;
}

void MachNamespaceTable::unindex_task(MachObject object, TaskId task)
{
    const auto it = object_tasks_.find(object);
    if (it == object_tasks_.end())
        return;
    if (it->second.remove(task))
        object_tasks_.erase(it);
}

void MachNamespaceTable::create_task(TaskId task) { ensure_space(task); }

void MachNamespaceTable::destroy_task(TaskId task)
{
    const auto found = spaces_.find(task);
    if (found == spaces_.end())
        return;
    for (const auto& [object, indexed] : found->second.names_by_object) {
        remove_sender(task, object);
        unindex_task(object, task);
        if (indexed.rights & type_mask(Right::Send))
            remove_send_space(object);
    }
    if (task < fast_spaces_.size())
        fast_spaces_[task] = nullptr;
    else if (auto& hint = hints_[(task * 0x9e3779b1U) >> 24U]; hint.task == task)
        hint = {};
    spaces_.erase(found);
}

void MachNamespaceTable::add_indexed_rights(
    TaskId task, ObjectNames& indexed, MachObject object, MachTypeMask type)
{
    constexpr auto sends = type_mask(Right::Send) | type_mask(Right::SendOnce);
    const bool new_sender = (type & sends) && !(indexed.rights & sends);
    try {
        if (new_sender)
            send_or_send_once_spaces_[object].insert(task);
        if ((type & ~indexed.rights) & type_mask(Right::Send))
            ++send_spaces_[object];
    } catch (...) {
        if (new_sender)
            remove_sender(task, object);
        throw;
    }
    indexed.rights |= type;
}

void MachNamespaceTable::remove_sender(TaskId task, MachObject object)
{
    const auto it = send_or_send_once_spaces_.find(object);
    if (it != send_or_send_once_spaces_.end()) {
        it->second.erase(task);
        if (it->second.empty())
            send_or_send_once_spaces_.erase(it);
    }
}

void MachNamespaceTable::remove_send_space(MachObject object)
{
    if (--send_spaces_.at(object) == 0)
        send_spaces_.erase(object);
}

void MachNamespaceTable::index_name(
    Space& space, MachName name, const NameEntry& entry)
{
    const auto object = entry.object;
    space.entries.emplace(name, entry);
    try {
        auto [it, inserted] = space.names_by_object.try_emplace(object);
        auto& indexed = it->second;
        // Each Ids insertion has a strong guarantee. Undo only completed
        // steps if a later allocation (including send_spaces_) fails.
        bool linked = false;
        try {
            if (inserted) {
                indexed.names.first = name;
                auto [tasks, fresh] = object_tasks_.try_emplace(object);
                if (fresh)
                    tasks->second.first = space.task;
                else
                    tasks->second.insert(space.task);
            } else {
                indexed.names.insert(name);
            }
            linked = true;
            add_indexed_rights(space.task, indexed, object, entry.type);
            space.note_topology_change();
        } catch (...) {
            if (inserted) {
                if (linked)
                    unindex_task(object, space.task);
                space.names_by_object.erase(it);
            } else if (linked) {
                indexed.names.remove(name);
            }
            throw;
        }
    } catch (...) {
        space.entries.erase(name);
        throw;
    }
}

void MachNamespaceTable::unindex_name(
    Space& space, MachObject object, MachName name)
{
    const auto object_names = space.names_by_object.find(object);
    if (object_names == space.names_by_object.end())
        return;
    if (object_names->second.names.remove(name)) {
        unindex_task(object, space.task);
        if (object_names->second.rights & type_mask(Right::Send))
            remove_send_space(object);
        remove_sender(space.task, object);
        space.names_by_object.erase(object_names);
    } else {
        refresh_indexed_rights(space, object);
    }
}

void MachNamespaceTable::refresh_indexed_rights(Space& space, MachObject object)
{
    const auto found = space.names_by_object.find(object);
    if (found == space.names_by_object.end())
        return;
    auto& indexed = found->second;
    const auto previous_rights = indexed.rights;
    indexed.rights = 0;
    for (const auto name : indexed.names.values()) {
        indexed.rights |= space.entries.at(name).type;
        // Removal usually leaves another alias with the same rights. Once
        // every previous right is found, no further alias can add one.
        if ((indexed.rights & previous_rights) == previous_rights)
            break;
    }
    if (!(indexed.rights & (type_mask(Right::Send) | type_mask(Right::SendOnce))))
        remove_sender(space.task, object);
    if ((previous_rights & ~indexed.rights) & type_mask(Right::Send))
        remove_send_space(object);
}

std::span<const MachName> MachNamespaceTable::indexed_names(
    const Space& space, MachObject object)
{
    const auto names = space.names_by_object.find(object);
    return names == space.names_by_object.end() ? std::span<const MachName> {} : names->second.names.values();
}

bool MachNamespaceTable::install(TaskId task, MachName name, MachObject object,
    MachTypeMask type, std::uint32_t user_references)
{
    if (!valid_name(name) || object == null_name || type == 0)
        return false;
    auto& space = ensure_space(task);
    const auto existing = space.entries.find(name);
    if (existing) {
        if (existing->object != object)
            return false;
        add_indexed_rights(space.task, space.names_by_object.at(object), object, type);
        if (type & ~existing->type)
            space.note_topology_change();
        else
            ++space.value_generation;
        add_types(*existing, type, user_references, true);
        return true;
    }
    index_name(space, name, make_entry(object, type, user_references));
    return true;
}

std::optional<MachName> MachNamespaceTable::allocate(
    TaskId task, MachObject object, MachTypeMask type)
{
    if (object == null_name || type == 0)
        return std::nullopt;
    auto& space = ensure_space(task);
    auto candidate = space.next_name;
    while (!valid_name(candidate) || space.entries.contains(candidate)) {
        if (candidate >
            std::numeric_limits<MachName>::max() - name_index_stride) {
            return std::nullopt;
        }
        candidate += name_index_stride;
    }
    index_name(space, candidate, make_entry(object, type, 1));
    if (candidate <= std::numeric_limits<MachName>::max() - name_index_stride) {
        space.next_name = candidate + name_index_stride;
    }
    return candidate;
}

std::optional<MachName> MachNamespaceTable::copyout(
    TaskId task, MachObject object, MachTypeMask type)
{
    return copyout_at_name(task, object, type, null_name);
}

std::optional<MachName> MachNamespaceTable::copyout_at_name(
    TaskId task, MachObject object, MachTypeMask type, MachName preferred_name)
{
    auto& space = ensure_space(task);
    // Send-once rights always need distinct names, even for the same object.
    if ((type & type_mask(Right::SendOnce)) == 0) {
        if (const auto names = indexed_names(space, object);
            !names.empty()) {
            for (const auto name : names) {
                auto& entry = space.entries.at(name);
                // ipc_right_reverse never coalesces an ordinary capability into
                // a send-once alias. Its token must retain an independent name.
                if ((entry.type & type_mask(Right::SendOnce)) != 0U)
                    continue;
                add_indexed_rights(space.task, space.names_by_object.at(object), object, type);
                if (type & ~entry.type)
                    space.note_topology_change();
                else
                    ++space.value_generation;
                add_types(entry, type, 1, true);
                return name;
            }
        }
    }
    if (object == null_name || type == 0 || !valid_name(preferred_name) ||
        space.entries.contains(preferred_name)) {
        return allocate(task, object, type);
    }
    index_name(space, preferred_name, make_entry(object, type, 1));
    return preferred_name;
}

std::uint64_t MachNamespaceTable::TaskLookup::generation() const noexcept
{
    return space_ ? space_->generation : 0;
}

const NameEntry* MachNamespaceTable::TaskLookup::lookup_ptr(
    MachName name) const noexcept
{
    if (!space_)
        return nullptr;
    return space_->entries.find(name);
}

std::optional<MachName> MachNamespaceTable::TaskLookup::name_for(
    MachObject object) const
{
    if (!space_)
        return std::nullopt;
    const auto names = indexed_names(*space_, object);
    return !names.empty() ? std::optional { names.front() } : std::nullopt;
}

MachNamespaceTable::TaskLookup MachNamespaceTable::task_lookup(
    TaskId task) const noexcept
{
    TaskLookup result;
    result.space_ = find_space(task);
    return result;
}

const NameEntry* MachNamespaceTable::lookup_ptr(
    TaskId task, MachName name) const noexcept
{
    const auto* space = find_space(task);
    return space ? space->entries.find(name) : nullptr;
}

std::optional<NameEntry> MachNamespaceTable::lookup(
    TaskId task, MachName name) const
{
    const auto* space = find_space(task);
    if (!space)
        return std::nullopt;
    auto& slot = space->lookup_cache[((name >> 8U) ^ name) & 63U];
    if (slot.generation == space->value_generation && slot.name == name)
        return slot.entry;
    const auto entry = space->entries.find(name);
    if (!entry)
        return std::nullopt;
    slot = { space->value_generation, name, *entry };
    return slot.entry;
}

std::optional<MachObject> MachNamespaceTable::resolve(
    TaskId task, MachName name) const
{
    const auto* entry = lookup_ptr(task, name);
    return entry ? std::optional { entry->object } : std::nullopt;
}

std::optional<MachName> MachNamespaceTable::name_for(
    TaskId task, MachObject object) const
{
    const auto* space = find_space(task);
    if (!space)
        return std::nullopt;
    const auto names = indexed_names(*space, object);
    return !names.empty() ? std::optional { names.front() } : std::nullopt;
}

std::optional<MachName> MachNamespaceTable::name_for(
    TaskId task, MachObject object, Right right) const
{
    const auto* space = find_space(task);
    if (!space)
        return std::nullopt;
    for (const auto name : indexed_names(*space, object)) {
        const auto entry = space->entries.find(name);
        if (entry &&
            (entry->type & type_mask(right)) != 0U)
            return name;
    }
    return std::nullopt;
}

std::optional<MachName> MachNamespaceTable::receive_name_for(TaskId task, MachObject object) const
{
    const auto* space = find_space(task);
    if (!space)
        return std::nullopt;
    const auto it = space->names_by_object.find(object);
    if (it == space->names_by_object.end() || !(it->second.rights & type_mask(Right::Receive)))
        return std::nullopt;
    if (!it->second.names.many)
        return it->second.names.first;
    return name_for(task, object, Right::Receive);
}

std::optional<MachTypeMask> MachNamespaceTable::type(
    TaskId task, MachName name) const
{
    if (name == dead_name)
        return type_mask(Right::DeadName);
    const auto* entry = lookup_ptr(task, name);
    return entry ? std::optional { entry->type } : std::nullopt;
}

bool MachNamespaceTable::owns_right(
    TaskId task, MachObject object, Right right) const
{
    const auto* space = find_space(task);
    if (!space)
        return false;
    const auto names = space->names_by_object.find(object);
    return names != space->names_by_object.end() &&
           (names->second.rights & type_mask(right)) != 0U;
}

std::vector<NamedEntry> MachNamespaceTable::entries(TaskId task) const
{
    std::vector<NamedEntry> result;
    const auto* space = find_space(task);
    if (!space)
        return result;
    result.reserve(space->entries.size());
    for (const auto& [name, entry] : space->entries.slots()) {
        if (!valid_name(name))
            continue;
        result.push_back(NamedEntry { task, name, entry });
    }
    std::ranges::sort(result, {}, &NamedEntry::name);
    return result;
}

bool MachNamespaceTable::contains_task(TaskId task) const
{
    return find_space(task) != nullptr;
}

bool MachNamespaceTable::contains(TaskId task, MachName name) const
{
    return lookup_ptr(task, name) != nullptr;
}

std::size_t MachNamespaceTable::right_reference_count(
    MachObject object, Right right) const
{
    const auto mask = type_mask(right);
    std::size_t count = 0;
    const auto tasks = object_tasks_.find(object);
    if (tasks == object_tasks_.end())
        return 0;
    for (const auto task : tasks->second.values()) {
        const auto& space = *find_space(task);
        for (const auto name : indexed_names(space, object)) {
            const auto& entry = space.entries.at(name);
            if ((entry.type & mask) != 0) {
                count += entry.user_references[right_index(right)];
            }
        }
    }
    return count;
}

std::optional<std::uint32_t> MachNamespaceTable::user_references(
    TaskId task, MachName name, Right right) const
{
    const auto* entry = lookup_ptr(task, name);
    if (!entry || (entry->type & type_mask(right)) == 0) {
        return std::nullopt;
    }
    return entry->user_references[right_index(right)];
}

bool MachNamespaceTable::rename(
    TaskId task, MachName old_name, MachName new_name)
{
    if (!valid_name(old_name) || !valid_name(new_name))
        return false;
    const auto space = spaces_.find(task);
    if (space == spaces_.end() || space->second.entries.contains(new_name)) {
        return false;
    }
    const auto old_entry = space->second.entries.find(old_name);
    if (!old_entry)
        return false;
    // Allocate before removing the old key. Renaming never changes the
    // object, its task membership or its rights, so no other index grows.
    auto& names = space->second.names_by_object.at(old_entry->object).names;
    auto& entries = space->second.entries;
    entries.emplace(new_name, *old_entry);
    space->second.note_topology_change();
    entries.erase(old_name); // emplace may have invalidated old_entry.
    if (names.many) {
        auto& aliases = *names.many;
        auto pos = std::lower_bound(aliases.begin(), aliases.end(), old_name);
        while (pos != aliases.begin() && pos[-1] > new_name) {
            *pos = pos[-1];
            --pos;
        }
        while (pos + 1 != aliases.end() && pos[1] < new_name) {
            *pos = pos[1];
            ++pos;
        }
        *pos = new_name;
    } else {
        names.first = new_name;
    }
    return true;
}

bool MachNamespaceTable::modify_references(
    TaskId task, MachName name, Right right, std::int32_t delta)
{
    const auto space = spaces_.find(task);
    if (space == spaces_.end())
        return false;
    const auto entry = space->second.entries.find(name);
    const auto mask = type_mask(right);
    if (!entry ||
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
        ++space->second.value_generation;
        references += amount;
        return true;
    }
    const auto magnitude =
        static_cast<std::uint64_t>(-static_cast<std::int64_t>(delta));
    if (magnitude > references)
        return false;
    references -= static_cast<std::uint32_t>(magnitude);
    if (references != 0 && magnitude)
        ++space->second.value_generation;
    if (references == 0) {
        space->second.note_topology_change();
        entry->type &= ~mask;
        if (entry->type == 0) {
            unindex_name(space->second, entry->object, name);
            space->second.entries.erase(name);
        } else {
            refresh_indexed_rights(space->second, entry->object);
        }
    }
    return true;
}

std::optional<NameEntry> MachNamespaceTable::destroy_name(
    TaskId task, MachName name)
{
    const auto space = spaces_.find(task);
    if (space == spaces_.end())
        return std::nullopt;
    const auto entry = space->second.entries.find(name);
    if (!entry)
        return std::nullopt;
    space->second.note_topology_change();
    auto removed = *entry;
    unindex_name(space->second, removed.object, name);
    space->second.entries.erase(name);
    return removed;
}

std::vector<NamedEntry> MachNamespaceTable::mark_object_dead(MachObject object)
{
    std::vector<NamedEntry> affected;
    const auto send_index = right_index(Right::Send);
    const auto send_once_index = right_index(Right::SendOnce);
    const auto dead_index = right_index(Right::DeadName);
    const auto senders = send_or_send_once_spaces_.extract(object);
    if (!senders)
        return affected;
    for (const auto task : senders.mapped()) {
        auto& space = spaces_.at(task);
        const auto names = indexed_names(space, object);
        if (names.empty())
            continue;
        for (const auto name : names) {
            auto& entry = space.entries.at(name);
            if ((entry.type & (type_mask(Right::Send) |
                                  type_mask(Right::SendOnce))) == 0) {
                continue;
            }
            affected.push_back(NamedEntry { task, name, entry });
            const auto combined =
                static_cast<std::uint64_t>(entry.user_references[send_index]) +
                entry.user_references[send_once_index];
            const auto references =
                static_cast<std::uint32_t>(std::clamp<std::uint64_t>(
                    combined, 1, std::numeric_limits<std::uint32_t>::max()));
            space.note_topology_change();
            entry.type &=
                ~(type_mask(Right::Send) | type_mask(Right::SendOnce));
            entry.type |= type_mask(Right::DeadName);
            entry.user_references[send_index] = 0;
            entry.user_references[send_once_index] = 0;
            entry.user_references[dead_index] = references;
        }
        auto& rights = space.names_by_object.at(object).rights;
        constexpr auto converted =
            type_mask(Right::Send) | type_mask(Right::SendOnce);
        if ((rights & converted) != 0U)
            rights = (rights & ~converted) | type_mask(Right::DeadName);
    }
    // All send names in every task were converted to dead names above.
    send_spaces_.erase(object);
    std::ranges::sort(affected, [](const NamedEntry& left, const NamedEntry& right) {
        return left.task < right.task ||
               (left.task == right.task && left.name < right.name);
    });
    return affected;
}

bool MachNamespaceTable::remove_type(
    TaskId task, MachName name, MachTypeMask type)
{
    const auto space = spaces_.find(task);
    if (space == spaces_.end())
        return false;
    const auto entry = space->second.entries.find(name);
    if (!entry ||
        (entry->type & type) == 0) {
        return false;
    }
    space->second.note_topology_change();
    entry->type &= ~type;
    for (std::size_t index = 0; index < right_count; ++index) {
        const auto right = static_cast<Right>(index);
        if ((type & type_mask(right)) != 0) {
            entry->user_references[index] = 0;
        }
    }
    if (entry->type == 0) {
        unindex_name(space->second, entry->object, name);
        space->second.entries.erase(name);
    } else {
        refresh_indexed_rights(space->second, entry->object);
    }
    return true;
}

bool MachNamespaceTable::deallocate(TaskId task, MachName name)
{
    const auto space = spaces_.find(task);
    if (space == spaces_.end())
        return false;
    const auto entry = space->second.entries.find(name);
    if (!entry)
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
        ++space->second.value_generation;
        --references;
        return true;
    }
    references = 0;
    space->second.note_topology_change();
    entry->type &= ~type_mask(released);
    if (entry->type == 0) {
        unindex_name(space->second, entry->object, name);
        space->second.entries.erase(name);
    } else {
        refresh_indexed_rights(space->second, entry->object);
    }
    return true;
}

bool MachNamespaceTable::valid_name(MachName name)
{
    return name != null_name && name != dead_name;
}

} // namespace ilemu::xnu::ipc
