// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace ilemu {

// A stop-time snapshot: no counters or allocation on the lookup path.
struct RadixPageTableLayout {
    struct Leaf {
        const void* identity;
        std::size_t pages;
        std::array<std::size_t, 4> quarter_pages;
    };
    std::size_t root_bytes;
    std::size_t leaf_bytes;
    std::size_t pages_per_leaf;
    std::size_t quarter_root_bytes;
    std::size_t quarter_leaf_bytes;
    std::vector<Leaf> leaves;
};

template <typename Value, typename MetadataCopy>
class RadixPageTable {
    static constexpr std::size_t index_bits = 8U;
    static constexpr std::size_t page_bits = 12U;
    static constexpr std::size_t leaf_size = std::size_t { 1 } << index_bits;
    static constexpr std::size_t root_size = std::size_t { 1 } << (32U - page_bits - index_bits);
    static constexpr std::size_t index_count = root_size * leaf_size;
    static constexpr std::size_t word_bits = 64U;
    static constexpr std::size_t leaf_words = leaf_size / word_bits;
    using Entry = std::pair<std::uint32_t, Value>;

    struct Leaf {
        std::array<std::optional<Entry>, leaf_size> entries;
        std::array<std::uint64_t, leaf_words> occupied { };
        std::array<std::atomic<std::uint64_t>, leaf_words> copy_ranges { };
        std::atomic_bool immutable { };
        std::size_t size { };

        Leaf() = default;
        Leaf(const Leaf& source)
            : entries { source.entries }, occupied { source.occupied },
              size { source.size }
        {
            for (std::size_t word = 0; word < leaf_words; ++word) {
                const auto copies =
                    source.copy_ranges[word].load(std::memory_order_acquire);
                auto occupied_word = occupied[word];
                while (occupied_word != 0U) {
                    const auto bit = std::countr_zero(occupied_word);
                    MetadataCopy { }(
                        entries[word * word_bits + bit]->second,
                        (copies & (std::uint64_t { 1 } << bit)) != 0U);
                    occupied_word &= occupied_word - 1U;
                }
            }
        }
    };

public:
    RadixPageTable() = default;
    RadixPageTable(const RadixPageTable& other) { *this = other; }
    RadixPageTable& operator=(const RadixPageTable& other)
    {
        if (this == &other)
            return *this;
        // Published metadata stays readable by the other address space until
        // its last access. Each table detaches before changing a shared leaf.
        for (std::size_t i = 0; i < root_size; ++i) {
            const auto& leaf = other.roots_[i];
            if (leaf)
                leaf->immutable.store(true, std::memory_order_release);
            roots_[i] = leaf;
        }
        size_ = other.size_;
        return *this;
    }
    RadixPageTable(RadixPageTable&&) = default;
    RadixPageTable& operator=(RadixPageTable&&) = default;

    class const_iterator {
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = Entry;
        using difference_type = std::ptrdiff_t;
        using pointer = const Entry*;
        using reference = const Entry&;

        const_iterator() = default;
        [[nodiscard]] reference operator*() const
        {
            return *owner_->roots_[index_ / leaf_size]
                        ->entries[index_ % leaf_size];
        }
        [[nodiscard]] pointer operator->() const { return &**this; }
        const_iterator& operator++()
        {
            index_ = owner_->next_index(index_ + 1U);
            return *this;
        }
        const_iterator operator++(int)
        {
            auto previous = *this;
            ++*this;
            return previous;
        }
        friend bool operator==(
            const const_iterator&, const const_iterator&) = default;

    private:
        friend class RadixPageTable;
        const_iterator(const RadixPageTable* owner, std::size_t index)
            : owner_ { owner }, index_ { index }
        {
        }
        const RadixPageTable* owner_ { };
        std::size_t index_ { index_count };
    };

    [[nodiscard]] const Value* find(std::uint32_t address) const noexcept
    {
        const auto index = static_cast<std::size_t>(address) >> page_bits;
        const auto& leaf = roots_[index / leaf_size];
        if (!leaf)
            return nullptr;
        const auto& entry = leaf->entries[index % leaf_size];
        return entry ? &entry->second : nullptr;
    }

