// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, you can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space64.hpp"

#include <algorithm>
#include <bit>
#include <iterator>
#include <limits>

namespace ilemu {
namespace {

    constexpr auto page_size = AddressSpace64::page_size;
    constexpr auto page_mask = page_size - 1;
    constexpr auto address_limit = std::numeric_limits<std::uint64_t>::max();
    // Keep anywhere allocations in the A7 user address range. Fixed system
    // mappings may also occupy high addresses, including the Darwin commpage.
    constexpr std::uint64_t allocation_base = 0x200000000;
    constexpr std::uint64_t user_address_end = 0x8000000000;
    constexpr auto all_permissions = MemoryPermission::Read |
                                     MemoryPermission::Write |
                                     MemoryPermission::Execute;

    std::uint64_t page_base(std::uint64_t address)
    {
        return address & ~page_mask;
    }

    std::optional<std::uint64_t> round_up(
        std::uint64_t value, std::uint64_t alignment)
    {
        const auto mask = alignment - 1;
        if (value > address_limit - mask)
            return std::nullopt;
        return (value + mask) & ~mask;
    }

    std::optional<std::uint64_t> mapping_end(
        std::uint64_t address, std::uint64_t size)
    {
        if (size == 0 || size > address_limit - address)
            return std::nullopt;
        return round_up(address + size, page_size);
    }

    std::size_t page_chunk(std::uint64_t address, std::size_t size)
    {
        return std::min(
            size, static_cast<std::size_t>(page_size - (address & page_mask)));
    }

    std::shared_ptr<FilePageCache> file_cache()
    {
        static const auto cache = std::make_shared<FilePageCache>();
        return cache;
    }

    std::shared_ptr<GuestFileBacking> open_file_mapping(
        const std::filesystem::path& path, std::uint64_t offset,
        std::uint64_t size, int source_descriptor)
    {
        const auto preparation =
            FileMappingPreparation::begin(file_cache(), path, offset, size,
                source_descriptor, false, AddressSpace64::user_page_size);
        if (!preparation)
            return { };
        preparation->complete();
        return preparation->result().value_or(nullptr);
    }

    template <typename Value>
    std::optional<Value> read_scalar(const AddressSpace64& memory,
        std::uint64_t address, MemoryPermission access)
    {
        std::array<std::byte, sizeof(Value)> bytes;
        if (!memory.copy_out(address, bytes, access))
            return std::nullopt;
        std::uint64_t value = 0;
        for (std::size_t index = 0; index < bytes.size(); ++index)
            value |= std::to_integer<std::uint64_t>(bytes[index])
                     << (index * 8);
        return static_cast<Value>(value);
    }

