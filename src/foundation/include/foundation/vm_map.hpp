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
    [[nodiscard]] std::optional<RegionSummary> region_summary_at(
        Address address) const;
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
    void coalesce(Address start, std::uint64_t end);
    void invalidate_cache() const noexcept
    {
        for (auto& slot : summary_cache_) slot.valid = false;
    }
    struct SummaryCacheSlot {
        RegionSummary summary { };
        bool valid { };
    };
    void cache_summary(const RegionSummary& summary) const noexcept
    {
        recent_summary_ = next_summary_cache_++ % summary_cache_.size();
        summary_cache_[recent_summary_] =
            SummaryCacheSlot { summary, true };
    }

    std::map<Address, Region> regions_;
    std::size_t purgable_regions_ {};
    [[nodiscard]] const RegionSummary* cached_summary(Address address) const noexcept
    {
        const auto contains = [address](const auto& slot) {
            return slot.valid && address >= slot.summary.address && address < slot.summary.end;
        };
        if (contains(summary_cache_[recent_summary_]))
            return &summary_cache_[recent_summary_].summary;
        for (std::size_t i = 0; i < summary_cache_.size(); ++i) {
            if (contains(summary_cache_[i])) {
                recent_summary_ = i;
                return &summary_cache_[i].summary;
            }
        }
        return nullptr;
    }
    mutable std::size_t recent_summary_ {};
    mutable std::array<SummaryCacheSlot, 32> summary_cache_ { };
    mutable std::size_t next_summary_cache_ { };
};

using VmMap = BasicVmMap<std::uint32_t>;
using VmMap64 = BasicVmMap<std::uint64_t>;

extern template class BasicVmMap<std::uint32_t>;
extern template class BasicVmMap<std::uint64_t>;

} // namespace ilemu
