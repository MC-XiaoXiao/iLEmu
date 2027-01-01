// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage guest virtual-memory intervals, protections and mapping
// operations.

#pragma once

#include <cstddef>
#include <cstdint>
#include <array>
#include <bitset>
#include <atomic>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "foundation/memory_permission.hpp"

namespace ilemu {

class VmPurgableObject;

enum class VmInheritance : std::uint8_t {
    Share = 0,
    Copy = 1,
    None = 2,
};

// Creation attributes are independent of current access permissions. In
// particular, initializing a maximum must not grant or trim current access.
struct VmMappingAttributes {
    MemoryPermission maximum_permissions { MemoryPermission::Read |
        MemoryPermission::Write | MemoryPermission::Execute };
    VmInheritance inheritance { VmInheritance::Copy };
};

// Compact, non-overlapping vm_map-style metadata. Callers retain their own
// synchronization; this class only owns mapping, protection, and fork
// inheritance intervals.
template <typename Address>
class BasicVmMap {
public:
    BasicVmMap() = default;
    BasicVmMap(const BasicVmMap& other) { *this = other; }
    BasicVmMap& operator=(const BasicVmMap& other)
    {
        if (this != &other) {
            if (other.storage_)
                other.storage_->published.store(true, std::memory_order_release);
            storage_ = other.storage_;
            mapped_bytes_ = other.mapped_bytes_;
            purgable_regions_ = other.purgable_regions_;
            invalidate_cache();
        }
        return *this;
    }
    BasicVmMap(BasicVmMap&& other) noexcept { *this = std::move(other); }
    BasicVmMap& operator=(BasicVmMap&& other) noexcept
    {
        if (this != &other) {
            clear();
            storage_ = std::move(other.storage_);
            mapped_bytes_ = std::exchange(other.mapped_bytes_, 0);
            purgable_regions_ = std::exchange(other.purgable_regions_, 0);
            other.invalidate_cache();
        }
        return *this;
    }

    struct MappingRegion {
        Address address { };
        std::uint64_t end { };
        MemoryPermission permissions { MemoryPermission::None };
        VmInheritance inheritance { VmInheritance::Copy };
        MemoryPermission maximum_permissions { MemoryPermission::Read |
            MemoryPermission::Write | MemoryPermission::Execute };
        std::shared_ptr<VmPurgableObject> purgable { };
    };
    struct RegionSummary {
        Address address { };
        std::uint64_t end { };
        MemoryPermission permissions { MemoryPermission::None };
        bool purgable { };
    };

    void map_or(Address start, std::uint64_t end,
        MemoryPermission permissions,
        VmMappingAttributes attributes = {},
        std::shared_ptr<VmPurgableObject> purgable = {});
    void unmap(Address start, std::uint64_t end);
    enum class ProtectionError { None, Unmapped, ProtectionFailure };
    struct ProtectionResult {
        ProtectionError error { ProtectionError::None };
        bool executable_permissions_changed { };
    };
    [[nodiscard]] ProtectionResult protect(Address start, std::uint64_t end,
        MemoryPermission permissions, bool set_maximum = false, bool copy = false);
    [[nodiscard]] bool inherit(Address start, std::uint64_t end,
        VmInheritance inheritance);
    void clear_purgable_for_copy(Address start);

    [[nodiscard]] bool accessible(
        Address start, std::uint64_t end, MemoryPermission access) const;
    [[nodiscard]] bool writable_data(Address start, std::uint64_t end) const;
    [[nodiscard]] bool overlaps(Address start, std::uint64_t end,
        MemoryPermission access = MemoryPermission::None) const;
    [[nodiscard]] std::optional<MappingRegion> region_at_or_after(
        Address address) const;
    // For serialized lookups, retain full metadata without taking another
    // purgable-object reference. A hint includes the known gap before the
    // entry. At its exclusive end a linear VM walk can advance in place.
    [[nodiscard]] std::optional<MappingRegion> cached_region_at_or_after(Address address) const
    {
        const auto describe = [](const auto& it) {
            const auto& [start, region] = *it;
            return MappingRegion { start, region.end, region.permissions,
                region.inheritance, region.maximum_permissions, region.purgable };
        };
        const RegionHint* preceding = nullptr;
        for (std::size_t i = 1; i <= region_hint_count_; ++i) {
            const auto& hint = region_hints_[(next_region_hint_ - i) % region_hints_.size()];
            if (address >= hint.begin && address < hint.end)
                return describe(hint.entry);
            if (address == hint.end)
                preceding = &hint;
        }
        const auto& entries = regions();
        auto it = preceding ? std::next(preceding->entry) : entries.upper_bound(address);
        if (!preceding && it != entries.begin()) {
            const auto previous = std::prev(it);
            if (previous->second.end > address)
                it = previous;
        }
        if (it == entries.end())
            return {};
        region_hints_[next_region_hint_++ % region_hints_.size()] = {
            address < it->first ? address : it->first, it->second.end, it };
        if (region_hint_count_ < region_hints_.size())
            ++region_hint_count_;
        return describe(it);
    }
    [[nodiscard]] std::optional<RegionSummary> region_summary_at(Address address) const
    {
        if (const auto* summary = cached_summary(address))
            return *summary;
        return lookup_summary(address);
    }
    // Fork needs only exceptional intervals. A single ordered walk avoids
    // a tree search and a purgable-object pin for every ordinary region.
    [[nodiscard]] std::vector<MappingRegion> non_copy_regions() const
    {
        std::vector<MappingRegion> result;
        if (!storage_ || !storage_->may_have_non_copy)
            return result;
        for (const auto& [address, region] : regions()) {
            if (region.inheritance != VmInheritance::Copy)
                result.push_back({ address, region.end, region.permissions,
                    region.inheritance, region.maximum_permissions, region.purgable });
        }
        return result;
    }
    [[nodiscard]] std::size_t page_count(std::uint32_t page_size) const;
    [[nodiscard]] std::size_t region_count() const { return regions().size(); }
    [[nodiscard]] std::uint64_t mapped_bytes() const { return mapped_bytes_; }
    bool has_purgable_regions() const { return purgable_regions_ != 0; }
    void clear()
    {
        storage_.reset();
        purgable_regions_ = 0;
        mapped_bytes_ = 0;
        invalidate_cache();
    }

private:
    struct Region {
        std::uint64_t end { };
        MemoryPermission permissions { MemoryPermission::None };
        VmInheritance inheritance { VmInheritance::Copy };
        MemoryPermission maximum_permissions { MemoryPermission::Read |
            MemoryPermission::Write | MemoryPermission::Execute };
        std::shared_ptr<VmPurgableObject> purgable { };
    };