    [[nodiscard]] Value* writable(std::uint32_t address)
    {
        if (!find(address))
            return nullptr;
        const auto index = static_cast<std::size_t>(address) >> page_bits;
        return &writable_leaf(index / leaf_size)
                    .entries[index % leaf_size]->second;
    }

    [[nodiscard]] bool contains(std::uint32_t address) const noexcept
    {
        return find(address) != nullptr;
    }

    template <typename... Arguments>
    std::pair<Value*, bool> try_emplace(
        std::uint32_t address, Arguments&&... arguments)
    {
        assert((address & ((std::uint32_t { 1 } << page_bits) - 1U)) == 0U);
        const auto index = static_cast<std::size_t>(address) >> page_bits;
        auto& leaf = writable_leaf(index / leaf_size);
        auto& entry = leaf.entries[index % leaf_size];
        if (entry)
            return { &entry->second, false };
        entry.emplace(address, Value(std::forward<Arguments>(arguments)...));
        leaf.occupied[(index % leaf_size) / word_bits] |=
            std::uint64_t { 1 } << (index % word_bits);
        ++leaf.size;
        ++size_;
        return { &entry->second, true };
    }

    template <typename Removed>
    void erase_range(
        std::uint32_t address, std::uint64_t end, Removed&& removed)
    {
        const auto first = static_cast<std::size_t>(address) >> page_bits;
        const auto after = static_cast<std::size_t>(end >> page_bits);
        assert(address % (std::uint32_t { 1 } << page_bits) == 0U);
        assert(end % (std::uint64_t { 1 } << page_bits) == 0U);
        for (auto index = first; index < after;) {
            const auto root = index / leaf_size;
            const auto leaf_begin = root * leaf_size;
            const auto range_end = std::min(after, leaf_begin + leaf_size);
            auto& owner = roots_[root];
            if (owner && next_index(index) < range_end) {
                if (index == leaf_begin && range_end == leaf_begin + leaf_size) {
                    for_each_entry(*owner, removed);
                    size_ -= owner->size;
                    owner.reset();
                } else {
                    auto& leaf = writable_leaf(root);
                    for (auto offset = index - leaf_begin;
                        offset < range_end - leaf_begin; ++offset) {
                        if (auto& entry = leaf.entries[offset]) {
                            removed(entry->second);
                            entry.reset();
                            leaf.occupied[offset / word_bits] &=
                                ~(std::uint64_t { 1 } << (offset % word_bits));
                            --leaf.size;
                            --size_;
                        }
                    }
                    if (leaf.size == 0U)
                        owner.reset();
                }
            }
            index = range_end;
        }
    }

    void mark_copy_range(std::uint32_t address, std::uint64_t end) const
    {
        const auto first = static_cast<std::size_t>(address) >> page_bits;
        const auto after = static_cast<std::size_t>(end >> page_bits);
        for (auto index = first; index < after;) {
            const auto root = index / leaf_size;
            const auto leaf_begin = root * leaf_size;
            const auto range_end = std::min(after, leaf_begin + leaf_size);
            if (const auto& leaf = roots_[root]) {
                for (auto offset = index - leaf_begin;
                    offset < range_end - leaf_begin;) {
                    const auto word = offset / word_bits;
                    const auto word_begin = word * word_bits;
                    const auto bit_begin = offset - word_begin;
                    const auto bit_end = std::min(word_bits,
                        range_end - leaf_begin - word_begin);
                    const auto before_end = bit_end == word_bits
                        ? ~std::uint64_t { 0 }
                        : (std::uint64_t { 1 } << bit_end) - 1U;
                    const auto mask = before_end &
                        (~std::uint64_t { 0 } << bit_begin);
                    leaf->copy_ranges[word].fetch_or(mask, std::memory_order_release);
                    offset = word_begin + bit_end;
                }
                leaf->immutable.store(true, std::memory_order_release);
            }
            index = range_end;
        }
    }

    [[nodiscard]] bool copy_required(std::uint32_t address) const noexcept
    {
        const auto index = static_cast<std::size_t>(address) >> page_bits;
        const auto& leaf = roots_[index / leaf_size];
        return leaf &&
            (leaf->copy_ranges[(index % leaf_size) / word_bits].load(
                 std::memory_order_acquire) &
                (std::uint64_t { 1 } << (index % word_bits))) != 0U;
    }

