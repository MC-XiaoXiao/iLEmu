// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
#include <cassert>
#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace ilemu {
template<class T> struct FileMember;
template<class T, class C> struct FileMember<T C::*> {
    using Owner = C;
    using Value = typename T::value_type;
};

// file_internal.h: fileproc owns descriptor flags; dup/fork/SCM_RIGHTS retain
// the fileglob. A process workqueue is private state, never a vector index.
template<class Glob, class Proc> class FileTable {
public:
    static constexpr std::uint32_t workqueue_descriptor = UINT32_MAX;
    template<auto Member> using Owner = typename FileMember<decltype(Member)>::Owner;
    template<auto Member> using Value = typename FileMember<decltype(Member)>::Value;
    Proc* find(std::uint32_t fd)
    {
        if (fd == workqueue_descriptor)
            return workqueue_.glob ? &workqueue_ : nullptr;
        return fd < entries_.size() && entries_[fd].glob ? &entries_[fd] : nullptr;
    }
    const Proc* find(std::uint32_t fd) const
    { return const_cast<FileTable*>(this)->find(fd); }
    bool contains(std::uint32_t fd) const { return find(fd) != nullptr; }
    template<auto Member> Value<Member>* get(std::uint32_t fd)
    {
        auto* proc = find(fd);
        if (!proc)
            return nullptr;
        auto* owner = field_owner<Member>(*proc);
        if (!owner)
            return nullptr;
        auto& value = owner->*Member;
        return value ? &*value : nullptr;
    }
    template<auto Member> const Value<Member>* get(std::uint32_t fd) const
    { return const_cast<FileTable*>(this)->template get<Member>(fd); }
    template<auto Member> bool has(std::uint32_t fd) const
    { return get<Member>(fd) != nullptr; }
    template<auto Member> Value<Member>& ensure(std::uint32_t fd)
    {
        auto& proc = allocate(fd);
        auto* owner = field_owner<Member>(proc);
        if constexpr (!std::is_same_v<Owner<Member>, Proc> && !std::is_same_v<Owner<Member>, Glob>) {
            if (!owner) {
                assert(std::holds_alternative<typename Glob::EmptyBackend>(proc.glob->backend));
                owner = &proc.glob->backend.template emplace<Owner<Member>>();
            }
        }
        auto& value = owner->*Member;
        if (!value)
            value.emplace();
        return *value;
    }
    template<auto Member> Value<Member>& require(std::uint32_t fd)
    {
        auto* value = get<Member>(fd);
        assert(value);
        return *value;
    }
    template<auto Member> const Value<Member>& require(std::uint32_t fd) const
    { return const_cast<FileTable*>(this)->template require<Member>(fd); }
    template<auto Member, class... Args> std::pair<Value<Member>*, bool> insert(std::uint32_t fd, Args&&... args)
    {
        if (auto* existing = get<Member>(fd))
            return {existing, false};
        auto& value = ensure<Member>(fd);
        if constexpr (sizeof...(Args) != 0)
            value = Value<Member>(std::forward<Args>(args)...);
        else if constexpr (std::is_same_v<Value<Member>, bool>)
            value = true;
        return {&value, true};
    }
    template<auto Member> std::size_t remove(std::uint32_t fd)
    {
        auto* proc = find(fd);
        auto* owner = proc ? field_owner<Member>(*proc) : nullptr;
        if (!owner || !(owner->*Member))
            return 0;
        (owner->*Member).reset();
        return 1;
    }
    void install(std::uint32_t fd, std::shared_ptr<Glob> glob)
    {
        auto& proc = allocate(fd);
        proc = Proc {};
        proc.glob = std::move(glob);
    }
    void duplicate(std::uint32_t source, std::uint32_t destination)
    {
        auto* proc = find(source);
        assert(proc);
        auto glob = proc->glob;
        install(destination, std::move(glob));
    }
    bool release(std::uint32_t fd)
    {
        auto* proc = find(fd);
        if (!proc)
            return false;
        *proc = Proc {};
        return true;
    }
    std::vector<std::uint32_t> descriptors() const
    {
        std::vector<std::uint32_t> result;
        for (std::uint32_t fd = 0; fd < entries_.size(); ++fd)
            if (entries_[fd].glob)
                result.push_back(fd);
        return result;
    }
    void clear() { entries_.clear(); workqueue_ = Proc {}; }
    void clear_workqueue() { workqueue_ = Proc {}; }
    template<auto Member> auto entries()
    {
        using Item = std::pair<std::uint32_t, Value<Member>&>;
        std::vector<Item> result;
        for (std::uint32_t fd = 0; fd < entries_.size(); ++fd)
            if (auto* value = get<Member>(fd))
                result.emplace_back(fd, *value);
        if (auto* value = get<Member>(workqueue_descriptor))
            result.emplace_back(workqueue_descriptor, *value);
        return result;
    }
    template<auto Member> auto entries() const
    {
        using Item = std::pair<std::uint32_t, const Value<Member>&>;
        std::vector<Item> result;
        for (std::uint32_t fd = 0; fd < entries_.size(); ++fd)
            if (const auto* value = get<Member>(fd))
                result.emplace_back(fd, *value);
        if (const auto* value = get<Member>(workqueue_descriptor))
            result.emplace_back(workqueue_descriptor, *value);
        return result;
    }
    template<auto Member> std::size_t field_count() const { return entries<Member>().size(); }
private:
    template<auto Member> static Owner<Member>* field_owner(Proc& proc)
    {
        if constexpr (std::is_same_v<Owner<Member>, Proc>)
            return &proc;
        else if constexpr (std::is_same_v<Owner<Member>, Glob>)
            return proc.glob.get();
        else
            return std::get_if<Owner<Member>>(&proc.glob->backend);
    }
    Proc& allocate(std::uint32_t fd)
    {
        if (fd == workqueue_descriptor) {
            if (!workqueue_.glob)
                workqueue_.glob = std::make_shared<Glob>();
            return workqueue_;
        }
        assert(fd < 1U << 20U);
        if (fd >= entries_.size())
            entries_.resize(static_cast<std::size_t>(fd) + 1U);
        auto& proc = entries_[fd];
        if (!proc.glob)
            proc.glob = std::make_shared<Glob>();
        return proc;
    }
    std::vector<Proc> entries_;
    Proc workqueue_;
};
} // namespace ilemu