    void split_at(std::uint64_t point);
    template <typename Accept>
    [[nodiscard]] bool covered_by(Address start, std::uint64_t end, Accept accept) const;
    [[nodiscard]] std::optional<RegionSummary> lookup_summary(Address address) const;
    void coalesce(Address start, std::uint64_t end);
    void invalidate_cache() const noexcept
    {
        // All tree edits, including COW detach, split and coalesce, start
        // a new generation. Never inspect iterators from a prior generation.
        region_hint_count_ = next_region_hint_ = 0;
        valid_summaries_.reset();
        recent_regions_ = {};
        recent_next_ = 0;
    }
    // Index by the requested page, not the region base. Real maps contain
    // large aligned ranges, so mix page strides into the top eight bits.
    static constexpr std::size_t summary_index(Address address) noexcept
    {
        return ((std::uint64_t { address } >> 12) * 0x9e3779b97f4a7c15ULL) >> 56;
    }
    void cache_summary(Address address, const RegionSummary& summary) const noexcept
    {
        const auto index = summary_index(address);
        valid_summaries_.set(index);
        summary_cache_[index] = summary;
        recent_regions_[recent_next_++ % recent_regions_.size()] = summary;
    }

    std::uint64_t mapped_bytes_ {};
    using Regions = std::map<Address, Region>;
    struct RegionHint {
        Address begin;
        std::uint64_t end;
        typename Regions::const_iterator entry;
    };
    mutable std::array<RegionHint, 4> region_hints_ {};
    mutable std::size_t region_hint_count_ {}, next_region_hint_ {};
    struct RegionStorage {
        Regions entries;
        // Publication is sticky. A departing reader never grants another
        // owner permission to mutate an interval tree it has observed.
        std::atomic<bool> published {};
        // Conservative across unmap. Copy-only maps skip the fork walk.
        bool may_have_non_copy {};
        RegionStorage() = default;
        RegionStorage(const RegionStorage& source)
            : entries(source.entries), may_have_non_copy(source.may_have_non_copy) {}
    };
    std::shared_ptr<RegionStorage> storage_;
    [[nodiscard]] const Regions& regions() const noexcept
    {
        static const Regions empty;
        return storage_ ? storage_->entries : empty;
    }
    [[nodiscard]] Regions& writable_regions()
    {
        if (!storage_)
            storage_ = std::make_shared<RegionStorage>();
        else if (storage_->published.load(std::memory_order_acquire))
            storage_ = std::make_shared<RegionStorage>(*storage_);
        return storage_->entries;
    }
    std::size_t purgable_regions_ {};
    [[nodiscard]] const RegionSummary* cached_summary(Address address) const noexcept
    {
        const auto contains = [address](const RegionSummary& region) {
            return address >= region.address && address < region.end;
        };
        // Successive permission checks commonly concern the just-filled
        // region. Walk the existing ring newest first without moving entries.
        for (std::size_t i = 1; i <= recent_regions_.size(); ++i) {
            const auto& region = recent_regions_[(recent_next_ - i) % recent_regions_.size()];
            if (contains(region))
                return &region;
        }
        const auto index = summary_index(address);
        if (!valid_summaries_[index] || !contains(summary_cache_[index]))
            return nullptr;
        auto& slot = recent_regions_[recent_next_++ % recent_regions_.size()];
        slot = summary_cache_[index];
        return &slot;
    }
    mutable std::array<RegionSummary, 4> recent_regions_ {};
    mutable std::size_t recent_next_ {};
    mutable std::bitset<256> valid_summaries_;
    mutable std::array<RegionSummary, 256> summary_cache_ {};
};

using VmMap = BasicVmMap<std::uint32_t>;
using VmMap64 = BasicVmMap<std::uint64_t>;

extern template class BasicVmMap<std::uint32_t>;
extern template class BasicVmMap<std::uint64_t>;

} // namespace ilemu
