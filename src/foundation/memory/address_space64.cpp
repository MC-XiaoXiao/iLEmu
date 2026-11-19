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

std::atomic<std::uint64_t> AddressSpace64::shared_executable_generation_ { };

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
    MemoryPermission permissions, std::uint64_t hint, std::uint64_t alignment,
    VmMappingAttributes attributes)
{
    const auto rounded_size = mapping_end(0, size);
    if (!rounded_size || alignment < page_size ||
        !std::has_single_bit(alignment))
        return std::nullopt;
    const std::scoped_lock lock { mutex_ };
    const auto address = find_free_range_locked(*rounded_size, hint, alignment);
    if (!address || !map_locked(*address, *address + *rounded_size, permissions,
                        MappingMode::Exclusive, attributes))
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
    std::uint64_t alignment, VmMappingAttributes attributes)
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
                        MappingMode::Exclusive, attributes, std::move(file)))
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
    unmap_shared_locked(start, end);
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

void AddressSpace64::unmap_shared_locked(std::uint64_t start, std::uint64_t end)
{
    auto iter = shared_mappings_.lower_bound(start);
    if (iter != shared_mappings_.begin()) {
        auto& previous = std::prev(iter)->second;
        if (previous.end > start) {
            if (previous.end > end)
                shared_mappings_.emplace_hint(iter, end, previous);
            previous.end = start;
        }
    }
    while (iter != shared_mappings_.end() && iter->first < end) {
        if (iter->second.end > end) {
            auto tail = shared_mappings_.extract(iter);
            tail.key() = end;
            shared_mappings_.insert(std::move(tail));
            break;
        }
        iter = shared_mappings_.erase(iter);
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
    if (result.error == VmMap64::ProtectionError::None && !set_maximum &&
        has_permission(permissions, MemoryPermission::Execute)) {
        const auto shared_lock = lock_shared_pages();
        const auto start = page_base(address);
        const auto track = [](const PageMap& pages, std::uint64_t begin,
                               std::uint64_t limit) {
            for (auto page = pages.lower_bound(begin);
                page != pages.end() && page->first < limit; ++page) {
                if (page->second.shared_writable)
                    page->second.backing->enable_shared_execution_tracking();
            }
        };
        track(pages_, start, *end);
        auto mapping = shared_mappings_.upper_bound(address);
        if (mapping != shared_mappings_.begin() &&
            std::prev(mapping)->second.end > address)
            --mapping;
        for (; mapping != shared_mappings_.end() && mapping->first < *end;
            ++mapping) {
            mapping->second.backing->executable = true;
            track(mapping->second.backing->resident,
                std::max(start, mapping->first),
                std::min(*end, mapping->second.end));
        }
    }
    if (result.executable_permissions_changed)
        invalidate_executable();
    return result.error == VmMap64::ProtectionError::None;
}

bool AddressSpace64::inherit(
    std::uint64_t address, std::uint64_t size, VmInheritance inheritance)
{
    if (inheritance != VmInheritance::Share &&
        inheritance != VmInheritance::Copy &&
        inheritance != VmInheritance::None)
        return false;
    const auto end = mapping_end(address, size);
    if (!end)
        return size == 0;
    const std::scoped_lock lock { mutex_ };
    return vm_map_.inherit(page_base(address), *end, inheritance);
}

std::unique_ptr<AddressSpace64> AddressSpace64::clone()
{
    auto child = std::make_unique<AddressSpace64>();
    const std::scoped_lock lock { mutex_ };
    const auto shared_lock = lock_shared_pages();
    child->vm_map_ = vm_map_;
    child->file_mappings_ = file_mappings_;
    child->pages_ = pages_;
    auto parent_shared = shared_mappings_;
    const auto make_private = [&](std::uint64_t start, std::uint64_t end) {
        for (auto page = child->pages_.lower_bound(start);
            page != child->pages_.end() && page->first < end; ++page) {
            auto& snapshot = page->second;
            if (snapshot.shared_writable) {
                const auto guard = snapshot.backing->lock_instruction_read();
                auto backing =
                    std::make_shared<GuestPageBacking>(*snapshot.backing);
                snapshot = Page { std::move(backing) };
            }
        }
    };

    // Stage all metadata before changing the parent's map. Only sparse
    // resident pages are visited even for large demand-zero shared ranges.
    for (auto region = vm_map_.region_at_or_after(0); region;
        region = vm_map_.region_at_or_after(region->end)) {
        if (region->inheritance == VmInheritance::None) {
            child->unmap_locked(region->address, region->end);
            continue;
        }
        auto cursor = region->address;
        while (cursor < region->end) {
            const auto next = parent_shared.upper_bound(cursor);
            const auto previous =
                next == parent_shared.begin() ? next : std::prev(next);
            const auto existing =
                previous != next && previous->second.end > cursor;
            if (existing) {
                const auto end = std::min(region->end, previous->second.end);
                const auto& backing = previous->second.backing;
                if (region->inheritance == VmInheritance::Share) {
                    child->shared_mappings_.emplace(
                        cursor, SharedMapping { end, backing });
                } else {
                    const auto& resident = backing->resident;
                    child->pages_.insert(resident.lower_bound(cursor),
                        resident.lower_bound(end));
                    make_private(cursor, end);
                }
                cursor = end;
                continue;
            }

            const auto end = next == parent_shared.end()
                                 ? region->end
                                 : std::min(region->end, next->first);
            if (region->inheritance == VmInheritance::Share) {
                auto backing = std::make_shared<SharedPages>();
                backing->resident.insert(
                    pages_.lower_bound(cursor), pages_.lower_bound(end));
                backing->executable = has_permission(
                    region->permissions, MemoryPermission::Execute);
                parent_shared.emplace_hint(
                    next, cursor, SharedMapping { end, backing });
                child->shared_mappings_.emplace(
                    cursor, SharedMapping { end, std::move(backing) });
            } else {
                make_private(cursor, end);
            }
            cursor = end;
        }
    }

    if (!child->shared_mappings_.empty()) {
        if (!shared_pages_mutex_)
            shared_pages_mutex_ = std::make_shared<std::mutex>();
        child->shared_pages_mutex_ = shared_pages_mutex_;
        for (const auto& [start, mapping] : child->shared_mappings_) {
            pages_.erase(
                pages_.lower_bound(start), pages_.lower_bound(mapping.end));
            child->pages_.erase(child->pages_.lower_bound(start),
                child->pages_.lower_bound(mapping.end));
        }
        shared_mappings_.swap(parent_shared);
    }
    return child;
}

std::optional<std::vector<std::shared_ptr<GuestPageBacking>>>
AddressSpace64::share_pages(std::uint64_t address, std::uint64_t size)
{
    const auto end = mapping_end(address, size);
    if (!end || (address & page_mask) != 0 || (size & page_mask) != 0)
        return std::nullopt;
    const std::scoped_lock lock { mutex_ };
    if (!vm_map_.accessible(address, *end, MemoryPermission::None))
        return std::nullopt;
    const auto shared_lock = lock_shared_pages();
    std::vector<std::shared_ptr<GuestPageBacking>> result;
    std::vector<Page*> exported;
    result.reserve(size / page_size);
    exported.reserve(size / page_size);
    for (auto base = address; base < *end; base += page_size) {
        auto* shared = shared_pages_locked(base);
        auto& pages = shared ? shared->resident : pages_;
        auto* page = find_or_fault_page_locked(base, pages);
        if (!page) {
            page = &pages
                        .emplace(
                            base, Page { std::make_shared<GuestPageBacking>() })
                        .first->second;
        }
        const auto detach =
            page->file_cached ||
            (!page->shared_writable && page->backing.use_count() != 1);
        result.push_back(
            detach ? std::make_shared<GuestPageBacking>(*page->backing)
                   : page->backing);
        exported.push_back(page);
    }
    auto base = address;
    for (std::size_t index = 0; index < result.size(); ++index) {
        auto& backing = result[index];
        const auto* shared = shared_pages_locked(base);
        if ((shared && shared->executable) ||
            vm_map_.overlaps(base, base + page_size, MemoryPermission::Execute))
            backing->enable_shared_execution_tracking();
        else
            static_cast<void>(backing->enable_shared_write_tracking());
        *exported[index] = Page { backing, false, true };
        base += page_size;
    }
    return result;
}

bool AddressSpace64::map_page_backings(std::uint64_t address,
    std::span<const std::shared_ptr<GuestPageBacking>> backings,
    MemoryPermission permissions)
{
    if (backings.empty() || backings.size() > address_limit / page_size ||
        (address & page_mask) != 0)
        return false;
    const auto end = mapping_end(address, backings.size() * page_size);
    if (!end ||
        std::ranges::any_of(backings, [](const auto& page) { return !page; }))
        return false;
    const std::scoped_lock lock { mutex_ };
    if (vm_map_.overlaps(address, *end))
        return false;

    PageMap pages;
    auto base = address;
    for (const auto& backing : backings) {
        backing->materialize();
        pages.emplace_hint(pages.end(), base, Page { backing, false, true });
        base += page_size;
    }
    if (!map_locked(address, *end, permissions, MappingMode::Exclusive,
            { .inheritance = VmInheritance::Share }))
        return false;
    for (const auto& backing : backings) {
        if (has_permission(permissions, MemoryPermission::Execute))
            backing->enable_shared_execution_tracking();
        else
            static_cast<void>(backing->enable_shared_write_tracking());
    }
    pages_.merge(pages);
    return true;
}

void AddressSpace64::clear()
{
    const std::scoped_lock lock { mutex_ };
    vm_map_.clear();
    file_mappings_.clear();
    pages_.clear();
    shared_mappings_.clear();
    shared_pages_mutex_.reset();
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
    shared_mappings_.swap(prepared.shared_mappings_);
    shared_pages_mutex_.swap(prepared.shared_pages_mutex_);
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
    const auto shared_lock = lock_shared_pages();
    auto count = pages_.size();
    for (const auto& [start, mapping] : shared_mappings_) {
        const auto& resident = mapping.backing->resident;
        count += static_cast<std::size_t>(std::distance(
            resident.lower_bound(start), resident.lower_bound(mapping.end)));
    }
    return count;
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

AddressSpace64::SharedPages* AddressSpace64::shared_pages_locked(
    std::uint64_t base) const
{
    const auto after = shared_mappings_.upper_bound(base);
    if (after == shared_mappings_.begin())
        return nullptr;
    const auto mapping = std::prev(after);
    return base < mapping->second.end ? mapping->second.backing.get() : nullptr;
}

std::unique_lock<std::mutex> AddressSpace64::lock_shared_pages() const
{
    return shared_pages_mutex_ ? std::unique_lock { *shared_pages_mutex_ }
                               : std::unique_lock<std::mutex> { };
}

AddressSpace64::Page* AddressSpace64::find_or_fault_page_locked(
    std::uint64_t base) const
{
    auto* shared = shared_pages_locked(base);
    return find_or_fault_page_locked(base, shared ? shared->resident : pages_);
}

AddressSpace64::Page* AddressSpace64::find_or_fault_page_locked(
    std::uint64_t base, PageMap& pages) const
{
    const auto resident = pages.lower_bound(base);
    if (resident != pages.end() && resident->first == base)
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
    return &pages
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
            const auto lock = page->shared_writable
                                  ? page->backing->lock_instruction_read()
                                  : std::shared_lock<std::shared_mutex> { };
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
    std::uint64_t address, std::span<const std::byte> data, bool lock_backings)
{
    const auto start = address;
    bool shared_code_written = false;
    while (!data.empty()) {
        const auto count = page_chunk(address, data.size());
        const auto base = page_base(address);
        auto* shared = shared_pages_locked(base);
        auto& pages = shared ? shared->resident : pages_;
        auto* page = find_or_fault_page_locked(base, pages);
        if (!page) {
            page = &pages
                        .emplace(
                            base, Page { std::make_shared<GuestPageBacking>() })
                        .first->second;
        } else if (page->file_cached ||
                   (!page->shared_writable && page->backing.use_count() > 1)) {
            page->backing = std::make_shared<GuestPageBacking>(*page->backing);
            page->file_cached = false;
        }
        auto& backing = *page->backing;
        const auto lock = backing.lock_instruction_write(
            page->shared_writable && lock_backings);
        const auto offset = static_cast<std::uint32_t>(address & page_mask);
        std::copy_n(data.data(), count, backing.bytes.data() + offset);
        if (page->shared_writable) {
            backing.invalidate_reservation_identity(offset, count);
            backing.mark_shared_write();
        }
        shared_code_written |= shared && shared->executable;
        data = data.subspan(count);
        address += count;
    }
    if (shared_code_written)
        shared_executable_generation_.fetch_add(1, std::memory_order_release);
    else if (vm_map_.overlaps(start, address, MemoryPermission::Execute))
        invalidate_executable();
}

bool AddressSpace64::write_checked(std::uint64_t address,
    std::span<const std::byte> data, MemoryPermission access)
{
    const std::scoped_lock lock { mutex_ };
    if (!accessible_locked(address, data.size(), access))
        return false;
    const auto shared_lock = lock_shared_pages();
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
    const auto shared_lock = lock_shared_pages();
    read_locked(address, data);
    return true;
}

bool AddressSpace64::copy_to_user(std::uint64_t address,
    std::span<const std::byte> data, std::size_t* transferred)
{
    const std::scoped_lock lock { mutex_ };
    const auto shared_lock = lock_shared_pages();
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
    const auto shared_lock = lock_shared_pages();
    std::string result;
    while (result.size() < maximum_size) {
        const auto count = page_chunk(address, maximum_size - result.size());
        if (!accessible_locked(address, count, MemoryPermission::Read))
            return std::nullopt;
        const auto* page = find_or_fault_page_locked(page_base(address));
        if (!page)
            return result;
        const auto backing_lock = page->shared_writable
                                      ? page->backing->lock_instruction_read()
                                      : std::shared_lock<std::shared_mutex> { };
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
    const auto shared_lock = lock_shared_pages();

    // Independent mappings may share physical storage at different virtual
    // addresses. Acquire each distinct alias's physical lock in pointer order
    // and hold it across comparison and publication.
    std::vector<GuestPageBacking*> aliases;
    for (auto base = page_base(address); base < address + expected.size();
        base += page_size) {
        const auto* page = find_or_fault_page_locked(base);
        if (page && page->shared_writable)
            aliases.push_back(page->backing.get());
    }
    std::ranges::sort(aliases, std::less<GuestPageBacking*> { });
    aliases.erase(std::ranges::unique(aliases).begin(), aliases.end());
    std::vector<std::unique_lock<std::shared_mutex>> backing_locks;
    backing_locks.reserve(aliases.size());
    for (const auto backing : aliases)
        backing_locks.push_back(backing->lock_instruction_write());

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
    write_locked(start, desired, false);
    return true;
}

void AddressSpace64::invalidate_executable() noexcept
{
    executable_generation_.fetch_add(1, std::memory_order_release);
}

} // namespace ilemu
