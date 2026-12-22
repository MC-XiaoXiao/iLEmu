/* SPDX-License-Identifier: MPL-2.0 */
#include "cpu64_memory.hpp"

#include <cstring>
#include <limits>
#include <new>

namespace ilemu {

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
    const bool invalidate_both = !same_mapping || shared_write_tracking_epoch_ != shared_epoch;
    if (invalidate_both || read_page_table_generation_ != read_generation) {
        if (tables_) {
            auto& tables = *tables_;
            for (const auto index : tables.retained_reads)
                tables.reads.set_entry(index, nullptr);
            tables.retained_reads.clear();
        }
        code_pages_.fill({});
    }
    if (invalidate_both || write_page_table_generation_ != write_generation) {
        if (tables_) {
            auto& tables = *tables_;
            for (const auto index : tables.retained_writes)
                tables.writes.set_entry(index, nullptr);
            tables.retained_writes.clear();
        }
    }
    if (code_generation_ != exec_generation) {
        code_pages_.fill({});
        code_generation_ = exec_generation;
    }
    read_mapping_ = mapping;
    read_page_table_generation_ = read_generation;
    write_page_table_generation_ = write_generation;
    shared_write_tracking_epoch_ = shared_epoch;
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
    if (page.backing->surface_publication_gate())
        return;
    const bool local = !shared && !page.may_have_external_writers() &&
        !page.backing->shared_write_tracking_enabled();
    if (!serial_ && (!local || purgable))
        return;
    auto& reads = tables.reads;
    auto& writes = tables.writes;
    const bool readable = has_permission(permissions, MemoryPermission::Read);
    // The checked store already detached COW and revoked verified bytes.
    const bool writable = written && !shared && has_permission(permissions, MemoryPermission::Write) &&
        !page.file_cached && (purgable ? !page.backing->file_backed() : local) &&
        page.backing.use_count() == 1 &&
        !has_permission(permissions, MemoryPermission::Execute);
    if (!readable && !writable)
        return;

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

    const auto publish = [index, entry](auto& table, auto& published) {
        // Updating a non-null entry preserves its original retirement list.
        if (!table.entries()[index]) {
            try {
                published.push_back(index);
            } catch (const std::bad_alloc&) {
                return;
            }
        }
        table.set_entry(index, entry);
    };
    if (readable) {
        constexpr std::size_t retained_limit = 32768;
        const bool retain = local && !purgable &&
            tables.retained_reads.size() < retained_limit &&
            (page.file_cached || page.backing.use_count() == 1);
        publish(reads, retain ? tables.retained_reads : tables.transient_reads);
    }
    if (writable) {
        constexpr std::size_t retained_limit = 16384;
        // The first checked store marks a refill. ARM64 STXR compares
        // actual bytes, independently of the backing reservation identity.
        const bool retain = !purgable && tables.retained_writes.size() < retained_limit;
        publish(writes, retain ? tables.retained_writes : tables.transient_writes);
    }
}

