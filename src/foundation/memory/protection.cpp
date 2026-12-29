// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space.hpp"
#include <algorithm>
#include <limits>

namespace ilemu {
AddressSpace::ProtectResult AddressSpace::protect_with_result(
    std::uint32_t address, std::uint32_t size, MemoryPermission permissions,
    bool set_maximum, bool copy)
{
    if (size == 0 || size - 1U > UINT32_MAX - address)
        return { .succeeded = size == 0 };
    constexpr auto mask = std::uint64_t { page_size - 1U };
    const auto first = address & ~static_cast<std::uint32_t>(mask);
    const auto end = (std::uint64_t { address } + size + mask) & ~mask;
    auto lock = write_lock();
    // Reducing a maximum cannot add current permissions. A protection
    // upgrade (including VM_PROT_COPY) must not expose a host reservation.
    if (!set_maximum && permissions != MemoryPermission::None &&
        native_host_load_end_locked(first, end)) {
        if (!vm_map_.accessible(first, end, MemoryPermission::None))
            return {};
        if (!admit_native_mapping_locked(first, end))
            return { .protection_failure = true };
    }
    const auto result = vm_map_.protect(first, end, permissions, set_maximum, copy);
    if (result.error != VmMap::ProtectionError::None)
        return { .protection_failure =
            result.error == VmMap::ProtectionError::ProtectionFailure };
    invalidate_read_guards_locked(first, end);
    immutable_change_locked(first, end);
    note_native_range_change_locked(first, end);
    if (copy)
        privatize_range_locked(first, end);
    // Maximum changes intersect current permissions separately for each entry.
    for (std::uint64_t cursor = first; cursor < end;) {
        const auto region = vm_map_.region_at_or_after(static_cast<std::uint32_t>(cursor));
        const auto region_end = std::min(region->end, end);
        update_shared_permissions_locked(static_cast<std::uint32_t>(cursor), region_end,
            has_permission(region->permissions, MemoryPermission::Write));
        set_page_permissions_locked(static_cast<std::uint32_t>(cursor),
            region_end, region->permissions);
        if (has_permission(region->permissions, MemoryPermission::Write) && native_shared_read_mask()) {
            ensure_unique_page_map_locked();
            visit_pages_locked(static_cast<std::uint32_t>(cursor), region_end,
                [](std::uint32_t, Page& page) {
                    if (page.file_writeback_capable)
                        page.file_writeback = true;
                });
        }
        cursor = region_end;
    }
    refresh_jit_page_range_locked(first, end);
    // VM_PROT_COPY can shadow an entire RX mapping without changing permissions.
    if (result.executable_permissions_changed || copy)
        bump_executable_content_generation_locked();
    if (result.executable_permissions_changed) {
        stamp_instruction_pages_locked(first, end);
        bump_executable_code_generation_locked();
    }
    return { .succeeded = true,
        .executable_permissions_changed = result.executable_permissions_changed };
}

bool AddressSpace::protect(
    std::uint32_t address, std::uint32_t size, MemoryPermission permissions)
{
    return protect_with_result(address, size, permissions).succeeded;
}

unsigned AddressSpace::shared_bucket(const GuestFileBacking* file) noexcept
{
    if (!file || !file->object_identity)
        return 0;
    const auto identity = reinterpret_cast<std::uintptr_t>(file->object_identity.get());
    return static_cast<unsigned>(((identity >> 4) * 0x9e3779b97f4a7c15ULL) >> 58);
}

unsigned AddressSpace::shared_bucket(const Page& page) noexcept
{
    const auto* file = page.backing->file_writeback_.get();
    if (file && file->object_identity)
        return shared_bucket(file);
    const auto group = page.backing->shared_group_id.load(std::memory_order_relaxed);
    return static_cast<unsigned>((group * 0x9e3779b97f4a7c15ULL) >> 58);
}

void AddressSpace::adjust_shared_locked(unsigned bucket, int readers, int writers) noexcept
{
    const auto bit = std::uint64_t { 1 } << bucket;
    const auto adjust = [bit](auto& refs, auto& mask, int delta) {
        if (delta > 0 && ++refs == 1)
            mask.fetch_or(bit, std::memory_order_release);
        if (delta < 0 && --refs == 0)
            mask.fetch_and(~bit, std::memory_order_release);
    };
    adjust(native_shared_read_counts_[bucket], native_shared_read_mask_, readers);
    adjust(native_shared_write_counts_[bucket], native_shared_write_mask_, writers);
}

bool AddressSpace::writable_page_locked(std::uint32_t address) const
{
    return (page_permission_locked(address / page_size) & static_cast<unsigned>(MemoryPermission::Write)) != 0;
}

void AddressSpace::update_shared_permissions_locked(std::uint32_t address, std::uint64_t end, bool writable)
{
    // Both lazy shared files and resident writable aliases own read stripes.
    if (!native_shared_read_mask())
        return;
    split_shared_files_locked(address, end, false);
    const auto adjust = [&](unsigned bucket, std::uint32_t base) {
        if (writable != writable_page_locked(base))
            adjust_shared_locked(bucket, 0, writable ? 1 : -1);
    };
    for (auto it = file_mappings_.lower_bound(address); it != file_mappings_.end() && it->first < end; ++it)
        if (it->second.mode != PageMappingMode::CopyOnWrite && !it->second.needs_copy)
            adjust(shared_bucket(it->second.backing.get()), it->first);
    visit_pages_locked(address, end, [&](std::uint32_t base, const Page& page) {
        if (page.shared_writable)
            adjust(shared_bucket(page), base);
    });
}

void AddressSpace::split_shared_files_locked(std::uint32_t address, std::uint64_t end, bool all)
{
    // Keep demand paging lazy. Split file intervals without duplicating their
    // retained file descriptors or changing neighbouring shared mappings.
    const auto split = [&](std::uint64_t point) {
        if (point >= (std::uint64_t { 1 } << 32U))
            return;
        auto after = file_mappings_.upper_bound(static_cast<std::uint32_t>(point));
        if (after == file_mappings_.begin())
            return;
        auto entry = std::prev(after);
        if (point <= entry->first || point >= entry->second.end)
            return;
        if (!all && (entry->second.mode == PageMappingMode::CopyOnWrite || entry->second.needs_copy))
            return;
        auto right = entry->second;
        right.file_offset += point - entry->first;
        file_mappings_.emplace(static_cast<std::uint32_t>(point), std::move(right));
        file_mapping_hint_ = file_mappings_.end();
        entry->second.end = point;
        // The left interval's end participates in the cached layout identity,
        // even when only the right interval is being protected.
        bump_executable_content_generation_locked();
        if (entry->second.mode != PageMappingMode::CopyOnWrite)
            adjust_shared_locked(shared_bucket(entry->second.backing.get()), 1,
                !entry->second.needs_copy && writable_page_locked(entry->first));
    };
    split(address);
    split(end);
}

void AddressSpace::privatize_range_locked(std::uint32_t address, std::uint64_t end)
{
    split_shared_files_locked(address, end, true);
    update_shared_permissions_locked(address, end, false);
    auto file = file_mappings_.lower_bound(address);
    if (file != file_mappings_.end() && file->first < end &&
        native_file_copy_revision_ != std::numeric_limits<std::uint64_t>::max())
        ++native_file_copy_revision_;
    for (; file != file_mappings_.end() && file->first < end; ++file)
        file->second.needs_copy = true;

    if (!has_pages_locked(address, end))
        return;
    ensure_unique_page_map_locked();
    // Publish previous shared writes before removing their writeback owner.
    // Subsequent writes use the same private-backing detach path as fork.
    static_cast<void>(flush_shared_file_pages_locked(address, end));
    visit_pages_locked(address, end, [](std::uint32_t, Page& page) {
        page.copy_may_observe_shared |= page.shared_writable;
        page.shared_writable = false;
        page.copy_on_write_possible = true;
        page.file_cached |= page.backing && page.backing->file_backed();
        page.file_writeback = false;
        page.file_writeback_capable = false;
    });
}

} // namespace ilemu
