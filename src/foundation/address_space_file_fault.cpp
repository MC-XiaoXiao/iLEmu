/* SPDX-License-Identifier: MPL-2.0 */
#include "foundation/address_space.hpp"
#include "foundation/host_file_pager.hpp"
#include <algorithm>

namespace ilemu {
bool AddressSpace::prepare_file_access(std::uint32_t address,
    std::size_t size, MemoryPermission access, const ExecutionMemoryContext* context)
{
    if (!file_pager_ || !(context ? context->file_faults_ : FilePageFaultScope::enabled()) ||
        size == 0 ||
        size > (std::uint64_t { 1 } << 32U) - address)
        return true;
    // A serialized execution scope already owns the metadata. The common
    // resident scalar callback cannot need a pager, even on a file mapping.
    if (context && context->exclusive_ && size <= page_size - (address & (page_size - 1U))) {
        if (const auto* page = find_page_locked(address); page && page->backing)
            return true;
    }
    // Preparation observes mapping metadata only. The checked access drains
    // conflicting native leases before reading or writing guest bytes.
    auto lock = metadata_lock(context);
    constexpr std::uint64_t batch_bytes =
        guest_file_read_batch_pages * page_size;
    const auto end = std::uint64_t { address } + size;
    for (std::uint64_t base = address & ~(page_size - 1U); base < end; base += page_size) {
        const auto current = static_cast<std::uint32_t>(base);
        if (const auto* page = find_page_locked(current); page && page->backing)
            continue;
        const auto after = file_mappings_.upper_bound(current);
        if (after == file_mappings_.begin())
            continue;
        const auto entry = std::prev(after);
        auto& mapping = entry->second;
        if (current >= mapping.end)
            continue;
        const auto offset = mapping.file_offset + base - entry->first;
        const auto shared = mapping.mode != PageMappingMode::CopyOnWrite;
        const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            page_size, mapping.backing->end_offset - offset));
        if (!mapping.cache->needs_file_read(
                mapping.backing, offset, count, shared))
            continue;
        // The subsequent guest access checks permissions even for resident pages.
        // Only an actual page-in needs the whole range checked here, before I/O.
        if (!range_accessible_locked(address, size, access))
            return true;
        const auto limit = std::min({ mapping.backing->end_offset,
            mapping.file_offset + mapping.end - entry->first,
            offset + batch_bytes });
        const auto demanded = std::min(limit,
            mapping.file_offset +
                ((end + page_size - 1U) & ~(std::uint64_t { page_size } - 1U)) -
                entry->first);
        const auto read_size = mapping.read_ahead.window(offset,
            static_cast<std::size_t>(demanded - offset),
            static_cast<std::size_t>(limit - offset));
        auto read = file_pager_->prepare(mapping.cache, mapping.backing, offset,
            read_size, shared);
        FilePageFaultScope::suspend({ std::move(read), address, size, access });
        return false;
    }
    return true;
}
}
