/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "execution/native_memory.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <bit>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ilemu::execution::native_a32 {

class DataAliasBacking;

// Private RW pages publish whole pages. Shared and COW pages need
// a pre-store image for merging. Executable pages must remain readable.
class MirrorImage {
public:
    using View = std::span<const std::byte, native_page_size>;

    explicit MirrorImage(NativePage&& page, bool alias = false)
    {
        if (!alias)
            reset(std::move(page));
    }
    MirrorImage(MirrorImage&&) noexcept = default;
    MirrorImage(const MirrorImage& other)
    {
        pinned_ = other.pinned_;
        if (other.owned_)
            allocate() = *other.owned_;
    }

    bool retained() const noexcept { return owned_ || pinned_; }

    bool owned() const noexcept { return !!owned_; }
    void clear() noexcept
    {
        owned_.reset();
        pinned_.reset();
    }

    void reset(NativePage&& page, bool same_image = false)
    {
        // A read-only data mirror must fault and obtain a fresh snapshot
        // before a store. Only instruction inspection or a merge needs bytes.
        constexpr unsigned write = unsigned(NativeAccess::Write);
        constexpr unsigned exec = unsigned(NativeAccess::Execute);
        if (!(page.permissions & exec) && (!(page.permissions & write) ||
                (page.private_write_safe && !page.shared_storage))) {
            clear();
        } else if (page.immutable_image) {
            pinned_ = std::move(page.immutable_image);
            owned_.reset();
        } else if (!owned_ || !same_image) {
            (owned_ ? *owned_ : allocate()) = page.bytes;
            pinned_.reset();
        }
    }

    View view() const
    {
        if (!retained())
            throw std::logic_error("native-a32 private mirror has no merge baseline");
        return pinned_ ? View { pinned_.get(), native_page_size } : View { *owned_ };
    }

    NativePageBytes copy() const
    {
        NativePageBytes bytes;
        std::memcpy(bytes.data(), view().data(), native_page_size);
        return bytes;
    }

    NativePageBytes& writable()
    {
        if (!owned_)
            throw std::logic_error("native-a32 store to immutable mirror");
        return *owned_;
    }

    const std::byte& front() const { return view().front(); }
    const std::byte& operator[](std::size_t index) const { return view()[index]; }
    std::byte& operator[](std::size_t index) { return writable()[index]; }
    operator NativePageBytes() const { return copy(); }

private:
    std::shared_ptr<const std::byte> pinned_;
    struct DeleteBaseline {
        void operator()(NativePageBytes* bytes) const noexcept
        {
            delete bytes;
            native_memory_census.mirror_owned_baseline_pages.fetch_sub(1, std::memory_order_relaxed);
        }
    };
    std::unique_ptr<NativePageBytes, DeleteBaseline> owned_;

    NativePageBytes& allocate()
    {
        owned_.reset(new NativePageBytes);
        native_memory_census.mirror_owned_baseline_pages.fetch_add(1, std::memory_order_relaxed);
        return *owned_;
    }
};

struct MirrorPage : NativePageState {
    explicit MirrorPage(NativePage&& page, std::shared_ptr<DataAliasBacking> backing = {})
        : NativePageState(std::move(page)), bytes(std::move(page), !!backing), alias(std::move(backing)) {}

    MirrorImage bytes;
    std::shared_ptr<DataAliasBacking> alias = {};
    std::optional<std::uint64_t> incoming_generation;
    bool runner_current = false;
    bool dirty = false;
    bool concurrent_grant = false;
    bool exclusive_store = false;
    std::uint8_t writebacks = 0;
};

class MirrorPageMap {
    static constexpr unsigned page_bytes = native_page_size;
    static constexpr unsigned width = 1024;
    static constexpr unsigned limit = width * width;
    static_assert(std::uint64_t { limit } * native_page_size == (std::uint64_t { 1 } << 32));
    using Entry = std::pair<const std::uint32_t, MirrorPage>;

    struct Bitmap {
        std::array<std::uint64_t, width / 64> words {};
        unsigned occupied = 0;

        void set(unsigned i)
        {
            words[i / 64] |= 1ULL << (i % 64);
            occupied |= 1U << (i / 64);
        }
        void reset(unsigned i)
        {
            auto& word = words[i / 64];
            word &= ~(1ULL << (i % 64));
            if (!word)
                occupied &= ~(1U << (i / 64));
        }
        unsigned next(unsigned i) const
        {
            if (i >= width)
                return width;
            const auto word = i / 64;
            if (const auto hits = words[word] & (~0ULL << (i % 64)))
                return word * 64 + unsigned(std::countr_zero(hits));
            const auto rest = occupied & (~0U << (word + 1));
            if (!rest)
                return width;
            const auto hit = unsigned(std::countr_zero(rest));
            return hit * 64 + unsigned(std::countr_zero(words[hit]));
        }
    };
    struct Leaf {
        using Ptr = std::unique_ptr<Entry>;
        struct Dense {
            Bitmap bitmap;
            std::array<Ptr, width> entries;
            unsigned count {};
        };
        static constexpr unsigned threshold = 32;
        std::vector<Ptr> sparse;
        std::unique_ptr<Dense> dense;

