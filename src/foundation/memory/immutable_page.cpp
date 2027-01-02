// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space.hpp"
#include "foundation/file_page_cache.hpp"

#include <algorithm>

namespace ilemu {

std::shared_ptr<GuestPageBacking> FilePageCache::intern_immutable_page(
    std::span<const std::byte> bytes)
{
    if (bytes.size() != guest_memory_page_size)
        return {};
    const Key key { {}, {}, 0, sha256(bytes), 0, guest_memory_page_size,
        true, false, true };
    const std::scoped_lock lock { mutex_ };
    if (auto cached = find_page_locked(key)) {
        if (std::equal(bytes.begin(), bytes.end(), cached->bytes().begin()))
            return cached;
        // A digest collision must never substitute different guest bytes.
        auto uncached = std::make_shared<GuestPageBacking>();
        std::copy(bytes.begin(), bytes.end(), uncached->writable_bytes().begin());
        return uncached;
    }
    auto page = std::make_shared<GuestPageBacking>();
    std::copy(bytes.begin(), bytes.end(), page->writable_bytes().begin());
    insert_page_locked(key, page);
    evict_locked(limits_.maximum_pages);
    return page;
}

bool AddressSpace::copy_in_immutable_page(std::uint32_t address,
    std::span<const std::byte> data)
{
    if (address % page_size != 0 || data.size() != page_size)
        return false;
    auto lock = write_lock();
    if (!range_accessible_locked(address, page_size, MemoryPermission::None))
        return false;
    ensure_unique_page_map_locked();
    auto* initialized = ensure_page_locked(address);
    if (!initialized)
        return false;
    auto& page = *initialized;
    if (page.shared_writable || page.file_writeback_capable) {
        const CopyInOperation operation { address, data };
        return copy_in_batch_locked(std::span { &operation, 1U }, false);
    }
    auto backing = file_page_cache_->intern_immutable_page(data);
    if (!backing)
        return false;
    if (!page.backing)
        record_resident_page_locked();
    note_canonical_page_change_locked(address);
    atlas_pages_.erase(address);
    if (page.copy_may_observe_shared)
        adjust_shared_locked(shared_bucket(page), -1, 0);
    page.copy_may_observe_shared = false;
    page.backing = std::move(backing);
    page.file_cached = true;
    page.copy_on_write_possible = true;
    refresh_jit_page_locked(address);
    mark_written_locked(address, page_size);
    return true;
}

bool AddressSpace::try_copy_in_private_snapshot(std::uint32_t address,
    std::span<const std::byte> data)
{
    // Small or partial copies cost less as plain stores. Bulk copies of
    // the same database into different tasks can share every equal page.
    if (data.size() < 16 * page_size || address % page_size || data.size() % page_size)
        return false;
    auto lock = write_lock();
    if (!range_accessible_locked(address, data.size(), MemoryPermission::Write))
        return false;
    const auto end = std::uint64_t { address } + data.size();
    const auto file = file_mapping_at_or_after_locked(address);
    if ((file != file_mappings_.end() && file->first < end) || has_pages_locked(address, end))
        return false;

    ensure_unique_page_map_locked();
    for (std::size_t offset = 0; offset < data.size(); offset += page_size) {
        const auto base = address + static_cast<std::uint32_t>(offset);
        auto& page = *insert_page_locked(base);
        page.backing = file_page_cache_->intern_immutable_page(data.subspan(offset, page_size));
        page.copy_on_write_possible = true;
        page.file_cached = true;
        record_resident_page_locked();
        refresh_jit_page_locked(base, JitPageRefresh::All, &page);
    }
    note_canonical_range_change_locked(address, end);
    mark_written_locked(address, data.size());
    return true;
}

} // namespace ilemu
