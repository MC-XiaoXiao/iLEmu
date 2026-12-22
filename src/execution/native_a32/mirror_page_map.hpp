/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "execution/native_memory.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <utility>

namespace ilemu::execution::native_a32 {

class DataAliasBacking;

// The address-space lease supplies a pin only for unmodified immutable
// mappings. Writable mirrors need a separate pre-store image for merging.
class MirrorImage {
public:
    using View = std::span<const std::byte, native_page_size>;

    explicit MirrorImage(NativePage&& page) { reset(std::move(page)); }
    MirrorImage(MirrorImage&&) noexcept = default;
    MirrorImage(const MirrorImage& other)
        : owned_(std::make_unique<NativePageBytes>(other.copy())) {}

    void reset(NativePage&& page)
    {
        if (page.immutable_image) {
            pinned_ = std::move(page.immutable_image);
            owned_.reset();
        } else {
            if (!owned_)
                owned_ = std::make_unique_for_overwrite<NativePageBytes>();
            *owned_ = page.bytes;
            pinned_.reset();
        }
    }

    View view() const noexcept
    {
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

    NativePage snapshot() const
    {
        return { *this, bytes.copy(), {} };
    }

    MirrorImage bytes;
    std::shared_ptr<DataAliasBacking> alias = {};
    bool dirty = false;
    bool exclusive_store = false;
    std::uint8_t writebacks = 0;
};

class MirrorPageMap {
    using Tree = std::map<std::uint32_t, MirrorPage>;
    // The out-of-range key keeps a value-initialized iterator from
    // being returned even for malformed lookup addresses.
    struct CachedPage {
        std::uint64_t base = std::uint64_t { 1 } << 32U;
        Tree::iterator position {};
    };

public:
    using iterator = Tree::iterator;

    MirrorPageMap() = default;
    MirrorPageMap(const MirrorPageMap&) = delete;
    MirrorPageMap& operator=(const MirrorPageMap&) = delete;

    iterator begin() noexcept { return pages_.begin(); }
    iterator end() noexcept { return pages_.end(); }
    std::size_t size() const noexcept { return pages_.size(); }

    // Validation scans can cover thousands of cold pages. Preserve the hot entries.
    iterator lower_bound(std::uint32_t base) { return pages_.lower_bound(base); }
    iterator find_uncached(std::uint32_t base) { return pages_.find(base); }

    iterator find(std::uint32_t base)
    {
        auto& cached = slot(base);
        if (cached.base != base)
            cached = { base, pages_.find(base) };
        return cached.position;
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
        const auto insertion = pages_.emplace(base, std::move(snapshot));
        slot(base) = { base, insertion.first };
        return insertion;
    }

    void erase(std::uint32_t base)
    {
        const auto page = find(base);
        if (page != end())
            erase(page);
    }

    void erase(iterator page)
    {
        auto& cached = slot(page->first);
        if (cached.base == page->first)
            cached = {};
        pages_.erase(page);
    }

    void clear()
    {
        cache_.fill({});
        pages_.clear();
    }

private:
    CachedPage& slot(std::uint32_t base) noexcept
    {
        const auto number = base / native_page_size;
        const auto folded = number ^ (number >> 6U) ^ (number >> 12U);
        return cache_[folded % cache_.size()];
    }

    Tree pages_;
    // The tree preserves address-order refresh and stable iterators for
    // the shared index. The cache serves repeated instruction and dirty-page lookups.
    std::array<CachedPage, 64> cache_ {};
};

} // namespace ilemu::execution::native_a32
