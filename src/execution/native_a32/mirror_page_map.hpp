/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "execution/native_memory.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <bit>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <utility>

namespace ilemu::execution::native_a32 {

class DataAliasBacking;

// Private RW pages publish whole pages. Shared and COW pages need
// a pre-store image for merging. Executable pages must remain readable.
class MirrorImage {
public:
    using View = std::span<const std::byte, native_page_size>;

    explicit MirrorImage(NativePage&& page) { reset(std::move(page)); }
    MirrorImage(MirrorImage&&) noexcept = default;
    MirrorImage(const MirrorImage& other)
    {
        if (other.retained())
            owned_ = std::make_unique<NativePageBytes>(other.copy());
    }

    bool retained() const noexcept { return owned_ || pinned_; }

    void reset(NativePage&& page)
    {
        if (page.private_write_safe && !page.shared_storage &&
            page.permissions == (unsigned(NativeAccess::Read) | unsigned(NativeAccess::Write))) {
            owned_.reset();
            pinned_.reset();
        } else if (page.immutable_image) {
            pinned_ = std::move(page.immutable_image);
            owned_.reset();
        } else {
            if (!owned_)
                owned_ = std::make_unique_for_overwrite<NativePageBytes>();
            *owned_ = page.bytes;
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
        std::ranges::copy(view(), bytes.begin());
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
    std::unique_ptr<NativePageBytes> owned_;
};

struct MirrorPage : NativePageState {
    explicit MirrorPage(NativePage&& page, std::shared_ptr<DataAliasBacking> backing = {})
        : NativePageState(std::move(page)), bytes(std::move(page)), alias(std::move(backing)) {}

    NativePage snapshot(const NativePageBytes& staged) const
    {
        return { *this, staged, {} };
    }

    MirrorImage bytes;
    std::shared_ptr<DataAliasBacking> alias = {};
    std::optional<std::uint64_t> incoming_generation;
    bool runner_current = false;
    bool dirty = false;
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
        Bitmap bitmap;
        std::array<std::unique_ptr<Entry>, width> entries;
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
        return { this, leaf && !(base % page_bytes) ? leaf->entries[number % width].get() : nullptr };
    }
    bool contains(std::uint32_t base) { return find(base) != end(); }

    MirrorPage& at(std::uint32_t base)
    {
        const auto page = find(base);
        if (page == end())
            throw std::out_of_range("native-a32 mirror page is missing");
        return page->second;
    }

    std::pair<iterator, bool> emplace(std::uint32_t base, MirrorPage&& snapshot)
    {
        if (base % page_bytes)
            throw std::invalid_argument("unaligned native-a32 mirror page");
        const auto number = base / page_bytes;
        auto& leaf = leaves_[number / width];
        if (!leaf)
            leaf = std::make_unique<Leaf>();
        auto& entry = leaf->entries[number % width];
        if (entry)
            return { iterator(this, entry.get()), false };
        entry = std::make_unique<Entry>(base, std::move(snapshot));
        leaf->bitmap.set(number % width);
        bitmap_.set(number / width);
        ++size_;
        return { iterator(this, entry.get()), true };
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
        leaf->entries[number % width].reset();
        leaf->bitmap.reset(number % width);
        if (!leaf->bitmap.occupied) {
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
        auto offset = leaves_[index]->bitmap.next(index == number / width ? number % width : 0);
        if (offset == width) {
            index = bitmap_.next(index + 1);
            if (index == width)
                return end();
            offset = leaves_[index]->bitmap.next(0);
        }
        return { this, leaves_[index]->entries[offset].get() };
    }
};

} // namespace ilemu::execution::native_a32