void Cpu64Memory::publish(std::uint64_t address, std::size_t size, bool written)
{
    if (!tables_ || size == 0)
        return;
    constexpr auto page_size = AddressSpace64::page_size;
    const auto shared_lock = memory_.lock_shared_pages();
    // A split store can detach either previously readable page.
    for (auto index = address / page_size;
        index < pages && index <= (address + size - 1) / page_size; ++index) {
        const auto base = index * page_size;
        auto* shared = memory_.shared_pages_locked(base);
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

    if (!memory_.copy_out_locked(address,
            std::as_writable_bytes(std::span { &word, 1 }),
            MemoryPermission::Execute))
        return std::nullopt;
    if (same_page)
        return word;

    const auto& pages_map = memory_.mappings_->pages;
    const auto entry = memory_.mappings_->local_page_lower_bound(base);
    if (entry == pages_map.end() || entry->first != base)
        return word;
    const auto& page = entry->second;
    if (page.may_have_external_writers() ||
        page.backing->shared_write_tracking_enabled() ||
        (!page.file_cached && page.backing.use_count() != 1) ||
        !page.backing->verified_code(offset, sizeof(word)))
        return word;
    const auto region = memory_.mappings_->map.region_summary_at(base);
    if (region && region->address <= base && region->end - base >= page_size &&
        !region->purgable && region->permissions == rx)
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
    const auto cache_index = static_cast<std::size_t>(index % read_cache_size);
    const auto& cached = read_pages_[cache_index];
    if (cached_read_pages_[cache_index] && cached.index == index) {
        // COW can replace the backing within a slice. Read the current page
        // and use the same physical read lock as the checked callback path.
        const auto shared_lock = memory_.lock_shared_pages();
        return AddressSpace64::read_page_locked(cached.page, offset, bytes);
    }

    const auto base = index * page_size;
    const auto region = memory_.mappings_->map.region_summary_at(base);
    if (!region || region->address > base || region->end - base < page_size ||
        !has_permission(region->permissions, MemoryPermission::Read))
        return false;

    const auto shared_lock = memory_.lock_shared_pages();
    auto* shared = memory_.shared_pages_locked(base);
    auto& resident = shared ? shared->resident : memory_.mappings_->pages;
    const auto* page = memory_.find_or_fault_page_locked(base, resident);
    if (serial_ && region->purgable && !shared && page && !page->file_cached &&
        page->backing.use_count() == 1 && !page->backing->file_backed() &&
        !page->backing->surface_publication_gate()) {
        // Purge control cannot run inside serial guest execution. Other
        // callers of read_page_locked still need the physical read lock.
        std::memcpy(bytes.data(), page->backing->bytes.data() + offset, bytes.size());
    } else if (!AddressSpace64::read_page_locked(page, offset, bytes)) {
        return false;
    }
    if (!page)
        return true;
    if (!shared) {
        // Only local map nodes are pinned by the slice's mapping lock.
        read_pages_[cache_index] = { index, page };
        cached_read_pages_.set(cache_index);
    }
    if (tables_ && index < pages)
        publish_page(static_cast<std::size_t>(index), *page, region->permissions,
            false, region->purgable, shared != nullptr);
    return true;
}

bool Cpu64Memory::write(std::uint64_t address, std::span<const std::byte> bytes)
{
    constexpr auto page_size = AddressSpace64::page_size;
    if (!bytes.empty() && bytes.size() <= page_size - address % page_size &&
        bytes.size() <= std::numeric_limits<std::uint64_t>::max() - address &&
        write_single_page(address, bytes))
        return true;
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
    const auto region = memory_.mappings_->map.region_summary_at(base);
    if (!region || region->end - base < page_size ||
        !has_permission(region->permissions, MemoryPermission::Write))
        return false;

    const auto shared_lock = memory_.lock_shared_pages();
    auto* shared = memory_.shared_pages_locked(base);
    auto& pages_map = shared ? shared->resident : memory_.mappings_->pages;
    bool faulted = false;
    auto* page = memory_.find_or_fault_page_locked(base, pages_map, &faulted);
    if (!memory_.write_page_locked(address, bytes, pages_map, page, faulted, true))
        return false;
    if (!page) {
        const auto entry = &pages_map == &memory_.mappings_->pages
            ? memory_.mappings_->local_page_lower_bound(base)
            : pages_map.find(base);
        if (entry == pages_map.end() || entry->first != base)
            return false;
        page = &entry->second;
    }
    if ((shared && shared->executable) || has_permission(region->permissions, MemoryPermission::Execute))
        memory_.finish_write_locked(address, address + bytes.size(), shared && shared->executable);
    if (tables_ && index < pages)
        publish_page(static_cast<std::size_t>(index), *page, region->permissions,
            true, region->purgable, shared != nullptr);
    return true;
}

bool Cpu64Memory::write_exclusive(std::uint64_t address,
    std::span<const std::byte> expected, std::span<const std::byte> bytes)
{
    if (!memory_.compare_exchange_locked(address, expected, bytes))
        return false;
    publish(address, bytes.size(), true);
    return true;
}

} // namespace ilemu
