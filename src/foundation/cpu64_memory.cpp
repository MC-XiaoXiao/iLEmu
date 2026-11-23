/* SPDX-License-Identifier: MPL-2.0 */
#include "cpu64_memory.hpp"

#include <cstring>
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

void Cpu64Memory::clear()
{
    code_page_.reset();
    if (!tables_)
        return;
    auto& [reads, writes, published] = *tables_;
    for (const auto index : published) {
        reads.set_entry(index, nullptr);
        writes.set_entry(index, nullptr);
    }
    published.clear();
}

void Cpu64Memory::publish(std::uint64_t address, std::size_t size, bool written)
{
    if (!tables_ || size == 0)
        return;
    auto& [reads, writes, published] = *tables_;
    constexpr auto page_size = AddressSpace64::page_size;
    // A split store can detach either previously readable page.
    for (auto index = address / page_size;
        index < pages && index <= (address + size - 1) / page_size; ++index) {
        const auto base = index * page_size;
        const auto& pages_map = memory_.mappings_->pages;
        const auto it = pages_map.find(base);
        if (it == pages_map.end())
            continue;
        const auto& page = it->second;
        if (page.may_have_external_writers() ||
            page.backing->shared_write_tracking_enabled())
            continue;
        const auto region = memory_.mappings_->map.region_at_or_after(base);
        if (!region || region->address > base)
            continue;
        auto* bytes =
            reinterpret_cast<std::uint8_t*>(page.backing->bytes.data());
        const bool readable =
            has_permission(region->permissions, MemoryPermission::Read);
        // The checked store already detached COW and revoked verified bytes.
        const bool writable =
            written && !page.file_cached && page.backing.use_count() == 1 &&
            !has_permission(region->permissions, MemoryPermission::Execute);
        if (!readable && !writable)
            continue;
        if (!reads.entries()[index] && !writes.entries()[index]) {
            try {
                published.push_back(index);
            } catch (const std::bad_alloc&) {
                continue;
            }
        }
        if (readable)
            reads.set_entry(index, bytes);
        if (writable)
            writes.set_entry(index, bytes);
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
    const bool same_page = code_page_ && code_page_->base == base;
    // A fork sibling can change the verified range of a COW backing.
    if (same_page && code_page_->backing &&
        code_page_->backing->verified_code(offset, sizeof(word))) {
        std::memcpy(&word, code_page_->backing->bytes.data() + offset,
            sizeof(word));
        return word;
    }

    if (!memory_.copy_out_locked(address,
            std::as_writable_bytes(std::span { &word, 1 }),
            MemoryPermission::Execute))
        return std::nullopt;
    if (same_page)
        return word;

    code_page_ = CodePage { base, nullptr };
    const auto& pages_map = memory_.mappings_->pages;
    const auto entry = pages_map.find(base);
    if (entry == pages_map.end())
        return word;
    const auto& page = entry->second;
    if (page.may_have_external_writers() ||
        page.backing->shared_write_tracking_enabled() ||
        !page.backing->verified_code(offset, sizeof(word)))
        return word;
    const auto region = memory_.mappings_->map.region_at_or_after(base);
    if (region && region->address <= base && region->end - base >= page_size &&
        region->permissions == rx)
        code_page_->backing = page.backing.get();
    return word;
}

bool Cpu64Memory::read(
    std::uint64_t address, std::span<std::byte> bytes, MemoryPermission access)
{
    if (!memory_.copy_out_locked(address, bytes, access))
        return false;
    if (access == MemoryPermission::Read)
        publish(address, bytes.size(), false);
    return true;
}

bool Cpu64Memory::write(std::uint64_t address, std::span<const std::byte> bytes)
{
    if (!memory_.write_checked_locked(address, bytes, MemoryPermission::Write))
        return false;
    publish(address, bytes.size(), true);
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