    template <typename Value>
    bool write_scalar(
        AddressSpace64& memory, std::uint64_t address, Value value)
    {
        std::array<std::byte, sizeof(Value)> bytes;
        for (std::size_t index = 0; index < bytes.size(); ++index)
            bytes[index] =
                static_cast<std::byte>((value >> (index * 8)) & 0xffU);
        return memory.write(address, bytes);
    }

} // namespace

bool AddressSpace64::map(std::uint64_t address, std::uint64_t size,
    MemoryPermission permissions, MappingMode mode,
    VmMappingAttributes attributes)
{
    const auto end = mapping_end(address, size);
    if (!end)
        return false;
    const std::scoped_lock lock { mutex_ };
    return map_locked(page_base(address), *end, permissions, mode, attributes);
}

std::optional<std::uint64_t> AddressSpace64::allocate(std::uint64_t size,
    MemoryPermission permissions, std::uint64_t hint, std::uint64_t alignment)
{
    const auto rounded_size = mapping_end(0, size);
    if (!rounded_size || alignment < page_size ||
        !std::has_single_bit(alignment))
        return std::nullopt;
    const std::scoped_lock lock { mutex_ };
    const auto address = find_free_range_locked(*rounded_size, hint, alignment);
    if (!address || !map_locked(*address, *address + *rounded_size, permissions,
                        MappingMode::Exclusive, { }))
        return std::nullopt;
    return address;
}

bool AddressSpace64::map_file(std::uint64_t address, std::uint64_t size,
    MemoryPermission permissions, const std::filesystem::path& path,
    std::uint64_t file_offset, MappingMode mode, int source_descriptor,
    VmMappingAttributes attributes)
{
    const auto end = mapping_end(address, size);
    if (!end || (address & page_mask) != 0)
        return false;
    auto file = open_file_mapping(path, file_offset, size, source_descriptor);
    if (!file)
        return false;
    const std::scoped_lock lock { mutex_ };
    return map_locked(
        address, *end, permissions, mode, attributes, std::move(file));
}

std::optional<std::uint64_t> AddressSpace64::allocate_file(std::uint64_t size,
    MemoryPermission permissions, const std::filesystem::path& path,
    std::uint64_t file_offset, std::uint64_t hint, int source_descriptor,
    std::uint64_t alignment)
{
    const auto rounded_size = mapping_end(0, size);
    if (!rounded_size || alignment < page_size ||
        !std::has_single_bit(alignment))
        return std::nullopt;
    auto file = open_file_mapping(path, file_offset, size, source_descriptor);
    if (!file)
        return std::nullopt;
    const std::scoped_lock lock { mutex_ };
    const auto address = find_free_range_locked(*rounded_size, hint, alignment);
    if (!address || !map_locked(*address, *address + *rounded_size, permissions,
                        MappingMode::Exclusive, { }, std::move(file)))
        return std::nullopt;
    return address;
}

bool AddressSpace64::map_locked(std::uint64_t start, std::uint64_t end,
    MemoryPermission permissions, MappingMode mode,
    VmMappingAttributes attributes, std::shared_ptr<GuestFileBacking> file)
{
    if (!has_permission(all_permissions, attributes.maximum_permissions) ||
        !has_permission(attributes.maximum_permissions, permissions))
        return false;
    if (mode == MappingMode::Replace) {
        unmap_locked(start, end);
    } else if (vm_map_.overlaps(start, end)) {
        return false;
    }
    if (file) {
        const auto offset = file->first_offset;
        file_mappings_.emplace(
            start, FileMapping { end, offset, std::move(file) });
    }
    vm_map_.map_or(start, end, permissions, attributes);
    if (has_permission(permissions, MemoryPermission::Execute))
        invalidate_executable();
    return true;
}

std::optional<std::uint64_t> AddressSpace64::find_free_range_locked(
    std::uint64_t size, std::uint64_t hint, std::uint64_t alignment) const
{
    auto candidate = round_up(hint == 0 ? allocation_base : hint, alignment);
    while (candidate && *candidate < user_address_end &&
           size <= user_address_end - *candidate) {
        const auto region = vm_map_.region_at_or_after(*candidate);
        if (!region || region->address >= *candidate + size)
            return candidate;
        candidate = round_up(region->end, alignment);
    }
    return std::nullopt;
}

bool AddressSpace64::unmap(std::uint64_t address, std::uint64_t size)
{
    if (size == 0)
        return true;
    const auto end = mapping_end(address, size);
    if (!end)
        return false;
    const std::scoped_lock lock { mutex_ };
    unmap_locked(page_base(address), *end);
    return true;
}

void AddressSpace64::unmap_locked(std::uint64_t start, std::uint64_t end)
{
    const bool was_executable =
        vm_map_.overlaps(start, end, MemoryPermission::Execute);
    vm_map_.unmap(start, end);
    unmap_file_locked(start, end);
    pages_.erase(pages_.lower_bound(start), pages_.lower_bound(end));
    if (was_executable)
        invalidate_executable();
}

void AddressSpace64::unmap_file_locked(std::uint64_t start, std::uint64_t end)
{
    auto iter = file_mappings_.lower_bound(start);
    if (iter != file_mappings_.begin()) {
        auto previous = std::prev(iter);
        auto& mapping = previous->second;
        if (mapping.end > start) {
            if (mapping.end > end) {
                file_mappings_.emplace_hint(iter, end,
                    FileMapping { mapping.end,
                        mapping.file_offset + (end - previous->first),
                        mapping.backing });
            }
            mapping.end = start;
        }
    }
    while (iter != file_mappings_.end() && iter->first < end) {
        if (iter->second.end > end) {
            auto tail = file_mappings_.extract(iter);
            tail.mapped().file_offset += end - tail.key();
            tail.key() = end;
            file_mappings_.insert(std::move(tail));
            break;
        }
        iter = file_mappings_.erase(iter);
    }
}

bool AddressSpace64::protect(std::uint64_t address, std::uint64_t size,
    MemoryPermission permissions, bool set_maximum, bool copy)
{
    const auto end = mapping_end(address, size);
    if (!end)
        return false;
    const std::scoped_lock lock { mutex_ };
    const auto result = vm_map_.protect(
        page_base(address), *end, permissions, set_maximum, copy);
    if (result.executable_permissions_changed)
        invalidate_executable();
    return result.error == VmMap64::ProtectionError::None;
}

void AddressSpace64::clear()
{
    const std::scoped_lock lock { mutex_ };
    vm_map_.clear();
    file_mappings_.clear();
    pages_.clear();
    invalidate_executable();
}

void AddressSpace64::replace_contents(AddressSpace64& prepared)
{
    if (this == &prepared)
        return;

    const std::scoped_lock lock { mutex_, prepared.mutex_ };
    std::swap(vm_map_, prepared.vm_map_);
    file_mappings_.swap(prepared.file_mappings_);
    pages_.swap(prepared.pages_);
    invalidate_executable();
    prepared.invalidate_executable();
}

std::optional<AddressSpace64::MappingRegion> AddressSpace64::region_at_or_after(
    std::uint64_t address) const
{
    const std::scoped_lock lock { mutex_ };
    return vm_map_.region_at_or_after(address);
}

std::size_t AddressSpace64::resident_page_count() const
{
    const std::scoped_lock lock { mutex_ };
    return pages_.size();
}

bool AddressSpace64::accessible(
    std::uint64_t address, std::size_t size, MemoryPermission access) const
{
    const std::scoped_lock lock { mutex_ };
    return accessible_locked(address, size, access);
}

bool AddressSpace64::accessible_locked(
    std::uint64_t address, std::size_t size, MemoryPermission access) const
{
    return size == 0 ||
           (size <= address_limit - address &&
               vm_map_.accessible(address, address + size, access));
}

AddressSpace64::Page* AddressSpace64::find_or_fault_page_locked(
    std::uint64_t base) const
{
    const auto resident = pages_.lower_bound(base);
    if (resident != pages_.end() && resident->first == base)
        return &resident->second;
    const auto after = file_mappings_.upper_bound(base);
    if (after == file_mappings_.begin())
        return nullptr;
    const auto mapping = std::prev(after);
    if (base >= mapping->second.end)
        return nullptr;

    const auto& file = mapping->second.backing;
    const auto offset = mapping->second.file_offset + (base - mapping->first);
    if (offset >= file->end_offset)
        return nullptr;
    const auto size = std::min(page_size, file->end_offset - offset);
    auto backing =
        file_cache()->load_page(file, offset, static_cast<std::uint32_t>(size));
    backing->materialize();
    return &pages_
                .emplace_hint(resident, base, Page { std::move(backing), true })
                ->second;
}

void AddressSpace64::read_locked(
    std::uint64_t address, std::span<std::byte> data) const
{
    while (!data.empty()) {
        const auto count = page_chunk(address, data.size());
        const auto* page = find_or_fault_page_locked(page_base(address));
        if (page) {
            const auto offset = address & page_mask;
            std::copy_n(
                page->backing->bytes.data() + offset, count, data.data());
        } else {
            std::fill_n(data.data(), count, std::byte { });
        }
        data = data.subspan(count);
        address += count;
    }
}

void AddressSpace64::write_locked(
    std::uint64_t address, std::span<const std::byte> data)
{
    const auto start = address;
    while (!data.empty()) {
        const auto count = page_chunk(address, data.size());
        const auto base = page_base(address);
        auto* page = find_or_fault_page_locked(base);
        if (!page) {
            page = &pages_
                        .emplace(
                            base, Page { std::make_shared<GuestPageBacking>() })
                        .first->second;
        } else if (page->file_cached) {
            page->backing = std::make_shared<GuestPageBacking>(*page->backing);
            page->file_cached = false;
        }
        std::copy_n(data.data(), count,
            page->backing->bytes.data() + (address & page_mask));
        data = data.subspan(count);
        address += count;
    }
    if (vm_map_.overlaps(start, address, MemoryPermission::Execute))
        invalidate_executable();
}

bool AddressSpace64::write_checked(std::uint64_t address,
    std::span<const std::byte> data, MemoryPermission access)
{
    const std::scoped_lock lock { mutex_ };
    if (!accessible_locked(address, data.size(), access))
        return false;
    write_locked(address, data);
    return true;
}

bool AddressSpace64::copy_in(
    std::uint64_t address, std::span<const std::byte> data)
{
    return write_checked(address, data, MemoryPermission::None);
}

bool AddressSpace64::copy_out(std::uint64_t address, std::span<std::byte> data,
    MemoryPermission access) const
{
    const std::scoped_lock lock { mutex_ };
    if (!accessible_locked(address, data.size(), access))
        return false;
    read_locked(address, data);
    return true;
}

bool AddressSpace64::copy_to_user(std::uint64_t address,
    std::span<const std::byte> data, std::size_t* transferred)
{
    const std::scoped_lock lock { mutex_ };
    if (transferred)
        *transferred = 0;
    while (!data.empty()) {
        const auto count = page_chunk(address, data.size());
        if (!accessible_locked(address, count, MemoryPermission::Write))
            return false;
        write_locked(address, data.first(count));
        if (transferred)
            *transferred += count;
        data = data.subspan(count);
        address += count;
    }
    return true;
}

std::optional<std::string> AddressSpace64::read_c_string(
    std::uint64_t address, std::size_t maximum_size) const
{
    const std::scoped_lock lock { mutex_ };
    std::string result;
    while (result.size() < maximum_size) {
        const auto count = page_chunk(address, maximum_size - result.size());
        if (!accessible_locked(address, count, MemoryPermission::Read))
            return std::nullopt;
        const auto* page = find_or_fault_page_locked(page_base(address));
        if (!page)
            return result;
        const auto* start = page->backing->bytes.data() + (address & page_mask);
        const auto* end = std::find(start, start + count, std::byte { });
        result.append(reinterpret_cast<const char*>(start),
            static_cast<std::size_t>(end - start));
        if (end != start + count)
            return result;
        address += count;
    }
    return std::nullopt;
}

std::optional<std::uint8_t> AddressSpace64::read8(
    std::uint64_t address, MemoryPermission access) const
{
    return read_scalar<std::uint8_t>(*this, address, access);
}

std::optional<std::uint16_t> AddressSpace64::read16(
    std::uint64_t address, MemoryPermission access) const
{
    return read_scalar<std::uint16_t>(*this, address, access);
}

std::optional<std::uint32_t> AddressSpace64::read32(
    std::uint64_t address, MemoryPermission access) const
{
    return read_scalar<std::uint32_t>(*this, address, access);
}

std::optional<std::uint64_t> AddressSpace64::read64(
    std::uint64_t address, MemoryPermission access) const
{
    return read_scalar<std::uint64_t>(*this, address, access);
}

bool AddressSpace64::write(
    std::uint64_t address, std::span<const std::byte> data)
{
    return write_checked(address, data, MemoryPermission::Write);
}

bool AddressSpace64::write8(std::uint64_t address, std::uint8_t value)
{
    return write_scalar(*this, address, value);
}

bool AddressSpace64::write16(std::uint64_t address, std::uint16_t value)
{
    return write_scalar(*this, address, value);
}

bool AddressSpace64::write32(std::uint64_t address, std::uint32_t value)
{
    return write_scalar(*this, address, value);
}

bool AddressSpace64::write64(std::uint64_t address, std::uint64_t value)
{
    return write_scalar(*this, address, value);
}

bool AddressSpace64::compare_exchange(std::uint64_t address,
    std::span<const std::byte> expected, std::span<const std::byte> desired)
{
    if (expected.empty() || expected.size() != desired.size())
        return false;
    const std::scoped_lock lock { mutex_ };
    if (!accessible_locked(address, expected.size(), MemoryPermission::Write))
        return false;

    const auto start = address;
    while (!expected.empty()) {
        const auto count = page_chunk(address, expected.size());
        const auto chunk = expected.first(count);
        const auto* page = find_or_fault_page_locked(page_base(address));
        if (page) {
            const auto* bytes =
                page->backing->bytes.data() + (address & page_mask);
            if (!std::equal(chunk.begin(), chunk.end(), bytes))
                return false;
        } else if (std::ranges::any_of(chunk,
                       [](std::byte byte) { return byte != std::byte { }; })) {
            return false;
        }
        expected = expected.subspan(count);
        address += count;
    }
    write_locked(start, desired);
    return true;
}

void AddressSpace64::invalidate_executable() noexcept
{
    executable_generation_.fetch_add(1, std::memory_order_release);
}

} // namespace ilemu
