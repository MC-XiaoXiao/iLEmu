// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage guest virtual-memory intervals, protections and mapping
// operations.

#include "foundation/vm_map.hpp"

#include <algorithm>
#include <iterator>
#include <limits>

namespace ilemu {
namespace {

    template <typename Address>
    constexpr std::uint64_t address_space_end()
    {
        constexpr auto limit = std::numeric_limits<Address>::max();
        if constexpr (limit == std::numeric_limits<std::uint64_t>::max())
            return limit;
        return std::uint64_t { limit } + 1;
    }

    template <typename Address>
    [[nodiscard]] bool valid_range(Address start, std::uint64_t end)
    {
        return end > start && end <= address_space_end<Address>();
    }

} // namespace

template <typename Address>
void BasicVmMap<Address>::split_at(std::uint64_t point)
{
    if (point == 0 || point >= address_space_end<Address>() || regions_.empty())
        return;
    const auto after = regions_.upper_bound(static_cast<Address>(point));
    if (after == regions_.begin())
        return;
    const auto containing = std::prev(after);
    if (point <= containing->first || point >= containing->second.end)
        return;
    const auto previous = containing->second;
    containing->second.end = point;
    regions_.emplace(static_cast<Address>(point), previous);
    purgable_regions_ += bool(previous.purgable);
}

template <typename Address>
void BasicVmMap<Address>::coalesce(Address start, std::uint64_t end)
{
    // Like vm_map_simplify_range, include both neighbours of the changed
    // range. Entries outside it were already coalesced.
    auto current = regions_.lower_bound(start);
    if (current != regions_.begin())
        --current;
    while (current != regions_.end()) {
        const auto next = std::next(current);
        if (next == regions_.end() || next->first > end)
            break;
        if (current->second.end == next->first &&
            current->second.permissions == next->second.permissions &&
            current->second.maximum_permissions == next->second.maximum_permissions &&
            current->second.inheritance == next->second.inheritance &&
            current->second.purgable == next->second.purgable) {
            current->second.end = next->second.end;
            purgable_regions_ -= bool(next->second.purgable);
            regions_.erase(next);
        } else {
            current = next;
        }
    }
}

template <typename Address>
void BasicVmMap<Address>::map_or(
    Address start, std::uint64_t end, MemoryPermission permissions,
    VmMappingAttributes attributes, std::shared_ptr<VmPurgableObject> purgable)
{
    invalidate_cache();
    if (!valid_range(start, end))
        return;
    split_at(start);
    split_at(end);

    std::uint64_t cursor = start;
    auto region = regions_.lower_bound(start);
    while (cursor < end) {
        if (region == regions_.end() || region->first > cursor) {
            const auto gap_end =
                region == regions_.end()
                    ? end
                    : std::min<std::uint64_t>(end, region->first);
            regions_.emplace_hint(region, static_cast<Address>(cursor),
                Region { gap_end, permissions, attributes.inheritance,
                    attributes.maximum_permissions, purgable });
            purgable_regions_ += bool(purgable);
            mapped_bytes_ += gap_end - cursor;
            cursor = gap_end;
            continue;
        }
        // Layering internal mappings must preserve an existing limit.
        region->second.permissions |= permissions;
        cursor = region->second.end;
        ++region;
    }
    coalesce(start, end);
}

template <typename Address>
void BasicVmMap<Address>::unmap(Address start, std::uint64_t end)
{
    invalidate_cache();
    if (!valid_range(start, end))
        return;
    split_at(start);
    split_at(end);
    auto region = regions_.lower_bound(start);
    while (region != regions_.end() && region->first < end) {
        purgable_regions_ -= bool(region->second.purgable);
        mapped_bytes_ -= region->second.end - region->first;
        region = regions_.erase(region);
    }
}

template <typename Address>
typename BasicVmMap<Address>::ProtectionResult BasicVmMap<Address>::protect(
    Address start, std::uint64_t end,
    MemoryPermission permissions, bool set_maximum, bool copy)
{
    invalidate_cache();
    if (!valid_range(start, end))
        return { ProtectionError::Unmapped };
    auto region = regions_.upper_bound(start);
    if (region == regions_.begin())
        return { ProtectionError::Unmapped };
    --region;
    // XNU vm_map_protect validates every entry before clipping or modifying.
    for (std::uint64_t cursor = start; cursor < end; ++region) {
        if (region == regions_.end() || region->first > cursor ||
            region->second.end <= cursor)
            return { ProtectionError::Unmapped };
        const auto maximum = region->second.maximum_permissions |
            (copy ? MemoryPermission::Write : MemoryPermission::None);
        if (!has_permission(maximum, permissions))
            return { ProtectionError::ProtectionFailure };
        cursor = region->second.end;
    }
    split_at(start);
    split_at(end);
    ProtectionResult result;
    for (region = regions_.lower_bound(start);
        region != regions_.end() && region->first < end; ++region) {
        auto& entry = region->second;
        const auto previous = entry.permissions;
        if (copy)
            entry.maximum_permissions |= MemoryPermission::Write;
        if (set_maximum) {
            entry.maximum_permissions = permissions;
            entry.permissions = static_cast<MemoryPermission>(
                static_cast<unsigned>(previous) & static_cast<unsigned>(permissions));
        } else {
            entry.permissions = permissions;
        }
        result.executable_permissions_changed |= previous != entry.permissions &&
            (has_permission(previous, MemoryPermission::Execute) ||
                has_permission(entry.permissions, MemoryPermission::Execute));
    }
    coalesce(start, end);
    return result;
}

template <typename Address>
bool BasicVmMap<Address>::inherit(
    Address start, std::uint64_t end, VmInheritance inheritance)
{
    invalidate_cache();
    // XNU vm_map_inherit updates entries and skips unmapped holes.
    if (!valid_range(start, end))
        return false;
    split_at(start);
    split_at(end);
    for (auto region = regions_.lower_bound(start);
        region != regions_.end() && region->first < end; ++region) {
        region->second.inheritance = inheritance;
    }
    coalesce(start, end);
    return true;
}

template <typename Address>
void BasicVmMap<Address>::clear_purgable_for_copy(Address start)
{
    invalidate_cache();
    if (const auto region = regions_.find(start); region != regions_.end()) {
        purgable_regions_ -= bool(region->second.purgable);
        region->second.purgable.reset();
    }
}

template <typename Address>
bool BasicVmMap<Address>::accessible(
    Address start, std::uint64_t end, MemoryPermission access) const
{
    if (!valid_range(start, end))
        return false;
    if (const auto* summary = cached_summary(start); summary && end <= summary->end)
        return has_permission(summary->permissions, access);
    auto after = regions_.upper_bound(start);
    if (after == regions_.begin())
        return false;
    auto region = std::prev(after);
    std::uint64_t cursor = start;
    while (cursor < end) {
        if (region == regions_.end() || region->first > cursor ||
            region->second.end <= cursor ||
            !has_permission(region->second.permissions, access)) {
            return false;
        }
        cursor = region->second.end;
        if (cursor >= end) {
            if (region->first <= start && region->second.end >= end)
                cache_summary(start, RegionSummary { region->first, region->second.end,
                    region->second.permissions, bool(region->second.purgable) });
            return true;
        }
        ++region;
    }
    return true;
}

template <typename Address>
bool BasicVmMap<Address>::overlaps(
    Address start, std::uint64_t end, MemoryPermission access) const
{
    if (!valid_range(start, end))
        return false;
    if (const auto* summary = cached_summary(start); summary && end <= summary->end)
        return access == MemoryPermission::None || has_permission(summary->permissions, access);
    auto region = regions_.lower_bound(start);
    if (region != regions_.begin()) {
        const auto previous = std::prev(region);
        if (previous->second.end > start &&
            has_permission(previous->second.permissions, access))
            return true;
    }
    for (; region != regions_.end() && region->first < end; ++region) {
        if (has_permission(region->second.permissions, access))
            return true;
    }
    return false;
}

template <typename Address>
std::optional<typename BasicVmMap<Address>::MappingRegion>
BasicVmMap<Address>::region_at_or_after(Address address) const
{
    auto region = regions_.upper_bound(address);
    if (region != regions_.begin()) {
        const auto containing = std::prev(region);
        if (containing->second.end > address) {
            return MappingRegion { containing->first, containing->second.end,
                containing->second.permissions,
                containing->second.inheritance, containing->second.maximum_permissions,
                containing->second.purgable };
        }
    }
    if (region == regions_.end())
        return std::nullopt;
    return MappingRegion { region->first, region->second.end,
        region->second.permissions, region->second.inheritance,
        region->second.maximum_permissions, region->second.purgable };
}

template <typename Address>
std::optional<typename BasicVmMap<Address>::RegionSummary>
BasicVmMap<Address>::lookup_summary(Address address) const
{
    auto region = regions_.upper_bound(address);
    if (region == regions_.begin())
        return std::nullopt;
    const auto containing = std::prev(region);
    if (containing->second.end <= address)
        return std::nullopt;
    const RegionSummary summary { containing->first, containing->second.end,
        containing->second.permissions, bool(containing->second.purgable) };
    cache_summary(address, summary);
    return summary;
}

template <typename Address>
std::size_t BasicVmMap<Address>::page_count(std::uint32_t page_size) const
{
    std::uint64_t count = 0;
    for (const auto& [start, region] : regions_) {
        count += (region.end - start) / page_size;
    }
    return static_cast<std::size_t>(count);
}

template class BasicVmMap<std::uint32_t>;
template class BasicVmMap<std::uint64_t>;

} // namespace ilemu
