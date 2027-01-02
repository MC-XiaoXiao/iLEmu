// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace ilemu {

// Small scheduler tables iterate in ascending slot order. Insertions and
// erasures invalidate iterators like vector, including the old end iterator.
template<class T>
class FlatSlotMap {
    using Slot = std::uint32_t;
    using Entry = std::pair<Slot, T>;
    using Iterator = typename std::vector<Entry>::iterator;
    std::vector<Entry> entries_;

public:
    auto begin() { return entries_.begin(); }
    auto end() { return entries_.end(); }
    auto begin() const { return entries_.begin(); }
    auto end() const { return entries_.end(); }
    auto size() const { return entries_.size(); }
    bool empty() const { return entries_.empty(); }
    void clear() { entries_.clear(); }
    auto lower_bound(Slot key)
    {
        return std::ranges::lower_bound(entries_, key, {}, &Entry::first);
    }
    auto find(Slot key)
    {
        const auto it = lower_bound(key);
        return it != end() && it->first == key ? it : end();
    }
    auto find(Slot key) const
    {
        const auto it = std::ranges::lower_bound(entries_, key, {}, &Entry::first);
        return it != end() && it->first == key ? it : end();
    }
    bool contains(Slot key) const { return find(key) != end(); }
    template<class U>
    std::pair<Iterator, bool> try_emplace(Slot key, U&& value)
    {
        const auto it = lower_bound(key);
        if (it != end() && it->first == key)
            return { it, false };
        return { entries_.emplace(it, key, std::forward<U>(value)), true };
    }
    auto emplace(Slot key, T value) { return try_emplace(key, std::move(value)); }
    auto insert_or_assign(Slot key, T value)
    {
        auto result = try_emplace(key, std::move(value));
        if (!result.second)
            result.first->second = std::move(value);
        return result;
    }
    auto erase(Iterator it) { return entries_.erase(it); }
    auto erase(Iterator first, Iterator last) { return entries_.erase(first, last); }
    std::size_t erase(Slot key)
    {
        const auto it = find(key);
        if (it == end())
            return 0;
        erase(it);
        return 1;
    }
};

} // namespace ilemu