    [[nodiscard]] bool metadata_shared(std::uint32_t address) const noexcept
    {
        const auto& leaf = roots_[(static_cast<std::size_t>(address) >>
                                  page_bits) / leaf_size];
        return leaf && leaf.use_count() != 1U;
    }

    [[nodiscard]] const_iterator begin() const { return { this, next_index(0U) }; }
    [[nodiscard]] const_iterator end() const { return { this, index_count }; }
    [[nodiscard]] const_iterator lower_bound(std::uint32_t address) const
    {
        const auto index = (std::uint64_t { address } +
            ((std::uint64_t { 1 } << page_bits) - 1U)) >> page_bits;
        return { this, next_index(static_cast<std::size_t>(index)) };
    }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] std::size_t leaf_count() const noexcept
    {
        std::size_t count = 0U;
        for (const auto& leaf : roots_)
            count += leaf ? 1U : 0U;
        return count;
    }
    [[nodiscard]] RadixPageTableLayout layout_snapshot() const
    {
        RadixPageTableLayout result { sizeof(*this), sizeof(Leaf), leaf_size,
            sizeof(roots_) * 4U + sizeof(size_),
            sizeof(Leaf) - (leaf_size - leaf_size / 4U) * sizeof(std::optional<Entry>) -
                2U * (leaf_words - leaf_words / 4U) * sizeof(std::uint64_t), {} };
        for (const auto& leaf : roots_) {
            if (!leaf) continue;
            RadixPageTableLayout::Leaf item { leaf.get(), leaf->size, {} };
            for (std::size_t word = 0; word < leaf_words; ++word)
                item.quarter_pages[word / (leaf_words / 4U)] +=
                    std::popcount(leaf->occupied[word]);
            result.leaves.push_back(item);
        }
        return result;
    }
    [[nodiscard]] static std::pair<std::uint64_t, std::uint64_t> copy_statistics()
    {
        return { leaf_copies_.load(std::memory_order_relaxed),
            copied_entries_.load(std::memory_order_relaxed) };
    }
    void swap(RadixPageTable& other) noexcept
    {
        roots_.swap(other.roots_);
        std::swap(size_, other.size_);
    }

private:
    template <typename Function>
    static void for_each_entry(const Leaf& leaf, Function& function)
    {
        for (std::size_t word = 0; word < leaf_words; ++word) {
            auto occupied = leaf.occupied[word];
            while (occupied != 0U) {
                const auto bit = std::countr_zero(occupied);
                function(leaf.entries[word * word_bits + bit]->second);
                occupied &= occupied - 1U;
            }
        }
    }

    [[nodiscard]] Leaf& writable_leaf(std::size_t root)
    {
        auto& owner = roots_[root];
        if (!owner)
            owner = std::make_shared<Leaf>();
        else if (owner->immutable.load(std::memory_order_acquire)) {
            const auto copied = owner->size;
            owner = std::make_shared<Leaf>(*owner);
            leaf_copies_.fetch_add(1U, std::memory_order_relaxed);
            copied_entries_.fetch_add(copied, std::memory_order_relaxed);
        }
        return *owner;
    }

    [[nodiscard]] std::size_t next_index(std::size_t index) const
    {
        while (index < index_count) {
            const auto root = index / leaf_size;
            const auto leaf_begin = root * leaf_size;
            if (const auto& leaf = roots_[root]) {
                auto word = (index % leaf_size) / word_bits;
                auto occupied = leaf->occupied[word] &
                    (~std::uint64_t { 0 } << (index % word_bits));
                for (;;) {
                    if (occupied != 0U)
                        return leaf_begin + word * word_bits +
                               std::countr_zero(occupied);
                    if (++word == leaf_words)
                        break;
                    occupied = leaf->occupied[word];
                }
            }
            index = leaf_begin + leaf_size;
        }
        return index_count;
    }

    inline static std::atomic<std::uint64_t> leaf_copies_ {};
    inline static std::atomic<std::uint64_t> copied_entries_ {};
    std::array<std::shared_ptr<Leaf>, root_size> roots_ { };
    std::size_t size_ { };
};

} // namespace ilemu
