// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, you can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space64.hpp"
#include "foundation/arm64_perf_events.hpp"
#include "foundation/code_signature.hpp"
#include "foundation/file_page_transform.hpp"
#include "foundation/shared_file_writeback.hpp"
#include "foundation/shared_page_group.hpp"
#include "foundation/vm_purgable.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory_resource>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace ilemu {
namespace {

    constexpr auto page_size = AddressSpace64::page_size;
    constexpr auto page_mask = page_size - 1;
    constexpr auto address_limit = std::numeric_limits<std::uint64_t>::max();
    // Start above the usual Mach-O __PAGEZERO and keep dyld's images
    // representable in libobjc's compact isa pointer. Fixed system mappings
    // include the high commpage.
    constexpr std::uint64_t allocation_base = 0x1'0000'0000;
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

    void record_vm_fault()
    {
        if (auto* events = TaskVmEvents::current())
            events->fault();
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
        std::uint64_t size, int source_descriptor,
        std::shared_ptr<const GuestVerifiedCodeFile>& verified,
        bool shared_vnode)
    {
        if (verified && verified->view &&
            file_descriptor_generation(source_descriptor) == verified->view->generation()) {
            const auto& view = verified->view;
            if (auto file = file_cache()->open_mapping(path, offset, size,
                    view->generation(), view->content_identity(), { }, view)) {
                if (verified->start == verified->end) {
                    (*file)->immutable_data_only = true;
                    verified.reset();
                }
                return std::move(*file);
            }
        }
        verified.reset();
        using Extent = FileMappingPreparation::Extent;
        const auto preparation =
            FileMappingPreparation::begin(file_cache(), path, offset, size,
                source_descriptor, false, AddressSpace64::user_page_size,
                shared_vnode ? Extent::LiveVnode : Extent::Fixed);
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

void VmPurgableObject::track_page(
    const std::shared_ptr<GuestPageBacking>& page)
{
    const std::lock_guard lock { mutex_ };
    static_cast<void>(page->enable_shared_write_tracking());
    pages_.try_emplace(page, page->shared_write_generation());
}

bool VmPurgableObject::discard_contents_locked()
{
    std::vector<std::shared_ptr<GuestPageBacking>> retained;
    SurfaceCpuAccessSet access;
    for (const auto& [backing, generation] : pages_) {
        static_cast<void>(generation);
        if (auto page = backing.lock()) {
            if (auto* gate = page->surface_publication_gate()) {
                if (!access.acquire(gate))
                    return false;
                retained.push_back(std::move(page));
            }
        }
    }
    for (auto entry = pages_.begin(); entry != pages_.end();) {
        if (const auto page = entry->first.lock()) {
            const auto lock = page->lock_instruction_write();
            const GuestSurfaceWriteTracker::Write surface_write { page->surface_tracker() };
            page->bytes.fill(std::byte { });
            page->invalidate_reservation_identity();
            page->mark_shared_write();
            entry->second = page->shared_write_generation();
            ++entry;
        } else {
            entry = pages_.erase(entry);
        }
    }
    discard_epoch_.fetch_add(1, std::memory_order_acq_rel);
    state_ = vm_purgable::empty;
    return true;
}

std::optional<bool> VmPurgableObject::refilled_since_discard_locked() const
{
    for (const auto& [backing, generation] : pages_) {
        if (const auto page = backing.lock()) {
            SurfaceCpuAccessSet access;
            if (!access.acquire(page->surface_publication_gate()))
                return std::nullopt;
            if (page->shared_write_generation() != generation)
                return true;
        }
    }
    return false;
}

std::optional<std::uint32_t> VmPurgableObject::control(
    std::uint32_t command, std::uint32_t argument)
{
    using namespace vm_purgable;
    const std::lock_guard lock { mutex_ };
    if (state_ == denied)
        return std::nullopt;
    if (command == get_state)
        return state_;
    if (command != set_state || (argument & ~argument_mask) != 0)
        return std::nullopt;

    const auto previous = state_;
    const auto requested = argument & state_mask;
    discard_when_volatile_ |= (argument & debug_empty) != 0;
    if (requested == empty ||
        (requested == volatile_memory && discard_when_volatile_)) {
        if (previous != empty && !discard_contents_locked())
            return std::nullopt;
    } else if (requested == volatile_memory && previous == empty) {
        const auto refilled = refilled_since_discard_locked();
        if (!refilled)
            return std::nullopt;
        if (*refilled)
            state_ = requested;
    } else {
        state_ = requested;
    }
    return previous;
}

void VmPurgableObject::purge_if_volatile()
{
    const std::lock_guard lock { mutex_ };
    if (state_ == vm_purgable::volatile_memory)
        static_cast<void>(discard_contents_locked());
}

std::atomic<std::uint64_t> AddressSpace64::executable_generation_source_ { 1 };
std::atomic<std::uint64_t> AddressSpace64::shared_executable_generation_ { };

AddressSpace64::MappingLock AddressSpace64::lock_mappings() const
{
    std::unique_lock facade { mutex_ };
    std::unique_lock<std::mutex> vfork;
    if (mappings_->vfork_mutex)
        vfork = std::unique_lock { *mappings_->vfork_mutex };
    return { std::move(facade), std::move(vfork) };
}

AddressSpace64::MappingState::~MappingState()
{
    try {
        static_cast<void>(sync_shared_files(0, user_address_end, false));
    } catch (const std::bad_alloc&) {
        // Address-space retirement cannot fail during memory pressure.
    }
}

bool AddressSpace64::MappingState::sync_shared_files(
    std::uint64_t start, std::uint64_t end, bool synchronous) const
{
    std::optional<SharedFileWriteback> writeback;
    const auto append = [&](const PageMap& resident,
                            std::uint64_t lower, std::uint64_t upper) {
        for (auto page = resident.lower_bound(lower);
             page != resident.end() && page->first < upper; ++page) {
            const auto& backing = page->second.backing;
            if (!backing->shared_file_vnode() || backing->shared_write_generation() == 0)
                continue;
            if (!writeback)
                writeback.emplace(nullptr);
            const auto lock = backing->lock_instruction_read();
            writeback->append(backing);
        }
    };
    append(pages, start, end);
    for (const auto& [address, shared] : shared_mappings) {
        if (start < shared.end && address < end)
            append(shared.backing->resident, std::max(address, start), std::min(shared.end, end));
    }
    auto success = !writeback || writeback->finish(synchronous)->succeeded();
    // Another mapping can dirty this vnode before our own mapping faults it.
    for (const auto& [address, mapping] : files) {
        if (mapping.shared_vnode && start < mapping.end && address < end) {
            const auto begin = mapping.file_offset + std::max(address, start) - address;
            const auto limit = mapping.file_offset + std::min(mapping.end, end) - address;
            if (!file_cache()->flush_shared_vnode(mapping.backing->io_state->file_descriptor,
                    begin, limit, synchronous))
                success = false;
        }
    }
    return success;
}

AddressSpace64::FileSyncResult AddressSpace64::synchronize_file_mappings(
    std::uint64_t address, std::uint64_t size, bool synchronous)
{
    const auto end = mapping_end(address, size);
    if (!end)
        return FileSyncResult::Unmapped;
    const auto lock = lock_mappings();
    const auto start = page_base(address);
    if (!mappings_->map.accessible(start, *end, MemoryPermission::None))
        return FileSyncResult::Unmapped;
    return mappings_->sync_shared_files(start, *end, synchronous)
        ? FileSyncResult::Success : FileSyncResult::IoError;
}

std::shared_ptr<SharedFileWriteback> capture_arm64_shared_writeback(int descriptor)
{
    return file_cache()->capture_shared_vnode(descriptor);
}

bool AddressSpace64::flush_shared_file_descriptor(int descriptor)
{
    return file_cache()->flush_shared_vnode(descriptor);
}

void AddressSpace64::reflect_file_descriptor_write(int descriptor,
    std::uint64_t offset, std::span<const std::byte> bytes)
{
    static_cast<void>(file_cache()->reflect_descriptor_write(descriptor, offset, bytes));
}

void AddressSpace64::reflect_file_descriptor_truncate(int descriptor, std::uint64_t size)
{
    file_cache()->reflect_shared_vnode_truncate(descriptor, size);
}

bool AddressSpace64::map(std::uint64_t address, std::uint64_t size,
    MemoryPermission permissions, MappingMode mode,
    VmMappingAttributes attributes, std::shared_ptr<VmPurgableObject> purgable)
{
    const auto end = mapping_end(address, size);
    if (!end)
        return false;
    const auto lock = lock_mappings();
    return map_locked(page_base(address), *end, permissions, mode,
        attributes, {}, std::move(purgable));
}

std::optional<std::uint64_t> AddressSpace64::allocate(std::uint64_t size,
    MemoryPermission permissions, std::uint64_t hint, std::uint64_t alignment,
    VmMappingAttributes attributes, std::shared_ptr<VmPurgableObject> purgable)
{
    const auto rounded_size = mapping_end(0, size);
    if (!rounded_size || alignment < page_size ||
        !std::has_single_bit(alignment))
        return std::nullopt;
    const auto lock = lock_mappings();
    const auto address = find_free_range_locked(*rounded_size, hint, alignment);
    if (!address || !map_locked(*address, *address + *rounded_size, permissions,
                        MappingMode::Exclusive, attributes, {}, std::move(purgable)))
        return std::nullopt;
    return address;
}

bool AddressSpace64::map_file(std::uint64_t address, std::uint64_t size,
    MemoryPermission permissions, const std::filesystem::path& path,
    std::uint64_t file_offset, MappingMode mode, int source_descriptor,
    VmMappingAttributes attributes, std::shared_ptr<const GuestVerifiedCodeFile> verified,
    std::shared_ptr<GuestFileGenerationRegistry> live_file_registry)
{
    const auto end = mapping_end(address, size);
    if (!end || (address & page_mask) != 0)
        return false;
    auto file = open_file_mapping(path, file_offset, size, source_descriptor,
        verified, static_cast<bool>(live_file_registry));
    if (!file)
        return false;
    if (live_file_registry)
        file->generation_registry = live_file_registry;
    const auto lock = lock_mappings();
    return map_locked(address, *end, permissions, mode, attributes,
        std::move(file), {}, std::move(verified), static_cast<bool>(live_file_registry));
}

bool AddressSpace64::transform_file_mapping(
    std::uint64_t address, std::shared_ptr<const FilePageTransform> transform)
{
    const auto lock = lock_mappings();
    const auto entry = mappings_->files.find(address);
    if (!transform || entry == mappings_->files.end())
        return false;
    auto& mapping = entry->second;
    if (mapping.shared_vnode || mapping.backing->shared_anonymous_pages ||
        mapping.verified || mapping.transform ||
        mappings_->map.overlaps(
            address, mapping.end, MemoryPermission::Execute))
        return false;
    const auto page = mappings_->pages.lower_bound(address);
    if (page != mappings_->pages.end() && page->first < mapping.end)
        return false;
    mapping.transform = std::move(transform);
    return true;
}

std::optional<std::uint64_t> AddressSpace64::allocate_file(std::uint64_t size,
    MemoryPermission permissions, const std::filesystem::path& path,
    std::uint64_t file_offset, std::uint64_t hint, int source_descriptor,
    std::uint64_t alignment, VmMappingAttributes attributes,
    std::shared_ptr<const GuestVerifiedCodeFile> verified,
    std::shared_ptr<GuestFileGenerationRegistry> live_file_registry)
{
    const auto rounded_size = mapping_end(0, size);
    if (!rounded_size || alignment < page_size ||
        !std::has_single_bit(alignment))
        return std::nullopt;
    auto file = open_file_mapping(path, file_offset, size, source_descriptor,
        verified, static_cast<bool>(live_file_registry));
    if (!file)
        return std::nullopt;
    if (live_file_registry)
        file->generation_registry = live_file_registry;
    const auto lock = lock_mappings();
    const auto address = find_free_range_locked(*rounded_size, hint, alignment);
    if (!address || !map_locked(*address, *address + *rounded_size, permissions,
                        MappingMode::Exclusive, attributes, std::move(file), {},
                        std::move(verified), static_cast<bool>(live_file_registry)))
        return std::nullopt;
    return address;
}

std::optional<std::uint64_t> AddressSpace64::map_shared_object(
    std::uint64_t hint, std::uint64_t size, MemoryPermission permissions,
    std::shared_ptr<GuestFileBacking> backing, bool fixed,
    VmMappingAttributes attributes)
{
    if (!backing || !backing->shared_anonymous_pages ||
        !has_permission(attributes.maximum_permissions, permissions) ||
        (fixed && (hint & (user_page_size - 1U)) != 0))
        return std::nullopt;
    const auto length = mapping_end(0, size);
    if (!length)
        return std::nullopt;
    const auto lock = lock_mappings();
    const auto address = fixed ? std::optional { hint }
                               : find_free_range_locked(*length, hint, user_page_size);
    if (!address)
        return std::nullopt;
    const auto end = mapping_end(*address, *length);
    if (!end || !map_locked(*address, *end, permissions,
                    fixed ? MappingMode::Replace : MappingMode::Exclusive,
                    attributes, std::move(backing)))
        return std::nullopt;
    return address;
}

bool AddressSpace64::map_locked(std::uint64_t start, std::uint64_t end,
    MemoryPermission permissions, MappingMode mode,
    VmMappingAttributes attributes, std::shared_ptr<GuestFileBacking> file,
    std::shared_ptr<VmPurgableObject> purgable,
    std::shared_ptr<const GuestVerifiedCodeFile> verified, bool shared_vnode)
{
    if (!has_permission(all_permissions, attributes.maximum_permissions) ||
        !has_permission(attributes.maximum_permissions, permissions))
        return false;
    if (shared_vnode && (!file || !file->object_identity || verified ||
            file->immutable_snapshot || file->immutable_file_view))
        return false;
    if (verified_execution_required_ &&
        has_permission(permissions, MemoryPermission::Execute) &&
        (!file || !verified || !verified->contains(file->first_offset, end - start)))
        return false;
    bool executable_unmapped = false;
    if (mode == MappingMode::Replace) {
        executable_unmapped = unmap_locked(start, end);
    } else if (mappings_->map.overlaps(start, end)) {
        return false;
    }
    if (has_permission(permissions, MemoryPermission::Execute) &&
        (purgable || shared_vnode || (file && file->shared_anonymous_pages)))
        track_shared_execution({ start, end });
    if (file) {
        const auto offset = file->first_offset;
        if (!shared_vnode && permissions == (MemoryPermission::Read | MemoryPermission::Execute)
            && verified && verified->view && offset >= verified->start && offset < verified->end) {
            // The VM mapping can include unsigned padding. Only complete
            // instructions within the authenticated prefix are shareable.
            const auto length = std::min(end - start, verified->end - offset) & ~std::uint64_t { 3 };
            if (length != 0)
                mappings_->immutable_code_regions.push_back(
                    { start, start + length, offset, verified->view->content_identity() });
        }
        mappings_->file_interval = {};
        mappings_->files.emplace(
            start, FileMapping { end, offset, std::move(file), std::move(verified), shared_vnode });
    }
    mappings_->map.map_or(start, end, permissions, attributes, std::move(purgable));
    // Unmapping executable pages already recorded the full replacement range.
    if (!executable_unmapped &&
        has_permission(permissions, MemoryPermission::Execute))
        invalidate_executable(ExecutableRange { start, end });
    return true;
}

std::optional<std::uint64_t> AddressSpace64::find_free_range_locked(
    std::uint64_t size, std::uint64_t hint, std::uint64_t alignment) const
{
    auto candidate = round_up(hint == 0 ? allocation_base : hint, alignment);
    // Leave the entire dyld window free, including gaps between segments
    // and addresses reserved for a cache that has not been mapped yet.
    while (candidate && *candidate < shared_region_base &&
           size <= shared_region_base - *candidate) {
        const auto region = mappings_->map.region_at_or_after(*candidate);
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
    const auto lock = lock_mappings();
    unmap_locked(page_base(address), *end);
    return true;
}

std::vector<AddressSpace64::ImmutableCodeRegion> AddressSpace64::immutable_code_regions() const
{
    const auto lock = lock_mappings();
    return mappings_->immutable_code_regions;
}

void AddressSpace64::revoke_immutable_code_locked(std::uint64_t start, std::uint64_t end)
{
    // Shared direct links stay inside a domain. Evict every entry into each
    // detached domain (including untouched pages that could branch here).
    // The normal range journal also resets the RSB and unpatches private
    // callers, without discarding translations for unrelated images.
    std::erase_if(mappings_->immutable_code_regions, [&](const auto& region) {
        if (start >= region.end || region.start >= end)
            return false;
        invalidate_executable(ExecutableRange { region.start, region.end });
        return true;
    });
}

bool AddressSpace64::unmap_locked(std::uint64_t start, std::uint64_t end)
{
    preserve_resident_peak_locked();
    static_cast<void>(mappings_->sync_shared_files(start, end, false));
    const bool was_executable =
        mappings_->map.overlaps(start, end, MemoryPermission::Execute);
    revoke_immutable_code_locked(start, end);
    mappings_->map.unmap(start, end);
    unmap_file_locked(start, end);
    unmap_shared_locked(start, end);
    mappings_->erase_local_pages(start, end);
    if (was_executable) {
        mappings_->shared_code_dirty = mappings_->shared_code_count != 0;
        invalidate_executable(ExecutableRange { start, end });
    }
    return was_executable;
}

void AddressSpace64::unmap_file_locked(std::uint64_t start, std::uint64_t end)
{
    mappings_->file_interval = {};
    auto iter = mappings_->files.lower_bound(start);
    if (iter != mappings_->files.begin()) {
        auto previous = std::prev(iter);
        auto& mapping = previous->second;
        if (mapping.end > start) {
            if (mapping.end > end) {
                mappings_->files.emplace_hint(iter, end,
                    FileMapping { mapping.end,
                        mapping.file_offset + (end - previous->first),
                        mapping.backing, mapping.verified, mapping.shared_vnode,
                        mapping.transform });
            }
            mapping.end = start;
        }
    }
    while (iter != mappings_->files.end() && iter->first < end) {
        if (iter->second.end > end) {
            auto tail = mappings_->files.extract(iter);
            tail.mapped().file_offset += end - tail.key();
            tail.key() = end;
            mappings_->files.insert(std::move(tail));
            break;
        }
        iter = mappings_->files.erase(iter);
    }
}

void AddressSpace64::unmap_shared_locked(std::uint64_t start, std::uint64_t end)
{
    mappings_->recent_shared = {};
    auto iter = mappings_->shared_mappings.lower_bound(start);
    if (iter != mappings_->shared_mappings.begin()) {
        auto& previous = std::prev(iter)->second;
        if (previous.end > start) {
            if (previous.end > end)
                mappings_->shared_mappings.emplace_hint(iter, end, previous);
            previous.end = start;
        }
    }
    while (iter != mappings_->shared_mappings.end() && iter->first < end) {
        if (iter->second.end > end) {
            auto tail = mappings_->shared_mappings.extract(iter);
            tail.key() = end;
            mappings_->shared_mappings.insert(std::move(tail));
            break;
        }
        iter = mappings_->shared_mappings.erase(iter);
    }
}

bool AddressSpace64::protect(std::uint64_t address, std::uint64_t size,
    MemoryPermission permissions, bool set_maximum, bool copy)
{
    const auto end = mapping_end(address, size);
    if (!end)
        return false;
    const auto lock = lock_mappings();
    const auto start = page_base(address);
    if (verified_execution_required_ &&
        has_permission(permissions, MemoryPermission::Execute)) {
        const auto shared_lock = lock_shared_pages();
        if (!verified_code_locked(start, *end - start))
            return false;
    }
    const auto result = mappings_->map.protect(
        start, *end, permissions, set_maximum, copy);
    if (result.error == VmMap64::ProtectionError::None) {
        revoke_immutable_code_locked(start, *end);
        mappings_->invalidate_write_pte_range(start, *end);
        if (!has_permission(permissions, MemoryPermission::Read))
            mappings_->invalidate_read_pte_range(start, *end);
    }
    if (result.error == VmMap64::ProtectionError::None && !set_maximum &&
        has_permission(permissions, MemoryPermission::Execute)) {
        const auto shared_lock = lock_shared_pages();
        if (overlaps_shared_file(start, *end))
            track_shared_execution({ start, *end });
        const auto track = [this](const PageMap& pages, std::uint64_t begin,
                               std::uint64_t limit) {
            for (auto page = pages.lower_bound(begin);
                page != pages.end() && page->first < limit; ++page) {
                if (page->second.shared_writable) {
                    track_shared_execution({ page->first, page->first + page_size });
                    page->second.backing->enable_shared_execution_tracking();
                }
            }
        };
        track(mappings_->pages, start, *end);
        auto mapping = mappings_->shared_mappings.upper_bound(address);
        if (mapping != mappings_->shared_mappings.begin() &&
            std::prev(mapping)->second.end > address)
            --mapping;
        for (; mapping != mappings_->shared_mappings.end() &&
               mapping->first < *end;
            ++mapping) {
            track_shared_execution({ std::max(start, mapping->first), std::min(*end, mapping->second.end) });
            mapping->second.backing->executable = true;
            track(mapping->second.backing->resident,
                std::max(start, mapping->first),
                std::min(*end, mapping->second.end));
        }
    }
    if (result.executable_permissions_changed) {
        if (!has_permission(permissions, MemoryPermission::Execute))
            mappings_->shared_code_dirty = mappings_->shared_code_count != 0;
        invalidate_executable(ExecutableRange { start, *end });
    }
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
    const auto lock = lock_mappings();
    return mappings_->map.inherit(page_base(address), *end, inheritance);
}

std::unique_ptr<AddressSpace64> AddressSpace64::clone()
{
    auto child = std::make_unique<AddressSpace64>();
    const auto lock = lock_mappings();
    const auto shared_lock = lock_shared_pages();
    child->mappings_->map = mappings_->map;
    child->mappings_->file_interval = {};
    child->mappings_->files = mappings_->files;
    child->mappings_->immutable_code_regions = mappings_->immutable_code_regions;
    child->mappings_->pages = mappings_->pages;
    mappings_->invalidate_write_pte_all();
    child->mappings_->invalidate_write_pte_all();
    child->verified_execution_required_ = verified_execution_required_;
    auto parent_shared = mappings_->shared_mappings;
    SurfaceCpuAccessSet surface_access;
    const auto make_private = [&](std::uint64_t start, std::uint64_t end) {
        for (auto page = child->mappings_->pages.lower_bound(start);
            page != child->mappings_->pages.end() && page->first < end;
            ++page) {
            auto& snapshot = page->second;
            if (snapshot.shared_writable) {
                if (!surface_access.acquire(snapshot.backing->surface_publication_gate()))
                    throw std::runtime_error { "IOSurface publication failed before fork" };
                const auto guard = snapshot.backing->lock_instruction_read();
                auto backing =
                    std::make_shared<GuestPageBacking>(*snapshot.backing);
                snapshot = Page { std::move(backing) };
            }
        }
    };

    // Stage all metadata before changing the parent's map. Only sparse
    // resident pages are visited even for large demand-zero shared ranges.
    for (auto region = mappings_->map.region_at_or_after(0); region;
        region = mappings_->map.region_at_or_after(region->end)) {
        if (region->inheritance == VmInheritance::None) {
            child->unmap_locked(region->address, region->end);
            continue;
        }
        if (region->inheritance == VmInheritance::Copy && region->purgable)
            child->mappings_->map.clear_purgable_for_copy(region->address);
        if (has_permission(region->permissions, MemoryPermission::Execute)) {
            if (region->inheritance == VmInheritance::Share) {
                track_shared_execution({ region->address, region->end });
                child->track_shared_execution({ region->address, region->end });
                revoke_immutable_code_locked(region->address, region->end);
                child->revoke_immutable_code_locked(region->address, region->end);
            } else if (child->overlaps_shared_file(region->address, region->end)) {
                child->track_shared_execution({ region->address, region->end });
            }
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
                    child->mappings_->shared_mappings.emplace(
                        cursor, SharedMapping { end, backing });
                } else {
                    const auto& resident = backing->resident;
                    child->mappings_->pages.insert(resident.lower_bound(cursor),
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
                backing->resident.insert(mappings_->pages.lower_bound(cursor),
                    mappings_->pages.lower_bound(end));
                backing->executable = has_permission(
                    region->permissions, MemoryPermission::Execute);
                parent_shared.emplace_hint(
                    next, cursor, SharedMapping { end, backing });
                child->mappings_->shared_mappings.emplace(
                    cursor, SharedMapping { end, std::move(backing) });
            } else {
                make_private(cursor, end);
            }
            cursor = end;
        }
    }

    if (!child->mappings_->shared_mappings.empty()) {
        if (!mappings_->fork_mutex)
            mappings_->fork_mutex = std::make_shared<std::mutex>();
        child->mappings_->recent_shared = {};
        child->mappings_->fork_mutex = mappings_->fork_mutex;
        for (const auto& [start, mapping] : child->mappings_->shared_mappings) {
            mappings_->erase_local_pages(start, mapping.end);
            child->mappings_->erase_local_pages(start, mapping.end);
        }
        mappings_->recent_shared = {};
        mappings_->shared_mappings.swap(parent_shared);
    }
    // Pruning noninherited ranges built no resident history for the child.
    child->peak_resident_pages_ = 0;
    return child;
}

std::unique_ptr<AddressSpace64> AddressSpace64::borrow_for_vfork()
{
    auto child = std::make_unique<AddressSpace64>();
    const auto lock = lock_mappings();
    if (!mappings_->vfork_mutex)
        mappings_->vfork_mutex = std::make_unique<std::mutex>();
    mappings_->invalidate_write_pte_all();
    child->mappings_ = mappings_;
    child->image_generation_ = image_generation_;
    child->verified_execution_required_ = verified_execution_required_;
    return child;
}

std::optional<std::vector<std::shared_ptr<GuestPageBacking>>>
AddressSpace64::share_pages(std::uint64_t address, std::uint64_t size)
{
    const auto end = mapping_end(address, size);
    if (!end || (address & page_mask) != 0 || (size & page_mask) != 0)
        return std::nullopt;
    const auto lock = lock_mappings();
    if (!mappings_->map.accessible(address, *end, MemoryPermission::None))
        return std::nullopt;
    const auto shared_lock = lock_shared_pages();
    std::vector<std::shared_ptr<GuestPageBacking>> result;
    std::vector<Page*> exported;
    SurfaceCpuAccessSet surface_access;
    result.reserve(size / page_size);
    exported.reserve(size / page_size);
    for (auto base = address; base < *end; base += page_size) {
        auto* shared = shared_pages_locked(base);
        auto& pages = shared ? shared->resident : mappings_->pages;
        auto* page = find_or_fault_page_locked(base, pages);
        if (!page)
            page = allocate_page_locked(base, pages);
        if (!surface_access.acquire(page->backing->surface_publication_gate()))
            return std::nullopt;
        const auto detach =
            page->file_cached ||
            (!page->shared_writable && page->backing.use_count() != 1);
        result.push_back(
            detach ? std::make_shared<GuestPageBacking>(*page->backing)
                   : page->backing);
        exported.push_back(page);
    }
    mappings_->invalidate_read_pte_range(address, *end);
    mappings_->invalidate_write_pte_range(address, *end);
    revoke_immutable_code_locked(address, *end);
    auto base = address;
    SharedPageGroup group;
    for (std::size_t index = 0; index < result.size(); ++index) {
        auto& backing = result[index];
        group.attach(*backing);
        const auto* shared = shared_pages_locked(base);
        const bool executable = mappings_->map.overlaps(
            base, base + page_size, MemoryPermission::Execute);
        if (executable)
            track_shared_execution({ base, base + page_size });
        if (executable || (shared && shared->executable))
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
    return map_page_backings(address, backings, permissions, page_size,
        { .inheritance = VmInheritance::Share }, MappingMode::Exclusive, false)
        .has_value();
}

std::optional<std::uint64_t> AddressSpace64::map_page_backings(
    std::uint64_t hint, std::span<const std::shared_ptr<GuestPageBacking>> backings,
    MemoryPermission permissions, std::uint64_t alignment,
    VmMappingAttributes attributes, std::optional<MappingMode> fixed_mode, bool copy,
    std::shared_ptr<VmPurgableObject> purgable)
{
    const MappingRegion region { 0, backings.size() * page_size, permissions,
        attributes.inheritance, attributes.maximum_permissions, std::move(purgable) };
    return map_page_backings(hint, backings, std::span { &region, 1 },
        alignment, fixed_mode, copy);
}

std::optional<std::uint64_t> AddressSpace64::map_page_backings(
    std::uint64_t hint, std::span<const std::shared_ptr<GuestPageBacking>> backings,
    std::span<const MappingRegion> regions, std::uint64_t alignment,
    std::optional<MappingMode> fixed_mode, bool copy)
{
    if (backings.empty() || backings.size() > address_limit / page_size ||
        alignment < page_size || !std::has_single_bit(alignment) ||
        (fixed_mode && (hint & (alignment - 1U)) != 0))
        return std::nullopt;
    const auto length = backings.size() * page_size;
    std::uint64_t extent = 0;
    for (const auto& region : regions) {
        if (region.address != extent || region.end <= extent ||
            region.end > length || (region.end & page_mask) != 0 ||
            !has_permission(all_permissions, region.maximum_permissions) ||
            !has_permission(region.maximum_permissions, region.permissions))
            return std::nullopt;
        extent = region.end;
    }
    if (extent != length)
        return std::nullopt;
    const auto lock = lock_mappings();
    const auto address = fixed_mode ? std::optional { hint }
                                    : find_free_range_locked(length, hint, alignment);
    if (!address)
        return std::nullopt;
    const auto end = mapping_end(*address, length);
    if (!end ||
        std::ranges::any_of(backings, [](const auto& page) { return !page; }))
        return std::nullopt;
    const auto mode = fixed_mode.value_or(MappingMode::Exclusive);
    if (mode == MappingMode::Exclusive && mappings_->map.overlaps(*address, *end))
        return std::nullopt;
    if (verified_execution_required_) {
        for (const auto& region : regions) {
            if (!has_permission(region.permissions, MemoryPermission::Execute))
                continue;
            const auto range = backings.subspan(region.address / page_size,
                (region.end - region.address) / page_size);
            if (!std::ranges::all_of(range, [](const auto& backing) {
                    return backing->verified_code(0, page_size);
                }))
                return std::nullopt;
        }
    }

    PageMap pages;
    auto base = *address;
    SurfaceCpuAccessSet surface_access;
    SharedPageGroup group;
    for (const auto& backing : backings) {
        if (!surface_access.acquire(backing->surface_publication_gate()))
            return std::nullopt;
        backing->materialize();
        if (copy) {
            const auto read = backing->lock_instruction_read();
            pages.emplace_hint(pages.end(), base,
                Page { std::make_shared<GuestPageBacking>(*backing) });
        } else {
            group.attach(*backing);
            pages.emplace_hint(pages.end(), base, Page { backing, false, true });
        }
        base += page_size;
    }
    const bool executable_unmapped = mode == MappingMode::Replace &&
        unmap_locked(*address, *end);
    for (const auto& region : regions) {
        mappings_->map.map_or(*address + region.address, *address + region.end,
            region.permissions, { region.maximum_permissions, region.inheritance },
            copy ? nullptr : region.purgable);
        const auto executable =
            has_permission(region.permissions, MemoryPermission::Execute);
        if (executable && !executable_unmapped)
            invalidate_executable(
                ExecutableRange { *address + region.address, *address + region.end });
        if (!copy) {
            if (executable)
                track_shared_execution({ *address + region.address, *address + region.end });
            const auto range = backings.subspan(region.address / page_size,
                (region.end - region.address) / page_size);
            for (const auto& backing : range) {
                if (executable)
                    backing->enable_shared_execution_tracking();
                else
                    static_cast<void>(backing->enable_shared_write_tracking());
            }
        }
    }
    mappings_->pages.merge(pages);
    mappings_->invalidate_write_pte_range(*address, *end);
    mappings_->invalidate_read_pte_range(*address, *end);
    return address;
}

void AddressSpace64::clear()
{
    const auto lock = lock_mappings();
    preserve_resident_peak_locked();
    mappings_->map.clear();
    mappings_->file_interval = {};
    mappings_->files.clear();
    mappings_->immutable_code_regions.clear();
    mappings_->clear_local_pages();
    mappings_->recent_shared = {};
    mappings_->shared_mappings.clear();
    mappings_->fork_mutex.reset();
    mappings_->shared_code_count = 0;
    mappings_->shared_code_dirty = false;
    invalidate_executable();
}

void AddressSpace64::replace_contents(AddressSpace64& prepared)
{
    if (this == &prepared)
        return;

    const std::scoped_lock lock { mutex_, prepared.mutex_ };
    std::unique_lock<std::mutex> vfork;
    if (mappings_->vfork_mutex)
        vfork = std::unique_lock { *mappings_->vfork_mutex };
    preserve_resident_peak_locked();
    const auto previous = std::max(local_executable_generation_locked(),
        prepared.local_executable_generation_locked());
    // The incoming image carries its own verified regions. Drop the old
    // image's registrations unless a vfork parent still owns that map.
    if (mappings_.use_count() == 1)
        mappings_->immutable_code_regions.clear();
    mappings_.swap(prepared.mappings_);
    image_generation_ = next_executable_generation(previous);
    prepared.image_generation_ = image_generation_;
}

std::optional<AddressSpace64::MappingRegion> AddressSpace64::region_at_or_after(
    std::uint64_t address) const
{
    const auto lock = lock_mappings();
    return mappings_->map.region_at_or_after(address);
}

std::optional<AddressSpace64::MappingInfo> AddressSpace64::user_mapping_at_or_after(
    std::uint64_t address) const
{
    if (address >= user_address_end)
        return std::nullopt;
    const auto lock = lock_mappings();
    auto region = mappings_->map.region_at_or_after(address);
    if (!region || region->address >= user_address_end)
        return std::nullopt;
    region->end = std::min(region->end, user_address_end);
    const auto point = std::max(address, region->address);
    // Protection intervals may coalesce over distinct backing objects.
    const auto clip_to_backing = [&](const auto& mappings) {
        const auto next = mappings.upper_bound(point);
        if (next != mappings.begin()) {
            const auto previous = std::prev(next);
            if (point < previous->second.end) {
                region->address = std::max(region->address, previous->first);
                region->end = std::min(region->end, previous->second.end);
                return previous;
            }
            region->address = std::max(region->address, previous->second.end);
        }
        if (next != mappings.end())
            region->end = std::min(region->end, next->first);
        return mappings.end();
    };
    const auto file = clip_to_backing(mappings_->files);
    const auto shared = clip_to_backing(mappings_->shared_mappings);
    MappingInfo result { *region, 0, shared != mappings_->shared_mappings.end() };
    if (file != mappings_->files.end()) {
        result.backing_offset =
            file->second.file_offset + region->address - file->first;
        result.shared |= file->second.shared_vnode;
    }
    return result;
}

std::size_t AddressSpace64::resident_page_count() const
{
    const auto lock = lock_mappings();
    return resident_page_count_locked();
}

void AddressSpace64::preserve_resident_peak_locked() const
{
    peak_resident_pages_ = std::max(peak_resident_pages_, resident_page_count_locked());
}

std::size_t AddressSpace64::peak_resident_page_count() const
{
    const auto lock = lock_mappings();
    preserve_resident_peak_locked();
    return peak_resident_pages_;
}

AddressSpace64::MemoryUsage AddressSpace64::memory_usage() const
{
    const auto lock = lock_mappings();
    return { mappings_->map.mapped_bytes(),
        resident_page_count_locked() * page_size };
}

bool AddressSpace64::volatile_mapping_at_locked(std::uint64_t address,
    std::optional<MappingRegion>& region) const
{
    // Accounting walks resident pages in order under the map lock. Reuse
    // the interval, but still sample the object's independently mutable state.
    if (!mappings_->map.has_purgable_regions())
        return false;
    if (!region || address < region->address || address >= region->end)
        region = mappings_->map.region_at_or_after(address);
    return region && region->address <= address && region->purgable &&
        region->purgable->control(vm_purgable::get_state, 0) == vm_purgable::volatile_memory;
}

AddressSpace64::TaskMemoryUsage AddressSpace64::task_memory_usage() const
{
    const auto lock = lock_mappings();
    const auto shared_lock = lock_shared_pages();
    TaskMemoryUsage usage;
    std::optional<MappingRegion> region;
    const auto account = [&](const auto& entry) {
        const auto& [address, page] = entry;
        usage.resident_bytes += page_size;
        // The guest has no compressor or wired user-page ledger. Charge
        // resident pages that cannot be reclaimed from a file or purgeable object.
        if (!page.file_cached && !page.backing->file_backed() &&
            !volatile_mapping_at_locked(address, region))
            usage.footprint_bytes += page_size;
    };
    for (const auto& entry : mappings_->pages)
        account(entry);
    for (const auto& [start, mapping] : mappings_->shared_mappings) {
        const auto& resident = mapping.backing->resident;
        const auto end = resident.lower_bound(mapping.end);
        for (auto page = resident.lower_bound(start); page != end; ++page)
            account(*page);
    }
    return usage;
}

std::size_t AddressSpace64::resident_page_count_locked() const
{
    const auto shared_lock = lock_shared_pages();
    auto count = mappings_->pages.size();
    for (const auto& [start, mapping] : mappings_->shared_mappings) {
        const auto& resident = mapping.backing->resident;
        const auto first = resident.lower_bound(start);
        const auto last = resident.lower_bound(mapping.end);
        // A fork normally retains the whole shared tree. Split mappings
        // can cover a subset and still need the bounded walk.
        count += first == resident.begin() && last == resident.end()
            ? resident.size() : static_cast<std::size_t>(std::distance(first, last));
    }
    return count;
}

std::size_t AddressSpace64::resident_page_count(
    std::span<const AddressSpace64* const> spaces)
{
    // This temporary set releases all backing identities together.
    std::pmr::monotonic_buffer_resource scratch;
    std::pmr::unordered_set<const GuestPageBacking*> pages { &scratch };
    for (const auto* space : spaces) {
        const auto lock = space->lock_mappings();
        const auto shared_lock = space->lock_shared_pages();
        for (const auto& entry : space->mappings_->pages)
            pages.insert(entry.second.backing.get());
        for (const auto& [start, mapping] : space->mappings_->shared_mappings) {
            const auto& resident = mapping.backing->resident;
            const auto end = resident.lower_bound(mapping.end);
            for (auto page = resident.lower_bound(start); page != end; ++page)
                pages.insert(page->second.backing.get());
        }
    }
    return pages.size();
}

AddressSpace64::ResidentPages AddressSpace64::resident_page_categories(
    std::span<const AddressSpace64* const> spaces)
{
    enum : std::uint8_t { file_backed = 1, purgeable = 2 };
    ResidentPages result {};
    std::unordered_map<const GuestPageBacking*, std::uint8_t> pages;
    std::unordered_set<const MappingState*> visited;
    for (const auto* space : spaces) {
        const auto lock = space->lock_mappings();
        const auto shared_lock = space->lock_shared_pages();
        // Vfork and repeated inputs can refer to the same map. SharedPages
        // can also be visible through multiple maps with a single page owner.
        if (!visited.insert(space->mappings_.get()).second)
            continue;
        std::optional<MappingRegion> region;
        const auto collect = [&](std::uint64_t address, const Page& page, bool local) {
            if (local && page.backing.use_count() == 1) {
                ++result.total;
                result.file_backed += page.file_cached || page.backing->file_backed();
                result.purgeable += space->volatile_mapping_at_locked(address, region);
                return;
            }
            auto& flags = pages[page.backing.get()];
            if (page.file_cached || page.backing->file_backed())
                flags |= file_backed;
            if ((flags & purgeable) == 0 && space->volatile_mapping_at_locked(address, region))
                flags |= purgeable;
        };
        for (const auto& [address, page] : space->mappings_->pages)
            collect(address, page, true);
        for (const auto& [start, mapping] : space->mappings_->shared_mappings) {
            const auto& resident = mapping.backing->resident;
            const auto end = resident.lower_bound(mapping.end);
            for (auto page = resident.lower_bound(start); page != end; ++page)
                collect(page->first, page->second, false);
        }
    }
    result.total += pages.size();
    for (const auto& [_, flags] : pages) {
        result.file_backed += (flags & file_backed) != 0;
        result.purgeable += (flags & purgeable) != 0;
    }
    return result;
}

bool AddressSpace64::accessible(
    std::uint64_t address, std::size_t size, MemoryPermission access) const
{
    const auto lock = lock_mappings();
    return accessible_locked(address, size, access);
}

bool AddressSpace64::accessible_locked(
    std::uint64_t address, std::size_t size, MemoryPermission access) const
{
    if (!size)
        return true;
    if (size > address_limit - address)
        return false;
    const auto end = address + size;
    const auto summary = mappings_->map.region_summary_at(address);
    if (!summary || !has_permission(summary->permissions, access))
        return false;
    return end <= summary->end || mappings_->map.accessible(summary->end, end, access);
}

void AddressSpace64::require_verified_execution(bool required)
{
    const auto lock = lock_mappings();
    if (verified_execution_required_ != required) {
        verified_execution_required_ = required;
        invalidate_executable();
        mappings_->verification_generation = local_executable_generation_locked();
    }
}

bool AddressSpace64::requires_verified_execution() const
{
    const auto lock = lock_mappings();
    return verified_execution_required_;
}

bool AddressSpace64::verified_code(
    std::uint64_t address, std::size_t size) const
{
    const auto lock = lock_mappings();
    const auto shared_lock = lock_shared_pages();
    return verified_code_locked(address, size);
}

bool AddressSpace64::verified_code_locked(
    std::uint64_t address, std::size_t size) const
{
    if (!accessible_locked(address, size, MemoryPermission::None))
        return false;
    while (size != 0) {
        const auto count = page_chunk(address, size);
        const auto* page = find_or_fault_page_locked(page_base(address));
        if (!page || !page->backing->verified_code(
                         static_cast<std::uint32_t>(address & page_mask), count))
            return false;
        address += count;
        size -= count;
    }
    return true;
}

bool AddressSpace64::mark_verified_code(std::uint64_t address, std::uint64_t size,
    std::optional<std::uint64_t> image_file_offset)
{
    const auto start = address;
    const auto lock = lock_mappings();
    if (!accessible_locked(address, size, MemoryPermission::None))
        return false;
    const auto shared_lock = lock_shared_pages();
    mappings_->invalidate_write_pte_range(address, address + size);
    while (size != 0) {
        const auto count = page_chunk(address, size);
        auto* page = find_or_fault_page_locked(page_base(address));
        if (!page || page->file_cached || page->shared_writable)
            return false;
        const auto offset = static_cast<std::uint32_t>(address & page_mask);
        page->backing->mark_verified_code(offset,
            offset + static_cast<std::uint32_t>(count));
        address += count;
        size -= count;
    }
    // The Mach-O loader copies authenticated segments into private anonymous
    // pages. Identify the actual verified bytes, excluding padding and BSS.
    if (image_file_offset && start < address && ((start | address) & 3) == 0) {
        const auto region = mappings_->map.region_summary_at(start);
        if (region && region->end >= address && !region->purgable &&
            region->permissions == (MemoryPermission::Read | MemoryPermission::Execute)) {
            std::vector<std::byte> bytes(address - start);
            if (!read_locked(start, bytes, true))
                return false;
            revoke_immutable_code_locked(start, address);
            mappings_->immutable_code_regions.push_back(
                { start, address, *image_file_offset, sha256(bytes) });
            invalidate_executable(ExecutableRange { start, address });
        }
    }
    return true;
}

std::shared_ptr<VmPurgableObject> AddressSpace64::purgable_object_in_range(
    std::uint64_t address, std::uint64_t size) const
{
    if (size == 0 || size > address_limit - address)
        return { };
    const auto lock = lock_mappings();
    const auto first = mappings_->map.region_at_or_after(address);
    if (!first || first->address > address || !first->purgable)
        return { };
    auto end = first->end;
    while (end < address + size) {
        const auto next = mappings_->map.region_at_or_after(end);
        if (!next || next->address != end || next->purgable != first->purgable)
            return { };
        end = next->end;
    }
    return first->purgable;
}

void AddressSpace64::purge_volatile_objects()
{
    const auto lock = lock_mappings();
    mappings_->invalidate_write_pte_all();
    for (auto region = mappings_->map.region_at_or_after(0); region;
        region = mappings_->map.region_at_or_after(region->end)) {
        if (region->purgable)
            region->purgable->purge_if_volatile();
    }
}

AddressSpace64::SharedPages* AddressSpace64::shared_pages_locked(
    std::uint64_t base) const
{
    if (mappings_->shared_mappings.empty())
        return nullptr;
    auto& hit = mappings_->recent_shared;
    if (base >= hit.start && base < hit.end)
        return hit.pages;
    const auto after = mappings_->shared_mappings.upper_bound(base);
    // Private gaps are intervals too. The same unmap/fork invalidations
    // cover both kinds of hit. Never cache page contents or permissions.
    if (after == mappings_->shared_mappings.begin()) {
        hit = { 0, after->first, nullptr };
        return nullptr;
    }
    const auto mapping = std::prev(after);
    if (base >= mapping->second.end) {
        hit = { mapping->second.end, after == mappings_->shared_mappings.end()
                ? user_address_end : after->first, nullptr };
        return nullptr;
    }
    hit = { mapping->first, mapping->second.end, mapping->second.backing.get() };
    return hit.pages;
}

AddressSpace64::PageMap::iterator AddressSpace64::SharedPages::lower_bound(std::uint64_t base)
{
    auto& hit = recent_page(base);
    if (hit.base == base)
        return hit.iterator;
    const auto found = resident.lower_bound(base);
    if (found != resident.end() && found->first == base)
        hit = { base, found };
    return found;
}

std::unique_lock<std::mutex> AddressSpace64::lock_shared_pages() const
{
    return mappings_->fork_mutex ? std::unique_lock { *mappings_->fork_mutex }
                                 : std::unique_lock<std::mutex> { };
}

// Only grow on a miss once the resident set exceeds both ways. Doubling
// splits existing sets, so no two old sets can compete for a new slot.
void AddressSpace64::MappingState::grow_page_cache() const
{
    const auto count = std::bit_ceil(std::min(max_recent_sets, (pages.size() + 1) / 2));
    std::vector<RecentSet> previous;
    try {
        previous.resize(count);
    } catch (const std::bad_alloc&) {
        return; // An optional cache must not turn a resident hit into a fault.
    }
    recent_pages.swap(previous);
    for (const auto& ways : previous) {
        for (const auto& entry : ways) {
            if (entry.base == address_limit)
                continue;
            auto& dest = recent_set(entry.base);
            dest[dest[0].base == address_limit ? 0 : 1] = entry;
        }
    }
}

void AddressSpace64::MappingState::remember_page(RecentPage entry) const
{
    if (recent_pages.size() < max_recent_sets && pages.size() > 2 * recent_pages.size())
        grow_page_cache();
    auto& ways = recent_set(entry.base);
    if (ways[0].base != entry.base)
        ways[1] = ways[0];
    ways[0] = entry;
}

AddressSpace64::PageMap::iterator AddressSpace64::MappingState::local_page_lower_bound(
    std::uint64_t base) const
{
    auto& entry = recent_page(base);
    if (entry.base == base)
        return entry.iterator;
    const auto found = pages.lower_bound(base);
    if (found != pages.end() && found->first == base)
        remember_page({ base, found });
    return found;
}

void AddressSpace64::MappingState::erase_local_pages(
    std::uint64_t start, std::uint64_t end)
{
    const auto first = pages.lower_bound(start);
    const auto last = pages.lower_bound(end);
    // A retained zero page has no resident node.
    invalidate_read_pte_range(start, end);
    if (first != last) {
        invalidate_write_pte_range(start, end);
        unsigned erased = 0;
        auto it = first;
        while (it != last) {
            if (++erased > 1024) {
                std::ranges::fill(recent_pages, RecentSet {});
                pages.erase(it, last);
                break;
            }
            auto& ways = recent_set(it->first);
            if (ways[0].base == it->first)
                ways[0] = std::exchange(ways[1], RecentPage {});
            else if (ways[1].base == it->first)
                ways[1] = {};
            it = pages.erase(it);
        }
    }
}

void AddressSpace64::MappingState::clear_local_pages()
{
    invalidate_read_pte_all();
    invalidate_write_pte_all();
    std::ranges::fill(recent_pages, RecentSet {});
    pages.clear();
}

AddressSpace64::Page* AddressSpace64::find_or_fault_page_locked(
    std::uint64_t base) const
{
    auto* shared = shared_pages_locked(base);
    return find_or_fault_page_locked(
        base, shared ? shared->resident : mappings_->pages);
}

// Keep file I/O, verification and page-in accounting off the resident hit path.
AddressSpace64::Page* AddressSpace64::resolve_uncached_page_locked(
    std::uint64_t base, PageMap& pages, bool* faulted,
    bool* anonymous_hole) const
{
    auto* group = &pages == &mappings_->pages ? nullptr : shared_pages_locked(base);
    if (group) {
        const auto& hit = group->recent_page(base);
        if (hit.base == base)
            return &hit.iterator->second;
    }
    const auto remember = [&](PageMap::iterator it) {
        if (group)
            group->recent_page(base) = { base, it };
        else
            mappings_->remember_page({ base, it });
    };
    // Sequential reads often cross a cold page boundary. An exact cached
    // predecessor gives the lower bound even across holes. Only use a node
    // from this map, under the same lock as erase_local_pages.
    const auto resident = [&] {
        if (!group && base >= page_size) {
            const auto& previous = mappings_->recent_page(base - page_size);
            if (previous.base == base - page_size)
                return std::next(previous.iterator);
        }
        return pages.lower_bound(base);
    }();
    if (resident != pages.end() && resident->first == base) {
        remember(resident);
        return &resident->second;
    }
    const auto mapping = mappings_->file_mapping_at(base);
    if (mapping == mappings_->files.end()) {
        if (anonymous_hole)
            *anonymous_hole = true;
        return nullptr;
    }

    const auto& file = mapping->second.backing;
    const auto offset = mapping->second.file_offset + (base - mapping->first);
    // A shared page beyond the original EOF must stay attached to its vnode.
    // load_page refreshes its extent and truncate/write notifications keep it
    // current, even if the first access preceded file growth.
    const auto available =
        file->end_offset > offset ? file->end_offset - offset : 0;
    if (!available && !mapping->second.shared_vnode)
        return nullptr;
    const auto size = std::min(page_size, available);
    auto backing = file_cache()->load_page(file, offset, static_cast<std::uint32_t>(size),
        mapping->second.shared_vnode);
    const bool page_in = backing->materialize();
    if (const auto& transform = mapping->second.transform) {
        backing = transform->apply(*file_cache(), std::move(backing), offset);
        if (!backing)
            return nullptr;
    }
    if (const auto& verified = mapping->second.verified) {
        const auto first = std::max(offset, verified->start);
        const auto end = std::min(offset + size, verified->end);
        // Views can retain different verified spans of the same immutable
        // file. A partial proof belongs to this view's physical page.
        if (first != offset || end != offset + page_size) {
            backing = std::make_shared<GuestPageBacking>(*backing);
            backing->invalidate_verified_code();
        }
        if (end > first)
            backing->mark_verified_code(static_cast<std::uint32_t>(first - offset),
                static_cast<std::uint32_t>(end - offset));
    }
    const bool shared = mapping->second.shared_vnode || file->shared_anonymous_pages;
    if (shared) {
        const bool executable = mappings_->map.overlaps(
            base, base + page_size, MemoryPermission::Execute);
        if (executable)
            track_shared_execution({ base, base + page_size });
        if (executable || (group && group->executable))
            backing->enable_shared_execution_tracking();
        else
            static_cast<void>(backing->enable_shared_write_tracking());
    }
    const auto entry = pages.emplace_hint(resident, base,
        Page { std::move(backing), !shared, shared });
    mappings_->invalidate_read_pte_range(base, base + page_size);
    remember(entry);
    if (auto* events = TaskVmEvents::current()) {
        events->fault();
        if (page_in)
            events->pagein();
    }
    if (faulted)
        *faulted = true;
    return &entry->second;
}

void AddressSpace64::detach_page(std::uint64_t base, Page& page, bool faulted)
{
    page.backing = std::make_shared<GuestPageBacking>(*page.backing);
    mappings_->invalidate_read_pte_range(base, base + page_size);
    mappings_->invalidate_write_pte_range(base, base + page_size);
    page.file_cached = false;
    if (auto* events = TaskVmEvents::current()) {
        if (!faulted)
            events->fault();
        events->copy_on_write();
    }
}

AddressSpace64::Page* AddressSpace64::allocate_page_locked(
    std::uint64_t base, PageMap& pages)
{
    // Only purgable mappings need the owning object from the region tree.
    const auto& map = mappings_->map;
    const auto summary = map.has_purgable_regions() ? map.region_summary_at(base) : std::nullopt;
    const bool purgable = summary && summary->purgable;
    // The purge tracker retains a weak reference, so keep that reference's
    // control block apart from an anonymous page's resident storage.
    auto backing = purgable ? std::shared_ptr<GuestPageBacking>(new GuestPageBacking(
                                  GuestPageBacking::InitialTracking::SharedWrites))
                            : std::make_shared<GuestPageBacking>();
    if (purgable) {
        map.region_at_or_after(base)->purgable->track_page(backing);
        const bool executable = has_permission(summary->permissions, MemoryPermission::Execute);
        if (executable)
            track_shared_execution({ base, base + page_size });
        const auto* group = shared_pages_locked(base);
        if (executable || (group && group->executable))
            backing->enable_shared_execution_tracking();
    }
    auto [entry, inserted] =
        pages.try_emplace(base, Page { std::move(backing), false, purgable });
    if (&pages == &mappings_->pages)
        mappings_->remember_page({ base, entry });
    else
        shared_pages_locked(base)->recent_page(base) = { base, entry };
    if (inserted) {
        mappings_->invalidate_read_pte_range(base, base + page_size);
        mappings_->invalidate_write_pte_range(base, base + page_size);
        record_vm_fault();
    }
    return &entry->second;
}

std::optional<SharedMemoryIdentity> AddressSpace64::shared_memory_identity(
    std::uint64_t address)
{
    const auto lock = lock_mappings();
    if (!accessible_locked(address, 1, MemoryPermission::None))
        return std::nullopt;
    const auto shared_lock = lock_shared_pages();
    const auto base = page_base(address);
    auto* shared = shared_pages_locked(base);
    auto& pages = shared ? shared->resident : mappings_->pages;
    bool faulted = false;
    auto* page = find_or_fault_page_locked(base, pages, &faulted);
    if (!page) {
        page = allocate_page_locked(base, pages);
    } else if (page->file_cached ||
               (!page->shared_writable && page->backing.use_count() > 1)) {
        // Resolve COW before naming an object, so writes continue to address
        // the same synchronization queue.
        detach_page(base, *page, faulted);
    }
    const auto offset = static_cast<std::uint32_t>(address - base);
    if (const auto file = page->backing->shared_file_identity(offset))
        return file;
    return SharedMemoryIdentity { page->backing, offset };
}

bool AddressSpace64::read_shared_page_locked(const Page& page,
    std::uint32_t offset, std::span<std::byte> data, bool verified)
{
    auto* gate = page.shared_writable ? page.backing->surface_publication_gate() : nullptr;
    const auto surface_access = gate ? std::optional { gate->cpu_access() } : std::nullopt;
    if (surface_access && !*surface_access)
        return false;
    // A purge can promote a weak page reference without taking this
    // map's lock. Even a sole owner needs synchronization outside a slice.
    const auto lock = page.backing->lock_instruction_read();
    if (verified && !page.backing->verified_code(offset, data.size()))
        return false;
    std::memcpy(data.data(), page.backing->bytes.data() + offset, data.size());
    return true;
}

// The mapping lease protects shared_mappings and the local resident tree.
// Only SharedPages::resident and its lookup cache cross fork map boundaries.
// Keep a single lease across mixed reads to preserve their snapshot.
std::unique_lock<std::mutex> AddressSpace64::lock_read_range(
    std::uint64_t address, std::size_t size) const
{
    if (!size || mappings_->shared_mappings.empty() ||
        (page_chunk(address, size) == size && !shared_pages_locked(page_base(address))))
        return {};
    return lock_shared_pages();
}

template <bool ResidentOnly>
bool AddressSpace64::read_locked(
    std::uint64_t address, std::span<std::byte> data, bool verified) const
{
    const bool has_shared = !mappings_->shared_mappings.empty();
    while (!data.empty()) {
        const auto count = page_chunk(address, data.size());
        const auto base = page_base(address);
        auto* shared = has_shared ? shared_pages_locked(base) : nullptr;
        auto& pages = shared ? shared->resident : mappings_->pages;
        const Page* page;
        if constexpr (ResidentOnly) {
            const auto entry = &pages == &mappings_->pages
                ? mappings_->local_page_lower_bound(base)
                : shared->lower_bound(base);
            if (entry == pages.end() || entry->first != base)
                return false;
            page = &entry->second;
        } else {
            page = find_or_fault_page_locked(base, pages);
        }
        if (!read_page_locked(page, static_cast<std::uint32_t>(address & page_mask),
                data.first(count), verified))
            return false;
        data = data.subspan(count);
        address += count;
    }
    return true;
}

template <typename Write>
AddressSpace64::Page* AddressSpace64::mutate_page_locked(std::uint64_t address, std::size_t count,
    PageMap& pages, Page* page, bool faulted, bool lock_backings, Write write)
{
    if (!page) {
        page = allocate_page_locked(page_base(address), pages);
    } else if (page->file_cached ||
               (!page->shared_writable && page->backing.use_count() > 1)) {
        detach_page(page_base(address), *page, faulted);
    }
    auto& backing = *page->backing;
    const auto lock = backing.lock_instruction_write(
        page->shared_writable && lock_backings);
    const GuestSurfaceWriteTracker::Write surface_write {
        page->shared_writable && lock_backings ? backing.surface_tracker() : nullptr };
    const auto offset = static_cast<std::uint32_t>(address & page_mask);
    if (!mappings_->immutable_code_regions.empty())
        revoke_immutable_code_locked(page_base(address), page_base(address) + page_size);
    backing.invalidate_verified_code();
    write(backing.bytes.data() + offset);
    if (page->shared_writable) {
        backing.invalidate_reservation_identity(offset, count);
        backing.mark_shared_write();
    }
    return page;
}

AddressSpace64::Page* AddressSpace64::write_page_locked(std::uint64_t address,
    std::span<const std::byte> data, PageMap& pages, Page* page,
    bool faulted, bool lock_backings)
{
    auto* gate = page && page->shared_writable && lock_backings
        ? page->backing->surface_publication_gate() : nullptr;
    const auto surface_access = gate ? std::optional { gate->cpu_access() } : std::nullopt;
    if (surface_access && !*surface_access)
        return nullptr;
    return mutate_page_locked(address, data.size(), pages, page, faulted, lock_backings,
        [&](auto* out) { std::memcpy(out, data.data(), data.size()); });
}

template <typename Fill>
bool AddressSpace64::bulk_write_user(std::uint64_t dst, std::size_t size,
    std::optional<std::uint64_t> src, BulkFrame* frame, Fill fill)
{
    const auto lock = lock_mappings();
    const auto shared_lock = lock_shared_pages();
    if (frame) {
        const auto sp = frame->sp;
        if (sp > user_address_end - frame->bytes.size() || dst > user_address_end ||
            size > user_address_end - dst ||
            (dst < sp + frame->bytes.size() && sp < dst + size))
            return false;
        if (!accessible_locked(sp, frame->bytes.size(), MemoryPermission::Read)) {
            record_vm_fault();
            return false;
        }
        if (!read_locked(sp, frame->bytes))
            return false;
    }
    if (dst > user_address_end || size > user_address_end - dst)
        return false;
    if (size) {
        const auto summary = mappings_->map.region_summary_at(dst);
        if (!summary || !has_permission(summary->permissions, MemoryPermission::Write) ||
            has_permission(summary->permissions, MemoryPermission::Execute))
            return false;
        const auto end = dst + size;
        if (end > summary->end &&
            (!mappings_->map.accessible(summary->end, end, MemoryPermission::Write) ||
                mappings_->map.overlaps(summary->end, end, MemoryPermission::Execute)))
            return false;
    }
    if (src && (*src > user_address_end || size > user_address_end - *src ||
            !accessible_locked(*src, size, MemoryPermission::Read)))
        return false;

    // Keep every gate pinned until the last write. A failed drain on a later
    // page must leave the entire destination available for guest retry.
    SurfaceCpuAccessSet pins;
    struct Resolved {
        Page* page;
        PageMap* pages;
        bool executable;
    };
    const bool has_shared = !mappings_->shared_mappings.empty();
    const auto resolve = [&](std::uint64_t base, bool reading, Resolved& result) {
        auto* shared = has_shared ? shared_pages_locked(base) : nullptr;
        auto& pages = shared ? shared->resident : mappings_->pages;
        auto* page = find_or_fault_page_locked(base, pages);
        result = { page, &pages, shared && shared->executable };
        return !page || (reading && !page->shared_writable) ||
            pins.acquire(page->backing->surface_publication_gate());
    };
    if (!size)
        return true;
    const bool overlap = src && dst < *src + size && *src < dst + size;
    bool shared_code_written = false;
    std::array<std::byte, page_size> staging;
    const auto write_chunk = [&](Resolved& target, const Page* source,
                                 const std::byte* input, std::size_t done, std::size_t count) {
        const auto source_bytes = [&] {
            return source->backing->bytes.data() + ((*src + done) & page_mask);
        };
        // Never nest locks on two external (possibly aliased) pages.
        if (source && source->may_have_external_writers()) {
            const auto read = source->backing->lock_instruction_read();
            std::memcpy(staging.data(), source_bytes(), count);
            input = staging.data();
        }
        // A source boundary can split a single destination page into two writes.
        if (!target.page)
            target.page = allocate_page_locked(page_base(dst + done), *target.pages);
        mutate_page_locked(dst + done, count, *target.pages, target.page, false, true,
            [&](auto* out) {
                // A same-page copy may have just detached the source backing.
                if (input || source)
                    std::memcpy(out, input ? input : source_bytes(), count);
                else
                    fill(out, done, count);
            });
        shared_code_written |= target.executable;
    };
    if (!overlap && page_chunk(dst, size) == size && (!src || page_chunk(*src, size) == size)) {
        Resolved target, source {};
        if (!resolve(page_base(dst), false, target) ||
            (src && !resolve(page_base(*src), true, source)))
            return false;
        write_chunk(target, source.page, nullptr, 0, size);
    } else {
        const auto pages_for = [size](std::uint64_t start) {
            return (page_base(start + size - 1) - page_base(start)) / page_size + 1;
        };
        const auto targets = pages_for(dst);
        const auto total = targets + (src ? pages_for(*src) : 0);
        std::array<Resolved, 16> local;
        std::vector<Resolved> overflow;
        if (total > local.size())
            overflow.resize(total);
        auto* entries = overflow.empty() ? local.data() : overflow.data();
        for (std::size_t i = 0; i < targets; ++i)
            if (!resolve(page_base(dst) + i * page_size, false, entries[i]))
                return false;
        auto* sources = entries + targets;
        for (std::size_t i = 0; i < total - targets; ++i)
            if (!resolve(page_base(*src) + i * page_size, true, sources[i]))
                return false;
        if (src == dst)
            return true;
        thread_local std::vector<std::byte> scratch;
        if (overlap) {
            scratch.resize(size);
            for (std::size_t done = 0, i = 0; done < size; ++i) {
                const auto count = page_chunk(*src + done, size - done);
                if (!read_page_locked(sources[i].page, (*src + done) & page_mask,
                        std::span { scratch }.subspan(done, count)))
                    return false;
                done += count;
            }
        }
        for (std::size_t done = 0; done < size;) {
            auto count = page_chunk(dst + done, size - done);
            const Page* source = nullptr;
            if (src && !overlap) {
                count = page_chunk(*src + done, count);
                source = sources[((*src & page_mask) + done) / page_size].page;
            }
            auto& target = entries[((dst & page_mask) + done) / page_size];
            write_chunk(target, source, overlap ? scratch.data() + done : nullptr, done, count);
            done += count;
        }
    }
    finish_write_locked(dst, dst + size, shared_code_written);
    return true;
}

bool AddressSpace64::bulk_memmove_user(std::uint64_t dst, std::uint64_t src, std::size_t size,
    BulkFrame* frame)
{
    // Missing anonymous source pages read as zero.
    return bulk_write_user(dst, size, src, frame,
        [](auto* out, auto, auto count) { std::memset(out, 0, count); });
}

bool AddressSpace64::bulk_memset_user(std::uint64_t dst, std::uint8_t value, std::size_t size,
    BulkFrame* frame)
{
    return bulk_write_user(dst, size, std::nullopt, frame,
        [value](auto* out, auto, auto count) { std::memset(out, value, count); });
}

bool AddressSpace64::bulk_memset_pattern16_user(std::uint64_t dst,
    std::uint64_t lo, std::uint64_t hi, std::size_t size,
    BulkFrame* frame)
{
    std::array<std::byte, 256 + 16> tile;
    for (unsigned i = 0; i < 16; ++i)
        tile[i] = std::byte((i < 8 ? lo : hi) >> (8 * (i % 8)));
    for (unsigned i = 16; i < tile.size(); i += 16)
        std::memcpy(tile.data() + i, tile.data(), 16);
    return bulk_write_user(dst, size, std::nullopt, frame, [&](auto* out, auto done, auto count) {
        const auto* pattern = tile.data() + (done & 15);
        while (count) {
            const auto chunk = std::min<std::size_t>(count, 256);
            std::memcpy(out, pattern, chunk);
            out += chunk;
            count -= chunk;
        }
    });
}

void AddressSpace64::finish_write_locked(
    std::uint64_t start, std::uint64_t end, bool shared_code_written)
{
    if (shared_code_written)
        shared_executable_generation_.fetch_add(1, std::memory_order_release);
    if (mappings_->map.overlaps(start, end, MemoryPermission::Execute)) {
        // A code write also revokes verification for the entire backing page.
        const auto page_end = round_up(end, page_size);
        if (page_end)
            invalidate_executable(ExecutableRange { page_base(start), *page_end });
        else
            invalidate_executable();
    }
}

bool AddressSpace64::write_locked(
    std::uint64_t address, std::span<const std::byte> data, bool lock_backings)
{
    const auto start = address;
    bool shared_code_written = false;
    while (!data.empty()) {
        const auto count = page_chunk(address, data.size());
        const auto base = page_base(address);
        auto* shared = shared_pages_locked(base);
        auto& pages = shared ? shared->resident : mappings_->pages;
        bool faulted = false;
        auto* page = find_or_fault_page_locked(base, pages, &faulted);
        if (!write_page_locked(address, data.first(count), pages, page, faulted, lock_backings)) {
            finish_write_locked(start, address, shared_code_written);
            return false;
        }
        shared_code_written |= shared && shared->executable;
        data = data.subspan(count);
        address += count;
    }
    finish_write_locked(start, address, shared_code_written);
    return true;
}

bool AddressSpace64::write_checked(std::uint64_t address,
    std::span<const std::byte> data, MemoryPermission access)
{
    const auto lock = lock_mappings();
    return write_checked_locked(address, data, access);
}

bool AddressSpace64::write_checked_locked(std::uint64_t address,
    std::span<const std::byte> data, MemoryPermission access)
{
    // A single page has one protection summary. Reuse it for the code
    // write check, but still resolve COW, surface gates and shared aliases.
    if (!data.empty() && data.size() <= page_size - (address & page_mask)) {
        const auto region = mappings_->map.region_summary_at(address);
        if (!region || region->end - address < data.size() ||
            !has_permission(region->permissions, access)) {
            record_vm_fault();
            return false;
        }
        const auto base = page_base(address);
        auto* shared = shared_pages_locked(base);
        const auto shared_lock = shared ? lock_shared_pages() : std::unique_lock<std::mutex> {};
        auto& pages = shared ? shared->resident : mappings_->pages;
        bool faulted = false;
        auto* page = find_or_fault_page_locked(base, pages, &faulted);
        if (!write_page_locked(address, data, pages, page, faulted, true))
            return false;
        if ((shared && shared->executable) ||
            has_permission(region->permissions, MemoryPermission::Execute))
            finish_write_locked(address, address + data.size(), shared && shared->executable);
        return true;
    }
    if (!accessible_locked(address, data.size(), access)) {
        record_vm_fault();
        return false;
    }
    const auto shared_lock = lock_shared_pages();
    return write_locked(address, data);
}

bool AddressSpace64::copy_in(
    std::uint64_t address, std::span<const std::byte> data)
{
    const TaskVmEvents::Scope loader { nullptr };
    return write_checked(address, data, MemoryPermission::None);
}

bool AddressSpace64::copy_out(std::uint64_t address, std::span<std::byte> data,
    MemoryPermission access) const
{
    const auto lock = lock_mappings();
    return copy_out_locked(address, data, access);
}

bool AddressSpace64::copy_out_locked(std::uint64_t address,
    std::span<std::byte> data, MemoryPermission access) const
{
    if (!accessible_locked(address, data.size(), access)) {
        record_vm_fault();
        return false;
    }
    const bool verified = verified_execution_required_ &&
        has_permission(access, MemoryPermission::Execute);
    if (!data.empty() && data.size() <= page_size - (address & page_mask)) {
        const auto base = page_base(address);
        auto* shared = shared_pages_locked(base);
        const auto shared_lock = shared ? lock_shared_pages() : std::unique_lock<std::mutex> {};
        const auto* page = find_or_fault_page_locked(base, shared ? shared->resident : mappings_->pages);
        return read_page_locked(page, static_cast<std::uint32_t>(address & page_mask), data, verified);
    }
    const auto shared_lock = lock_read_range(address, data.size());
    return read_locked(address, data, verified);
}

bool AddressSpace64::copy_resident(
    std::uint64_t address, std::span<std::byte> data) const
{
    const auto lock = lock_mappings();
    if (!accessible_locked(address, data.size(), MemoryPermission::Read))
        return false;
    const auto shared_lock = lock_read_range(address, data.size());
    return read_locked<true>(address, data);
}

bool AddressSpace64::copy_to_user(std::uint64_t address,
    std::span<const std::byte> data, std::size_t* transferred)
{
    const auto lock = lock_mappings();
    const auto shared_lock = lock_shared_pages();
    if (transferred)
        *transferred = 0;
    while (!data.empty()) {
        const auto count = page_chunk(address, data.size());
        if (!accessible_locked(address, count, MemoryPermission::Write)) {
            record_vm_fault();
            return false;
        }
        if (!write_locked(address, data.first(count)))
            return false;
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
    const auto lock = lock_mappings();
    const auto shared_lock = lock_shared_pages();
    std::string result;
    while (result.size() < maximum_size) {
        const auto count = page_chunk(address, maximum_size - result.size());
        if (!accessible_locked(address, count, MemoryPermission::Read)) {
            record_vm_fault();
            return std::nullopt;
        }
        const auto* page = find_or_fault_page_locked(page_base(address));
        if (!page)
            return result;
        auto* gate = page->shared_writable ? page->backing->surface_publication_gate() : nullptr;
        const auto surface_access = gate ? std::optional { gate->cpu_access() } : std::nullopt;
        if (surface_access && !*surface_access)
            return std::nullopt;
        const auto backing_lock = page->may_have_external_writers()
                                      ? page->backing->lock_instruction_read()
                                      : std::shared_lock<std::shared_mutex> { };
        const auto* start = page->backing->bytes.data() + (address & page_mask);
        const auto* zero = static_cast<const std::byte*>(std::memchr(start, 0, count));
        result.append(reinterpret_cast<const char*>(start),
            zero ? static_cast<std::size_t>(zero - start) : count);
        if (zero)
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
    const auto lock = lock_mappings();
    return compare_exchange_locked(address, expected, desired);
}

bool AddressSpace64::compare_exchange_locked(std::uint64_t address,
    std::span<const std::byte> expected, std::span<const std::byte> desired)
{
    if (expected.empty() || expected.size() != desired.size())
        return false;
    if (!accessible_locked(address, expected.size(), MemoryPermission::Write)) {
        record_vm_fault();
        return false;
    }
    const auto shared_lock = lock_shared_pages();

    const auto matches = [](const Page* page, std::uint64_t start,
                             std::span<const std::byte> bytes) {
        if (page)
            return std::equal(bytes.begin(), bytes.end(),
                page->backing->bytes.data() + (start & page_mask));
        return std::ranges::all_of(bytes,
            [](std::byte byte) { return byte == std::byte { }; });
    };

    if (page_chunk(address, expected.size()) == expected.size()) {
        const auto base = page_base(address);
        auto* shared = shared_pages_locked(base);
        auto& pages = shared ? shared->resident : mappings_->pages;
        auto* page = find_or_fault_page_locked(base, pages);
        // Keep an externally writable backing alive even if the write detaches it.
        const auto alias = page && page->may_have_external_writers()
                               ? page->backing
                               : nullptr;
        SurfaceCpuAccessSet surface_access;
        if (alias && !surface_access.acquire(alias->surface_publication_gate()))
            return false;
        const auto backing_lock = alias ? alias->lock_instruction_write()
                                        : std::unique_lock<std::shared_mutex> { };
        if (!matches(page, address, expected))
            return false;
        const GuestSurfaceWriteTracker::Write surface_write {
            alias ? alias->surface_tracker() : nullptr };
        // Any file fault occurred during comparison. Account for COW as a write fault.
        if (!write_page_locked(address, desired, pages, page, /*faulted=*/false,
                /*lock_backings=*/false))
            return false;
        finish_write_locked(address, address + desired.size(), shared && shared->executable);
        return true;
    }

    // Independent mappings may share physical storage at different virtual
    // addresses. Acquire each distinct alias's physical lock in pointer order
    // and hold it across comparison and publication.
    // A checked write can detach a file-backed page while its old backing is
    // still locked. Retain the backing through lock release.
    std::vector<std::shared_ptr<GuestPageBacking>> aliases;
    for (auto base = page_base(address); base < address + expected.size();
        base += page_size) {
        const auto* page = find_or_fault_page_locked(base);
        if (page && page->may_have_external_writers())
            aliases.push_back(page->backing);
    }
    std::ranges::sort(aliases);
    aliases.erase(std::ranges::unique(aliases).begin(), aliases.end());
    SurfaceCpuAccessSet surface_access;
    for (const auto& backing : aliases) {
        if (!surface_access.acquire(backing->surface_publication_gate()))
            return false;
    }
    std::vector<std::unique_lock<std::shared_mutex>> backing_locks;
    backing_locks.reserve(aliases.size());
    for (const auto& backing : aliases)
        backing_locks.push_back(backing->lock_instruction_write());

    const auto start = address;
    while (!expected.empty()) {
        const auto count = page_chunk(address, expected.size());
        const auto* page = find_or_fault_page_locked(page_base(address));
        if (!matches(page, address, expected.first(count)))
            return false;
        expected = expected.subspan(count);
        address += count;
    }
    // Keep every tracked surface touched by the exchange active until all
    // writes complete, matching the backing locks held across the exchange.
    std::vector<GuestSurfaceWriteTracker::Write> surface_writes;
    for (const auto& backing : aliases) {
        if (auto* tracker = backing->surface_tracker())
            surface_writes.emplace_back(tracker);
    }
    return write_locked(start, desired, false);
}

bool AddressSpace64::overlaps_shared_file(std::uint64_t start, std::uint64_t end) const
{
    auto file = mappings_->files.upper_bound(start);
    if (file != mappings_->files.begin())
        --file;
    for (; file != mappings_->files.end() && file->first < end; ++file) {
        const auto& mapping = file->second;
        if (mapping.end > start &&
            (mapping.shared_vnode || mapping.backing->shared_anonymous_pages))
            return true;
    }
    return false;
}

std::uint64_t AddressSpace64::shared_code_epoch() noexcept
{
    return shared_executable_generation_.load(std::memory_order_acquire) +
           GuestPageBacking::shared_execution_generation();
}

void AddressSpace64::track_shared_execution(ExecutableRange range) const noexcept
{
    if (!mappings_->shared_code_count) {
        // Begin observing before exposing a writable alias. The mapping
        // lock excludes code fetches until the transition is complete.
        mappings_->shared_code_epoch = shared_code_epoch();
        invalidate_executable(range);
    }
    mappings_->include_shared_code(range);
}

void AddressSpace64::MappingState::include_shared_code(ExecutableRange range) noexcept
{
    auto& count = shared_code_count;
    auto& ranges = shared_code;
    if (count > ranges.size())
        return;
    for (std::size_t i = 0; i < count;) {
        const auto prior = ranges[i];
        if (prior.end < range.start || range.end < prior.start) {
            ++i;
            continue;
        }
        if (prior.start <= range.start && prior.end >= range.end)
            return;
        range.start = std::min(range.start, prior.start);
        range.end = std::max(range.end, prior.end);
        ranges[i] = ranges[--count];
    }
    if (count < ranges.size())
        ranges[count] = range;
    ++count;
}

void AddressSpace64::rebuild_shared_execution() const noexcept
{
    // Removal already invalidated the old virtual addresses. Reconstruct
    // only on a physical epoch change, without advancing the observed epoch
    // while examining the map. Fork intervals cover even nonresident pages.
    auto& state = *mappings_;
    state.shared_code_dirty = false;
    state.shared_code_count = 0;
    for (auto region = state.map.region_at_or_after(0);
         region && state.shared_code_count <= state.shared_code.size();
         region = state.map.region_at_or_after(region->end)) {
        if (!has_permission(region->permissions, MemoryPermission::Execute))
            continue;
        const auto start = region->address, end = region->end;
        const auto next = state.shared_mappings.lower_bound(end);
        if (region->purgable || overlaps_shared_file(start, end) ||
            (next != state.shared_mappings.begin() && std::prev(next)->second.end > start)) {
            state.include_shared_code({ start, end });
            continue;
        }
        for (auto page = state.pages.lower_bound(start);
             page != state.pages.end() && page->first < end; ++page) {
            if (page->second.shared_writable)
                state.include_shared_code({ page->first, page->first + page_size });
        }
    }
}

void AddressSpace64::invalidate_executable(
    std::optional<ExecutableRange> range) const noexcept
{
    const auto next = next_executable_generation();
    if (range) {
        const auto previous = local_executable_generation_locked();
        auto& open = mappings_->open_code_changes;
        const auto recent = [&](std::size_t offset) -> ExecutableChange& {
            return mappings_->executable_changes[
                (mappings_->change_head + code_change_capacity - 1 - offset) % code_change_capacity];
        };
        if (open && (recent(0).image_generation != image_generation_ ||
                        recent(0).current_generation != previous))
            open = 0;
        // Relocations can alternate among many nonadjacent pages. Within an
        // unobserved suffix the ranges are a set, but the generation chain
        // must still end at the newest write. Never extend across a CPU
        // observation, an image replacement or a full invalidation.
        bool merged = false;
        for (std::size_t i = 0; i < open; ++i) {
            auto& candidate = recent(i).range;
            if (range->start > candidate.end || candidate.start > range->end)
                continue;
            candidate.start = std::min(candidate.start, range->start);
            candidate.end = std::max(candidate.end, range->end);
            recent(0).current_generation = next;
            merged = true;
            break;
        }
        if (!merged) {
            mappings_->executable_changes[mappings_->change_head] = ExecutableChange {
                *range, previous, next, image_generation_
            };
            mappings_->change_head = (mappings_->change_head + 1) % code_change_capacity;
            if (mappings_->change_count < code_change_capacity)
                ++mappings_->change_count;
            open = std::min(open + 1, code_change_capacity);
        }
    } else {
        mappings_->open_code_changes = 0;
        mappings_->change_count = 0;
    }
    mappings_->executable_generation.store(next, std::memory_order_release);
}

std::uint64_t AddressSpace64::next_executable_generation(std::uint64_t floor) noexcept
{
    if (floor) {
        auto value = executable_generation_source_.load(std::memory_order_relaxed);
        while (value < floor && !executable_generation_source_.compare_exchange_weak(
                   value, floor, std::memory_order_relaxed)) {
        }
    }
    return executable_generation_source_.fetch_add(
               1, std::memory_order_relaxed) +
           1U;
}

std::uint64_t AddressSpace64::executable_generation() const noexcept
{
    const auto lock = lock_mappings();
    return executable_generation_locked();
}

std::uint64_t AddressSpace64::local_executable_generation_locked() const noexcept
{
    return std::max(image_generation_,
        mappings_->executable_generation.load(std::memory_order_acquire));
}

std::uint64_t AddressSpace64::executable_generation_locked() const noexcept
{
    // Turn each observed physical write epoch into local journal entries.
    // vfork facades share both the epoch and the journal under the same lock.
    // Any concurrent write after the acquire is observed on the next check.
    if (mappings_->shared_code_count) {
        const auto epoch = shared_code_epoch();
        if (epoch != mappings_->shared_code_epoch) {
            if (mappings_->shared_code_dirty)
                rebuild_shared_execution();
            const auto count = mappings_->shared_code_count;
            mappings_->shared_code_epoch = epoch;
            if (count > mappings_->shared_code.size()) {
                invalidate_executable();
                mappings_->shared_coverage_generation = local_executable_generation_locked();
            } else if (count) {
                for (std::size_t i = 0; i < count; ++i)
                    invalidate_executable(mappings_->shared_code[i]);
                if (arm64_perf_events)
                    ++arm64_perf_events->shared_code_syncs;
            }
        }
    }
    return local_executable_generation_locked();
}

std::optional<AddressSpace64::ExecutableRanges>
AddressSpace64::executable_ranges_since_locked(
    std::uint64_t previous, std::uint64_t current) const noexcept
{
    if (previous < image_generation_ || previous < mappings_->verification_generation ||
        previous < mappings_->shared_coverage_generation) {
        if (arm64_perf_events) {
            if (previous < image_generation_)
                ++arm64_perf_events->image_clears;
            else if (previous < mappings_->verification_generation)
                ++arm64_perf_events->verification_clears;
            else
                ++arm64_perf_events->shared_coverage_clears;
        }
        return std::nullopt;
    }
    ExecutableRanges result {};
    // Most queries need just the newest entry, even after the ring wraps.
    auto cursor = current;
    auto index = mappings_->change_head;
    for (auto remaining = mappings_->change_count; remaining; --remaining) {
        index = (index + code_change_capacity - 1) % code_change_capacity;
        const auto& change = mappings_->executable_changes[index];
        // Local generations can skip global sequence numbers. A gap between
        // recorded endpoints, however, means we missed a shared or full change.
        if (change.image_generation != image_generation_ ||
            change.current_generation != cursor || change.previous_generation < previous)
            return std::nullopt;
        result.ranges[result.count++] = change.range;
        cursor = change.previous_generation;
        if (cursor == previous) {
            // A slower vfork peer may cross several sealed suffixes. Invalidate
            // their union once, preserving gaps between disjoint code regions.
            if (result.count > 1) {
                auto ranges = std::span { result.ranges }.first(result.count);
                std::ranges::sort(ranges, {}, &ExecutableRange::start);
                result.count = 1;
                for (const auto range : ranges.subspan(1)) {
                    auto& tail = result.ranges[result.count - 1];
                    if (range.start <= tail.end)
                        tail.end = std::max(tail.end, range.end);
                    else
                        result.ranges[result.count++] = range;
                }
            }
            return result;
        }
    }
    // Only an intact chain exhausted at capacity proves eviction. Shared
    // writes, verification changes and image swaps can also require a clear.
    if (arm64_perf_events && mappings_->change_count == code_change_capacity)
        ++arm64_perf_events->journal_overflows;
    return std::nullopt;
}

} // namespace ilemu
