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
#include <map>
#include <memory>
#include <optional>
#include <utility>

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
    BasicVmMap(const BasicVmMap&) = default;
    BasicVmMap& operator=(const BasicVmMap&) = default;
    BasicVmMap(BasicVmMap&& other) noexcept { *this = std::move(other); }
    BasicVmMap& operator=(BasicVmMap&& other) noexcept
    {
        if (this != &other) {
            clear();
            regions_.swap(other.regions_);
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
    [[nodiscard]] bool overlaps(Address start, std::uint64_t end,
        MemoryPermission access = MemoryPermission::None) const;
    [[nodiscard]] std::optional<MappingRegion> region_at_or_after(
        Address address) const;
    [[nodiscard]] std::optional<RegionSummary> region_summary_at(Address address) const
    {
        if (const auto* summary = cached_summary(address))
            return *summary;
        return lookup_summary(address);
    }
    [[nodiscard]] std::size_t page_count(std::uint32_t page_size) const;
    [[nodiscard]] std::size_t region_count() const { return regions_.size(); }
    bool has_purgable_regions() const { return purgable_regions_ != 0; }
    void clear() { regions_.clear(); purgable_regions_ = 0; invalidate_cache(); }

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
    [[nodiscard]] std::optional<RegionSummary> lookup_summary(Address address) const;
    void coalesce(Address start, std::uint64_t end);
    void invalidate_cache() const noexcept
    {
        valid_summaries_ = 0;
        recent_count_ = 0;
    }
    // Index by the requested page, not the region base. Real maps contain
    // large aligned ranges, so mix page strides into the top six bits.
    static constexpr std::size_t summary_index(Address address) noexcept
    {
        return ((std::uint64_t { address } >> 12) * 0x9e3779b97f4a7c15ULL) >> 58;
    }
    void cache_summary(Address address, const RegionSummary& summary) const noexcept
    {
        const auto index = summary_index(address);
        valid_summaries_ |= std::uint64_t { 1 } << index;
        summary_cache_[index] = summary;
        remember(summary);
    }
    void remember(const RegionSummary& summary) const noexcept
    {
        if (recent_count_ < recent_.size())
            ++recent_count_;
        for (auto i = recent_count_ - 1; i > 0; --i)
            recent_[i] = recent_[i - 1];
        recent_[0] = summary;
    }

    std::map<Address, Region> regions_;
    std::size_t purgable_regions_ {};
    [[nodiscard]] const RegionSummary* cached_summary(Address address) const noexcept
    {
        const auto contains = [address](const RegionSummary& region) {
            return address >= region.address && address < region.end;
        };
        // The last interval also covers sequential reads crossing pages.
        for (std::size_t i = 0; i < recent_count_; ++i) {
            if (contains(recent_[i])) {
                if (i)
                    std::swap(recent_[0], recent_[i]);
                return &recent_[0];
            }
        }
        const auto index = summary_index(address);
        if (!(valid_summaries_ & (std::uint64_t { 1 } << index)) ||
            !contains(summary_cache_[index]))
            return nullptr;
        remember(summary_cache_[index]);
        return &recent_[0];
    }
    mutable std::array<RegionSummary, 8> recent_ {};
    mutable std::size_t recent_count_ {};
    mutable std::uint64_t valid_summaries_ {};
    mutable std::array<RegionSummary, 64> summary_cache_ {};
};

using VmMap = BasicVmMap<std::uint32_t>;
using VmMap64 = BasicVmMap<std::uint64_t>;

extern template class BasicVmMap<std::uint32_t>;
extern template class BasicVmMap<std::uint64_t>;

} // namespace ilemu