        static unsigned offset(const Ptr& entry) noexcept
        {
            return entry->first / page_bytes % width;
        }
        auto lower(unsigned i) noexcept
        {
            // Sequential demand faults and read-ahead usually append.
            if (sparse.empty())
                return sparse.end();
            const auto last = offset(sparse.back());
            if (i >= last)
                return i == last ? std::prev(sparse.end()) : sparse.end();
            const auto first = offset(sparse.front());
            if (i <= first)
                return sparse.begin();
            // Read-ahead and consecutive stores produce dense runs even
            // before a leaf reaches the threshold for a full pointer table.
            if (last - first + 1U == sparse.size())
                return sparse.begin() + (i - first);
            return std::ranges::lower_bound(sparse, i, {}, offset);
        }
        Entry* find(unsigned i) noexcept
        {
            if (dense)
                return dense->entries[i].get();
            auto it = lower(i);
            return it != sparse.end() && offset(*it) == i ? it->get() : nullptr;
        }
        Entry* next(unsigned i) noexcept
        {
            if (!dense) {
                auto it = lower(i);
                return it == sparse.end() ? nullptr : it->get();
            }
            auto hit = dense->bitmap.next(i);
            return hit == width ? nullptr : dense->entries[hit].get();
        }
        std::pair<Entry*, bool> emplace(unsigned i, std::uint32_t base, MirrorPage&& page)
        {
            const auto pos = dense ? sparse.end() : lower(i);
            if (dense) {
                if (dense->entries[i])
                    return { dense->entries[i].get(), false };
            } else if (pos != sparse.end() && offset(*pos) == i) {
                return { pos->get(), false };
            }
            auto entry = std::make_unique<Entry>(base, std::move(page));
            auto* inserted = entry.get();
            if (!dense && sparse.size() < threshold) {
                sparse.insert(pos, std::move(entry));
                return { inserted, true };
            }
            if (!dense) {
                dense = std::make_unique<Dense>();
                for (auto& item : sparse) {
                    auto index = offset(item);
                    dense->bitmap.set(index);
                    dense->entries[index] = std::move(item);
                }
                dense->count = threshold;
                sparse.clear(); // Retain capacity for allocation-free demotion.
            }
            dense->entries[i] = std::move(entry);
            dense->bitmap.set(i);
            ++dense->count;
            return { inserted, true };
        }
        bool erase(unsigned i) noexcept
        {
            if (!dense) {
                sparse.erase(lower(i));
                return sparse.empty();
            }
            dense->entries[i].reset();
            dense->bitmap.reset(i);
            if (--dense->count == threshold) {
                for (auto j = dense->bitmap.next(0); j < width; j = dense->bitmap.next(j + 1))
                    sparse.push_back(std::move(dense->entries[j]));
                dense.reset();
            }
            return false;
        }
    };
    Bitmap bitmap_;
    std::array<std::unique_ptr<Leaf>, width> leaves_ {};
    std::size_t size_ = 0;

public:
    class iterator {
        friend class MirrorPageMap;
        MirrorPageMap* owner_ = nullptr;
        Entry* entry_ = nullptr;
        iterator(MirrorPageMap* owner, Entry* entry) : owner_(owner), entry_(entry) {}
    public:
        using iterator_category = std::forward_iterator_tag;
        using value_type = Entry;
        using difference_type = std::ptrdiff_t;
        using pointer = Entry*;
        using reference = Entry&;
        iterator() = default;
        explicit operator bool() const noexcept { return entry_ != nullptr; }
        bool operator==(const iterator&) const = default;
        pointer operator->() const { return entry_; }
        reference operator*() const { return *entry_; }
        iterator& operator++() { return *this = owner_->next(entry_->first / page_bytes + 1); }
        iterator operator++(int) { auto copy = *this; ++*this; return copy; }
    };

    iterator begin() noexcept { return next(0); }
    iterator end() noexcept { return { this, nullptr }; }
    std::size_t size() const noexcept { return size_; }

    iterator lower_bound(std::uint32_t base) noexcept
    {
        return next(base / page_bytes + (base % page_bytes != 0));
    }
    iterator find(std::uint32_t base) noexcept
    {
        const auto number = base / page_bytes;
        const auto& leaf = leaves_[number / width];
        return { this, leaf && !(base % page_bytes) ? leaf->find(number % width) : nullptr };
    }
    bool contains(std::uint32_t base) { return find(base) != end(); }

    iterator checked_find(std::uint32_t base)
    {
        const auto page = find(base);
        if (page == end())
            throw std::out_of_range("native-a32 mirror page is missing");
        return page;
    }
    MirrorPage& at(std::uint32_t base) { return checked_find(base)->second; }

    std::pair<iterator, bool> emplace(std::uint32_t base, MirrorPage&& snapshot)
    {
        if (base % page_bytes)
            throw std::invalid_argument("unaligned native-a32 mirror page");
        const auto number = base / page_bytes;
        auto& leaf = leaves_[number / width];
        if (!leaf)
            leaf = std::make_unique<Leaf>();
        const auto [entry, inserted] = leaf->emplace(number % width, base, std::move(snapshot));
        if (inserted) {
            bitmap_.set(number / width);
            ++size_;
        }
        return { iterator(this, entry), inserted };
    }
    void erase(std::uint32_t base)
    {
        if (const auto page = find(base); page != end())
            erase(page);
    }
    void erase(iterator page)
    {
        const auto number = page->first / page_bytes;
        auto& leaf = leaves_[number / width];
        if (leaf->erase(number % width)) {
            bitmap_.reset(number / width);
            leaf.reset();
        }
        --size_;
    }
    void clear()
    {
        leaves_ = {};
        bitmap_ = {};
        size_ = 0;
    }

private:
    iterator next(unsigned number) noexcept
    {
        auto index = bitmap_.next(number / width);
        if (index == width)
            return end();
        if (auto* entry = leaves_[index]->next(index == number / width ? number % width : 0))
            return { this, entry };
        index = bitmap_.next(index + 1);
        return index == width ? end() : iterator(this, leaves_[index]->next(0));
    }
};

} // namespace ilemu::execution::native_a32
