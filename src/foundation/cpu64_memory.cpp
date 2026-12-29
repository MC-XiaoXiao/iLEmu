/* SPDX-License-Identifier: MPL-2.0 */
#include "cpu64_memory.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>

namespace ilemu {
namespace {
    constexpr std::size_t read_limit = 32768;
    constexpr std::size_t write_limit = 16384;

    void publish_entry(JitPageTableStorage& table, std::size_t index, std::uint8_t* entry,
        std::vector<std::size_t>& retained, std::vector<std::size_t>& transient,
        bool& dirty, std::size_t limit, bool retain)
    {
        if (!table.entries()[index]) {
            if (retain && retained.size() >= limit && dirty) {
                std::erase_if(retained, [&](auto i) { return !table.entries()[i]; });
                // An invalidated slot may already have been republished.
                std::ranges::sort(retained);
                retained.erase(std::unique(retained.begin(), retained.end()), retained.end());
                dirty = false;
            }
            try {
                (retain && retained.size() < limit ? retained : transient).push_back(index);
            } catch (const std::bad_alloc&) {
                return;
            }
        }
        table.set_entry(index, entry);
    }

    std::uint8_t* host_address(std::uint8_t* entry, std::uint64_t address)
    {
        if constexpr (Cpu64Memory::absolute_offset_page_table)
            return reinterpret_cast<std::uint8_t*>(reinterpret_cast<std::uintptr_t>(entry) + address);
        return entry + address % AddressSpace64::page_size;
    }
}


Cpu64Memory::Cpu64Memory(AddressSpace64& memory)
    : memory_(memory)
{
    try {
        tables_.emplace();
    } catch (const std::bad_alloc&) {
        // Dynarmic uses checked callbacks when it cannot reserve the tables.
    }
}

void Cpu64Memory::begin_slice()
{
    const auto& mapping = memory_.mappings_;
    const bool same_mapping = !read_mapping_.owner_before(mapping) &&
        !mapping.owner_before(read_mapping_);
    const auto read_generation = mapping->read_page_table_generation;
    const auto write_generation = mapping->write_page_table_generation;
    const auto shared_epoch = GuestPageBacking::shared_write_tracking_epoch();
    const auto exec_generation = memory_.executable_generation_locked();
    const auto purgable_epoch = VmPurgableObject::discard_epoch();
    const bool invalidate_both = !same_mapping || shared_write_tracking_epoch_ != shared_epoch ||
        (retained_purgable_ && (!serial_ || purgable_discard_epoch_ != purgable_epoch));
    if (invalidate_both)
        retained_purgable_ = false;
    auto invalidate_table = [&](bool read, std::uint64_t previous, std::uint64_t current) {
        if (!invalidate_both && previous == current)
            return;
        if (!tables_) {
            if (read)
                code_pages_.fill({});
            return;
        }

        auto& tables = *tables_;
        const auto count = read ? mapping->read_pte_count : mapping->write_pte_count;
        const auto head = read ? mapping->read_pte_head : mapping->write_pte_head;
        const auto& ring = read ? mapping->read_pte_invalidations : mapping->write_pte_invalidations;
        const auto delta = current - previous;
        const auto change_at = [&](std::size_t n) -> const auto& {
            return ring[(head + ring.size() - delta + n) % ring.size()];
        };
        constexpr auto page_size = AddressSpace64::page_size;
        auto& retained = read ? tables.retained_reads : tables.retained_writes;
        auto& table = read ? tables.reads : tables.writes;
        auto& compact = read ? tables.compact_reads : tables.compact_writes;
        bool incremental = !invalidate_both && delta <= count;
        if (incremental) {
            // A valid range journal can invalidate even a large unmap in
            // place. A missing generation or full-change marker below still
            // discards the entire retained set, including any processed prefix.
            for (std::size_t n = 0; n < delta; ++n) {
                const auto& change = change_at(n);
                if (change.generation != previous + n + 1 || change.end <= change.start) {
                    incremental = false;
                    break;
                }
                const auto first = change.start / page_size;
                const auto end = (change.end - 1) / page_size + 1;
                if (first < pages && !retained.empty()) {
                    const auto begin = static_cast<std::size_t>(first);
                    const auto stop = static_cast<std::size_t>(std::min<std::uint64_t>(end, pages));
                    if (stop - begin == 1) {
                        auto& entry = table.entries()[begin];
                        if (entry) {
                            entry = nullptr;
                            compact = true;
                        }
                    } else {
                        table.clear_range(begin, stop);
                        compact = true;
                    }
                }
                if (!read)
                    continue;
                // Code can live above the data table. Visit at most one
                // turn of the direct-mapped cache, checking the full tag.
                if (end - first >= code_pages_.size()) {
                    for (auto& code : code_pages_)
                        if (code.base / page_size >= first && code.base / page_size < end)
                            code = {};
                } else {
                    for (auto page = first; page < end; ++page) {
                        auto& code = code_pages_[page % code_pages_.size()];
                        if (code.base == page * page_size)
                            code = {};
                    }
                }
            }
        }
        if (!incremental) {
            for (const auto index : retained) table.set_entry(index, nullptr);
            retained.clear();
            compact = false;
            if (read) code_pages_.fill({});
        }
    };
    invalidate_table(true, read_page_table_generation_, read_generation);
    invalidate_table(false, write_page_table_generation_, write_generation);
    sync_code_pages(exec_generation);
    if (!same_mapping)
        read_mapping_ = mapping;
    read_page_table_generation_ = read_generation;
    write_page_table_generation_ = write_generation;
    shared_write_tracking_epoch_ = shared_epoch;
    purgable_discard_epoch_ = purgable_epoch;
}

void Cpu64Memory::clear()
{
    serial_ = false;
    cached_read_pages_.reset();
    if (!tables_)
        return;
    auto& tables = *tables_;
    for (const auto index : tables.transient_reads)
        tables.reads.set_entry(index, nullptr);
    for (const auto index : tables.transient_writes)
        tables.writes.set_entry(index, nullptr);
    tables.transient_reads.clear();
    tables.transient_writes.clear();
}

void Cpu64Memory::publish_page(std::size_t index,
    const AddressSpace64::Page& page, MemoryPermission permissions,
    bool written, bool purgable, bool shared)
{
    auto& tables = *tables_;
    // The session serializes guest writers for this slice. Host GPU
    // publication still needs the gate on every access.
    if (page.backing->surface_publication_gate()) {
        if (index < pages) {
            tables_->reads.set_entry(index, nullptr);
            tables_->writes.set_entry(index, nullptr);
        }
        return;
    }
    const bool local = !shared && !page.may_have_external_writers() &&
        !page.backing->shared_write_tracking_enabled();
    if (!serial_ && (!local || purgable)) {
        tables.reads.set_entry(index, nullptr);
        tables.writes.set_entry(index, nullptr);
        return;
    }
    auto& reads = tables.reads;
    auto& writes = tables.writes;
    const bool readable = has_permission(permissions, MemoryPermission::Read);
    // The checked store already detached COW and revoked verified bytes.
    const bool writable = written && !shared && has_permission(permissions, MemoryPermission::Write) &&
        !page.file_cached && (purgable ? !page.backing->file_backed() : local) &&
        page.backing.use_count() == 1 &&
        !has_permission(permissions, MemoryPermission::Execute);
    if (!readable && !writable) {
        tables.reads.set_entry(index, nullptr);
        tables.writes.set_entry(index, nullptr);
        return;
    }

    auto* entry = reinterpret_cast<std::uint8_t*>(page.backing->bytes.data());
    if constexpr (absolute_offset_page_table) {
        const auto guest_base =
            static_cast<std::uintptr_t>(index) * std::uintptr_t { AddressSpace64::page_size };
        const auto bias = reinterpret_cast<std::uintptr_t>(entry) - guest_base;
        // A zero bias collides with the missing-entry marker.
        if (bias == 0) {
            reads.set_entry(index, nullptr);
            writes.set_entry(index, nullptr);
            return;
        }
        entry = reinterpret_cast<std::uint8_t*>(bias);
    }

    // Purgable objects enable write tracking even for a single private owner.
    const bool private_purgable = serial_ && purgable && !shared && !page.file_cached &&
        !page.backing->file_backed() && page.backing.use_count() == 1;
    retained_purgable_ |= private_purgable;
    // A first write can replace a transient purgable zero page. Promote
    // its slot so clear() does not remove the new private backing.
    if (private_purgable && written && reads.entries()[index] != entry &&
        std::erase(tables.transient_reads, index))
        reads.set_entry(index, nullptr);
    if (readable)
        publish_entry(reads, index, entry, tables.retained_reads, tables.transient_reads,
            tables.compact_reads, read_limit, (local && !purgable) || private_purgable);
    else
        reads.set_entry(index, nullptr);
    if (writable)
        publish_entry(writes, index, entry, tables.retained_writes, tables.transient_writes,
            tables.compact_writes, write_limit, !purgable || private_purgable);
}

void Cpu64Memory::publish(std::uint64_t address, std::size_t size, bool written)
{
    if (!tables_ || size == 0)
        return;
    constexpr auto page_size = AddressSpace64::page_size;
    std::unique_lock<std::mutex> shared_lock;
    // A split store can detach either previously readable page.
    for (auto index = address / page_size;
        index < pages && index <= (address + size - 1) / page_size; ++index) {
        const auto base = index * page_size;
        auto* shared = memory_.shared_pages_locked(base);
        if (shared && !shared_lock)
            shared_lock = memory_.lock_shared_pages();
        const auto& pages_map = shared ? shared->resident : memory_.mappings_->pages;
        const auto it = shared ? shared->lower_bound(base)
                               : memory_.mappings_->local_page_lower_bound(base);
        if (it == pages_map.end() || it->first != base)
            continue;
        const auto& page = it->second;
        const auto region = memory_.mappings_->map.region_summary_at(base);
        if (!region || region->address > base || region->end - base < page_size)
            continue;
        publish_page(index, page, region->permissions, written, region->purgable, shared != nullptr);
    }
}

std::optional<std::uint32_t> Cpu64Memory::read_code(std::uint64_t address)
{
    constexpr auto rx = MemoryPermission::Read | MemoryPermission::Execute;
    constexpr auto page_size = AddressSpace64::page_size;
    std::uint32_t word;
    if (address % sizeof(word) != 0)
        return std::nullopt;

    const auto base = address & ~(page_size - 1);
    const auto offset = static_cast<std::uint32_t>(address - base);
    auto& code = code_pages_[(base / page_size) & (code_pages_.size() - 1)];
    const bool same_page = code.backing && code.base == base;
    // A fork sibling can change the verified range of a COW backing.
    if (same_page &&
        code.backing->verified_code(offset, sizeof(word))) {
        std::memcpy(&word, code.backing->bytes.data() + offset,
            sizeof(word));
        return word;
    }

    // An aligned instruction always fits in one guest page. Use the same
    // permission, gate and verification checks as copy_out_locked, keeping
    // the resolved node for the cache decision instead of looking it up again.
    const auto region = memory_.mappings_->map.region_summary_at(base);
    if (!region || region->end - base < page_size ||
        !has_permission(region->permissions, MemoryPermission::Execute)) {
        if (auto* events = TaskVmEvents::current())
            events->fault();
        return std::nullopt;
    }
    auto* shared = memory_.shared_pages_locked(base);
    const auto shared_lock = shared ? memory_.lock_shared_pages() : std::unique_lock<std::mutex> {};
    const auto* resolved = memory_.find_or_fault_page_locked(base,
        shared ? shared->resident : memory_.mappings_->pages);
    if (!AddressSpace64::read_page_locked(resolved, offset,
            std::as_writable_bytes(std::span { &word, 1 }), memory_.verified_execution_required_))
        return std::nullopt;
    if (same_page || shared || !resolved || region->purgable || region->permissions != rx)
        return word;

    const auto& page = *resolved;
    if (page.may_have_external_writers() ||
        page.backing->shared_write_tracking_enabled() ||
        (!page.file_cached && page.backing.use_count() != 1) ||
        !page.backing->verified_code(offset, sizeof(word)))
        return word;
    code = { base, page.backing.get() };
    return word;
}

bool Cpu64Memory::read(
    std::uint64_t address, std::span<std::byte> bytes, MemoryPermission access)
{
    constexpr auto page_size = AddressSpace64::page_size;
    if (access == MemoryPermission::Read && !bytes.empty() &&
        bytes.size() <= page_size - address % page_size &&
        bytes.size() <= std::numeric_limits<std::uint64_t>::max() - address &&
        read_single_page(address, bytes))
        return true;
    if (!memory_.copy_out_locked(address, bytes, access))
        return false;
    if (access == MemoryPermission::Read)
        publish(address, bytes.size(), false);
    return true;
}

bool Cpu64Memory::read_single_page(std::uint64_t address, std::span<std::byte> bytes)
{
    constexpr auto page_size = AddressSpace64::page_size;
    const auto index = address / page_size;
    const auto offset = static_cast<std::uint32_t>(address % page_size);
    if (tables_ && index < pages) {
        if (auto* entry = static_cast<std::uint8_t*>(tables_->reads.entries()[index])) {
            auto* source = host_address(entry, address);
            std::memcpy(bytes.data(), source, bytes.size());
            return true;
        }
    }
    const auto cache_index = static_cast<std::size_t>(index % read_cache_size);
    const auto& cached = read_pages_[cache_index];
    if (cached_read_pages_[cache_index] && cached.index == index) {
        // COW can replace the backing within a slice. Read the current page
        // and use the same physical read lock as the checked callback path.
        if (cached.direct_serial) {
            std::memcpy(bytes.data(), cached.page->backing->bytes.data() + offset, bytes.size());
            return true;
        }
        return AddressSpace64::read_page_locked(cached.page, offset, bytes);
    }

    const auto base = index * page_size;
    const auto region = memory_.mappings_->map.region_summary_at(base);
    if (!region || region->address > base || region->end - base < page_size ||
        !has_permission(region->permissions, MemoryPermission::Read))
        return false;

    auto* shared = memory_.shared_pages_locked(base);
    const auto shared_lock = shared ? memory_.lock_shared_pages() : std::unique_lock<std::mutex> {};
    auto& resident = shared ? shared->resident : memory_.mappings_->pages;
    const auto before = memory_.mappings_->read_page_table_generation;
    bool anonymous_hole = false;
    const auto* page = memory_.find_or_fault_page_locked(base, resident, nullptr, &anonymous_hole);
    const bool direct_serial = serial_ && region->purgable && !shared && page && !page->file_cached &&
        page->backing.use_count() == 1 && !page->backing->file_backed() &&
        !page->backing->surface_publication_gate();
    if (direct_serial) {
        // Purge control cannot run inside serial guest execution. Other
        // callers of read_page_locked still need the physical read lock.
        std::memcpy(bytes.data(), page->backing->bytes.data() + offset, bytes.size());
    } else if (!AddressSpace64::read_page_locked(page, offset, bytes)) {
        return false;
    }
    if (!page) {
        // File growth can make a beyond-EOF hole readable without remapping.
        if (tables_ && index < pages && serial_ && !shared && anonymous_hole) {
            alignas(4096) static const std::array<std::byte, page_size> zero_page {};
            const auto bias = reinterpret_cast<std::uintptr_t>(zero_page.data()) -
                (absolute_offset_page_table ? base : 0);
            if (bias)
                publish_entry(tables_->reads, index, reinterpret_cast<std::uint8_t*>(bias),
                    tables_->retained_reads, tables_->transient_reads, tables_->compact_reads,
                    read_limit, !region->purgable);
        }
        return true;
    }
    if (!shared) {
        // Only local map nodes are pinned by the slice's mapping lock.
        read_pages_[cache_index] = { index, page, direct_serial };
        cached_read_pages_.set(cache_index);
    }
    if (tables_ && index < pages)
        publish_page(static_cast<std::size_t>(index), *page, region->permissions,
            false, region->purgable, shared != nullptr);
    // A file fault records a read invalidation for other CPU views. This
    // view just published the new backing, so consume only its own change.
    if (before == read_page_table_generation_ &&
        memory_.mappings_->read_page_table_generation == before + 1) {
        auto& code = code_pages_[index % code_pages_.size()];
        if (code.base == base)
            code = {};
        read_page_table_generation_ = before + 1;
    }
    return true;
}

bool Cpu64Memory::write(std::uint64_t address, std::span<const std::byte> bytes)
{
    constexpr auto page_size = AddressSpace64::page_size;
    if (!bytes.empty() && bytes.size() <= page_size - address % page_size &&
        bytes.size() <= std::numeric_limits<std::uint64_t>::max() - address &&
        write_single_page(address, bytes))
        return true;
    cached_read_pages_.reset(); // Split stores can detach more than one page.
    if (!memory_.write_checked_locked(address, bytes, MemoryPermission::Write))
        return false;
    publish(address, bytes.size(), true);
    return true;
}

bool Cpu64Memory::write_single_page(std::uint64_t address,
    std::span<const std::byte> bytes)
{
    constexpr auto page_size = AddressSpace64::page_size;
    const auto base = address & ~(page_size - 1);
    const auto index = base / page_size;
    // The serial slice owns the mapping. A published private write entry
    // already detached COW and excluded code, shared writers and surface
    // gates. Leave purgable backing on the checked notification path.
    if (serial_ && !retained_purgable_ && tables_ && index < pages) {
        if (auto* entry = tables_->writes.entries()[index]) {
            std::memcpy(host_address(entry, address), bytes.data(), bytes.size());
            return true;
        }
    }
    const auto region = memory_.mappings_->map.region_summary_at(base);
    if (!region || region->end - base < page_size ||
        !has_permission(region->permissions, MemoryPermission::Write))
        return false;

    const auto shared_lock = memory_.lock_shared_pages();
    auto* shared = memory_.shared_pages_locked(base);
    auto& pages_map = shared ? shared->resident : memory_.mappings_->pages;
    const auto before = memory_.mappings_->read_page_table_generation;
    bool faulted = false;
    cached_read_pages_.reset(index % read_cache_size);
    auto* page = memory_.find_or_fault_page_locked(base, pages_map, &faulted);
    page = memory_.write_page_locked(address, bytes, pages_map, page, faulted, true);
    if (!page)
        return false;
    if ((shared && shared->executable) || has_permission(region->permissions, MemoryPermission::Execute))
        memory_.finish_write_locked(address, address + bytes.size(), shared && shared->executable);
    // Only acknowledge this store's invalidation if no earlier operation
    // has pending changes. The store republishes its own page below.
    if (read_page_table_generation_ == before && before != memory_.mappings_->read_page_table_generation) {
        code_pages_[index % code_pages_.size()] = {};
        read_page_table_generation_ = memory_.mappings_->read_page_table_generation;
        write_page_table_generation_ = memory_.mappings_->write_page_table_generation;
    }
    if (tables_ && index < pages)
        publish_page(static_cast<std::size_t>(index), *page, region->permissions,
            true, region->purgable, shared != nullptr);
    return true;
}

bool Cpu64Memory::write_exclusive(std::uint64_t address,
    std::span<const std::byte> expected, std::span<const std::byte> bytes)
{
    constexpr auto page_size = AddressSpace64::page_size;
    const auto index = address / page_size;
    const auto offset = address % page_size;
    if (serial_ && tables_ && index < pages && !bytes.empty() &&
        bytes.size() == expected.size() && bytes.size() <= page_size - offset) {
        if (auto* entry = tables_->writes.entries()[index]) {
            auto* target = host_address(entry, address);
            if (std::memcmp(target, expected.data(), bytes.size()) != 0)
                return false;
            cached_read_pages_.reset(index % read_cache_size);
            std::memcpy(target, bytes.data(), bytes.size());
            return true;
        }
    }
    cached_read_pages_.reset();
    if (!memory_.compare_exchange_locked(address, expected, bytes))
        return false;
    publish(address, bytes.size(), true);
    return true;
}

} // namespace ilemu
