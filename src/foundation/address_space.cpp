// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage guest address mappings, permissions, memory access and
// executable backing identities.

#include "foundation/address_space.hpp"
#include "foundation/native_cold_pages.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "foundation/native_host_load_guard.hpp"
#include "execution/native_memory.hpp"
#include "foundation/file_page_transform.hpp"
#include "foundation/shared_file_writeback.hpp"
#include "foundation/shared_page_group.hpp"
#include "foundation/vm_purgable.hpp"

#include <algorithm>
#include <bit>
#include <boost/container/small_vector.hpp>
#include <boost/container_hash/hash.hpp>
#include <cstring>
#include <iterator>
#include <limits>
#include <mutex>
#include <new>
#include <set>
#include <type_traits>
#include <utility>

#include <mcl/hash/xmrx.hpp>

#include <sys/mman.h>

#include "foundation/performance.hpp"
#include "jit_backend_capabilities.hpp"
#include "executable_identity_cache.hpp"

namespace ilemu {

std::size_t AddressSpace::PageAddressHash::operator()(
    std::uint32_t address) const noexcept
{
    // Aligned virtual ranges can form long probe chains even with prime
    // bucket counts. Mix their address bits before indexing the write pages.
    std::size_t hash = 0;
    boost::hash_combine(hash, address);
    return hash;
}

namespace {

    // Most partial trims leave an adjacent page mapped. Only compare the
    // whole chunk when the cleared interval could have been its last run.
    template <std::size_t N>
    bool empty_after_clear(const std::array<std::uint8_t, N>& chunk,
        std::size_t begin, std::size_t count)
    {
        static constexpr std::array<std::uint8_t, N> zero {};
        return (!begin || !chunk[begin - 1]) &&
            (begin + count == N || !chunk[begin + count]) && chunk == zero;
    }

    // Keep small working sets warm across exec. Release old peak capacities
    // without reallocating or moving any live JIT table.
    template <class Container>
    void trim_empty_storage(Container& items)
    {
        if constexpr (requires { items.bucket_count(); }) {
            if (items.bucket_count() <= 256)
                return;
        } else if (items.capacity() <= 64) {
            return;
        }
        Container empty;
        items.swap(empty);
    }

    std::atomic<std::uint64_t> write_batch_calls { };
    std::atomic<std::uint64_t> write_batch_operations { };
    std::atomic<std::uint64_t> write_batch_failures { };
    std::atomic<std::uint64_t> write_touched_pages { };
    std::atomic<std::uint64_t> write_copy_on_write_detaches { };

    // Keep the original mutex alive across COW replacement. Checked alias
    // writes must not slip between validation, comparison and the snapshot.
    struct AtomicPageLock {
        std::shared_ptr<GuestPageBacking> original;
        std::unique_lock<std::shared_mutex> instruction_write;
        std::shared_lock<std::shared_mutex> backing_read;

        explicit AtomicPageLock(const auto& page)
        {
            // Only a physical lock has to survive a detach. Private/COW
            // snapshots without external writers use the mapping gate.
            if (!page.backing || !page.externally_mutable_backing())
                return;
            original = page.backing;
            instruction_write = original->lock_instruction_write(page.shared_writable);
            backing_read = original->lock_instruction_read(!instruction_write.owns_lock());
        }
    };

    template <typename T>
    T load_little(const std::byte* bytes) noexcept
    {
        T value = 0;
        if constexpr (std::endian::native == std::endian::little) {
            std::memcpy(&value, bytes, sizeof(T));
        } else {
            for (std::size_t i = 0; i < sizeof(T); ++i)
                value |= static_cast<T>(std::to_integer<T>(bytes[i]) << (i * 8U));
        }
        return value;
    }

    template <typename T>
    void store_little(std::byte* bytes, T value) noexcept
    {
        if constexpr (std::endian::native == std::endian::little) {
            std::memcpy(bytes, &value, sizeof(T));
        } else {
            for (std::size_t i = 0; i < sizeof(T); ++i)
                bytes[i] = static_cast<std::byte>(value >> (i * 8U));
        }
    }

    std::shared_ptr<GuestPageBacking> copy_page_backing(const auto& page, bool backing_locked = false)
    {
        const auto lock = page.backing->lock_instruction_read(
            !backing_locked && page.externally_mutable_backing());
        auto copy = std::make_shared<GuestPageBacking>(*page.backing);
        // Replacing foreign native storage must keep an existing alias in
        // the bucket already charged to the VM's read and write masks.
        if (page.writable_alias() && page.backing->native_slot())
            copy->shared_group_id.store(page.backing->shared_group_id.load(
                std::memory_order_relaxed), std::memory_order_relaxed);
        return copy;
    }

    constexpr std::uint32_t page_base(std::uint32_t address)
    {
        return address & ~(AddressSpace::page_size - 1U);
    }

    constexpr std::uint32_t exclusive_granule_mask = ~std::uint32_t { 63U };
    constexpr std::uint64_t backing_reservation_tag = std::uint64_t { 1 }
                                                      << 63U;
    constexpr std::uint64_t maximum_backing_reservation_identity =
        (std::uint64_t { 1 } << 52U) - 1U;

    constexpr std::uint8_t permission_bits(MemoryPermission permissions)
    {
        return static_cast<std::uint8_t>(permissions);
    }

    void copy_backed_bytes(const auto& page, std::uint32_t offset, std::span<std::byte> bytes)
    {
        const auto lock = page.backing->lock_instruction_read(page.externally_mutable_backing());
        std::copy_n(page.backing->bytes().begin() + offset, bytes.size(), bytes.begin());
    }

    bool range_overflows(std::uint32_t address, std::size_t size)
    {
        if (size == 0) {
            return false;
        }
        return size - 1 > std::numeric_limits<std::uint32_t>::max() - address;
    }

    std::uint64_t page_range_end(std::uint32_t address, std::size_t size)
    {
        return static_cast<std::uint64_t>(
                   page_base(address + static_cast<std::uint32_t>(size - 1U))) +
               AddressSpace::page_size;
    }

    [[nodiscard]] std::uint64_t reservation_granule_mask(
        std::uint32_t address, std::size_t size, std::uint32_t page)
    {
        const auto begin = std::max<std::uint64_t>(address, page) - page;
        const auto end =
            std::min<std::uint64_t>(static_cast<std::uint64_t>(address) + size,
                static_cast<std::uint64_t>(page) + AddressSpace::page_size) -
            page;
        const auto first = begin / guest_exclusive_granule_size;
        const auto last = (end - 1U) / guest_exclusive_granule_size;
        return (~std::uint64_t { 0 } << first) &
               (~std::uint64_t { 0 } >> (63U - last));
    }

    [[nodiscard]] std::uint8_t* jit_page_pointer(
        const std::byte* bytes, std::uint32_t guest_page) noexcept
    {
        const auto host_page = reinterpret_cast<std::uintptr_t>(bytes);
        if constexpr (sizeof(std::uintptr_t) >= sizeof(std::uint64_t)) {
            // Dynarmic's absolute-offset page-table mode adds the full Guest
            // address to this entry. Keep the arithmetic in uintptr_t so the
            // deliberately-before-object pointer is never formed by C++ pointer
            // arithmetic; the generated access always lands inside bytes.
            return reinterpret_cast<std::uint8_t*>(host_page - guest_page);
        } else {
            static_cast<void>(guest_page);
            return reinterpret_cast<std::uint8_t*>(host_page);
        }
    }

    [[nodiscard]] std::uint64_t backing_reservation_key(
        const GuestPageBacking& backing, std::uint32_t address) noexcept
    {
        const auto identity = backing.reservation_identity(
            address & (AddressSpace::page_size - 1U));
        if (identity == 0 || identity > maximum_backing_reservation_identity) {
            return static_cast<std::uint64_t>(address & exclusive_granule_mask);
        }
        const auto page_offset = static_cast<std::uint64_t>(
            address & (AddressSpace::page_size - 1U) & exclusive_granule_mask);
        return backing_reservation_tag | (identity << 12U) | page_offset;
    }

    void append_u64(std::vector<std::byte>& bytes, std::uint64_t value)
    {
        for (std::size_t index = 0; index < sizeof(value); ++index) {
            bytes.push_back(static_cast<std::byte>(value >> (index * 8U)));
        }
    }

    void append_identity(
        std::vector<std::byte>& bytes, const ContentIdentity& identity)
    {
        bytes.insert(
            bytes.end(), identity.digest.begin(), identity.digest.end());
    }

} // namespace

std::size_t AddressSpace::BackingPointerHash::operator()(
    const GuestPageBacking* backing) const noexcept
{
    return mcl::hash::xmrx(reinterpret_cast<std::uintptr_t>(backing));
}

AddressSpace::AddressSpace()
    : AddressSpace(std::make_shared<SharedPageMap>(), std::make_shared<FilePageCache>())
{
}

AddressSpace::AddressSpace(std::shared_ptr<SharedPageMap> pages, std::shared_ptr<FilePageCache> cache)
    : pages_ { std::move(pages) }
    , observed_shared_write_tracking_epoch_ {
        GuestPageBacking::shared_write_tracking_epoch()
    }
    , file_page_cache_ { std::move(cache) }
{
}

void AddressSpace::retire_native_session(std::unique_ptr<execution::NativeMemorySession> session)
{
    if (session) {
        session->detached();
        if (auto pool = session->pool.lock())
            pool->recycle(std::move(session));
    }
}

AddressSpace::~AddressSpace()
{
    auto lock = write_lock();
    auto session = std::move(native_memory_session_);
    set_runner_state_locked(NativeRunnerState::Unattached);
    invalidate_mapping_leases_locked(0, std::uint64_t { 1 } << 32U);
    flush_shared_file_pages_locked(0,
        static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) +
            1U);
    if (lock.owns_lock())
        lock.unlock();
    retire_native_session(std::move(session));
}

void AddressSpace::set_task_vm_events(std::shared_ptr<TaskVmEvents> events)
{
    auto lock = write_lock();
    task_vm_events_ = std::move(events);
    clear_jit_page_table_locked();
    // A fresh clone has no JIT tables yet. Creation populates them later.
    if (!jit_read_page_table_ && !jit_write_page_table_ &&
        !jit_instruction_page_table_ && exclusive_write_tracked_pages_.empty())
        return;
    refresh_resident_jit_pages_locked(0, std::uint64_t { 1 } << 32U);
}

void AddressSpace::set_vm_translation_locked(
    std::size_t index, std::uint8_t permissions)
{
    auto& chunk = vm_translations_[index / page_permission_chunk_size];
    if (!chunk && permissions)
        chunk = std::make_unique<PagePermissionChunk>();
    if (chunk) {
        const auto offset = index % page_permission_chunk_size;
        (*chunk)[offset] = permissions;
        if (!permissions && empty_after_clear(*chunk, offset, 1))
            chunk.reset();
    }
    note_native_page_change_locked(static_cast<std::uint32_t>(index * page_size));
}

void AddressSpace::trim_vm_translations_locked(std::uint32_t address,
    std::uint64_t end, std::uint8_t permissions)
{
    for (auto index = static_cast<std::size_t>(address / page_size);
         index < end / page_size;) {
        const auto begin = index % page_permission_chunk_size;
        const auto count = std::min(page_permission_chunk_size - begin,
            static_cast<std::size_t>(end / page_size) - index);
        if (auto& chunk = vm_translations_[index / page_permission_chunk_size]) {
            if (permissions == 0 && begin == 0 && count == page_permission_chunk_size)
                chunk.reset();
            else {
                bool cleared = false;
                for (auto i = begin; i < begin + count; ++i) {
                    auto& value = (*chunk)[i];
                    const auto old = value;
                    value &= permissions;
                    cleared |= old && !value;
                }
                if (cleared && empty_after_clear(*chunk, begin, count))
                    chunk.reset();
            }
        }
        index += count;
    }
}

bool AddressSpace::fault_vm_page_locked(std::size_t index, std::uint8_t required,
    TaskVmEvents* actor, bool withhold_write)
{
    if (actor)
        actor->fault();
    const auto flags = page_permission_locked(index);
    const auto mapped = mapped_page_flag | required;
    if ((flags & mapped) != mapped)
        return false;

    const auto base = static_cast<std::uint32_t>(index * page_size);
    auto installed = static_cast<std::uint8_t>(flags & 7U);
    constexpr auto write = permission_bits(MemoryPermission::Write);
    if ((installed & write) && !(required & write)) {
        if (!withhold_write) {
            const auto* page = find_page_locked(base);
            if (page && !page->shared_writable && (page->file_cached || page->copy_on_write_possible))
                withhold_write = true;
            else if (!page || !page->backing) {
                const auto* file = find_file_mapping_locked(base);
                withhold_write = file && (file->mode == PageMappingMode::CopyOnWrite || file->needs_copy);
            }
        }
        if (withhold_write)
            installed &= static_cast<std::uint8_t>(~write);
    }
    set_vm_translation_locked(index, installed);
    refresh_jit_page_locked(base);
    return true;
}

bool AddressSpace::prepare_page_access_locked(std::size_t index,
    MemoryPermission access, TaskVmEvents* actor)
{
    if (!actor || access == MemoryPermission::None)
        return page_accessible_locked(index, access);
    // Protection changes and unmap trim translations before publishing new
    // rights. An installed translation proves both access and accounting.
    const auto required = permission_bits(access);
    return (vm_translation_locked(index) & required) == required ||
        fault_vm_page_locked(index, required, actor, false);
}

bool AddressSpace::prepare_scalar_access_locked(std::uint32_t address,
    std::size_t size, MemoryPermission access, TaskVmEvents* actor)
{
    const auto index = address / page_size;
    if (size <= page_size - (address & (page_size - 1U)))
        return prepare_page_access_locked(index, access, actor);
    // A split scalar touches exactly two pages. Overflow faults before
    // installing either translation.
    if (index == page_count - 1U) {
        if (actor && access != MemoryPermission::None)
            actor->fault();
        return false;
    }
    return prepare_page_access_locked(index, access, actor) &&
        prepare_page_access_locked(index + 1U, access, actor);
}

void AddressSpace::account_vm_access_locked(std::uint32_t address,
    std::size_t size, MemoryPermission access, bool execution, TaskVmEvents* actor,
    bool failed_exclusive)
{
    if ((!actor && !execution) || size == 0 || access == MemoryPermission::None)
        return;
    if (range_overflows(address, size)) {
        if (actor) actor->fault();
        return;
    }
    const auto last = (address + (size - 1U)) / page_size;
    const auto required = permission_bits(access);
    for (std::size_t index = address / page_size; index <= last; ++index) {
        const auto translation = vm_translation_locked(index);
        if ((translation & required) == required)
            continue;
        const bool withhold_write = failed_exclusive && !(translation & permission_bits(MemoryPermission::Write));
        if (!fault_vm_page_locked(index, required, actor, withhold_write))
            return;
    }
}

void AddressSpace::set_file_generation_registry(
    std::shared_ptr<GuestFileGenerationRegistry> generation_registry)
{
    file_page_cache_->set_generation_registry(std::move(generation_registry));
}

void AddressSpace::share_file_page_cache(const AddressSpace& source)
{
    file_page_cache_ = source.file_page_cache_;
    shared_file_writer_ = source.shared_file_writer_;
}

std::optional<SharedMemoryIdentity> AddressSpace::shared_memory_identity(
    std::uint32_t address)
{
    auto lock = write_lock();
    if (!range_accessible_locked(address, 1, MemoryPermission::None))
        return std::nullopt;

    // A lazy shared file mapping names the live vnode, not a cache page.
    // This also preserves identity after all resident aliases are evicted.
    const auto entry = file_mapping_at_or_after_locked(address);
    if (entry != file_mappings_.end() && entry->first <= address &&
        entry->second.mode != PageMappingMode::CopyOnWrite &&
        !entry->second.backing->shared_anonymous_pages && entry->second.backing->object_identity) {
        return SharedMemoryIdentity { entry->second.backing->object_identity,
            entry->second.file_offset + (address - entry->first) };
    }

    // Fault lazy file pages through the same cache used by guest accesses.
    // Resolve private COW views before publishing an identity so a later
    // first write cannot silently move an existing synchronization object.
    auto* initialized = ensure_page_locked(address);
    if (!initialized)
        return std::nullopt;
    auto& page = *initialized;
    if (!page.shared_writable) {
        immutable_change_locked(page_base(address), std::uint64_t{address} + 1, true);
        bool changed = false;
        static_cast<void>(writable_backing_locked(address, page, &changed));
        if (page.backing->native_slot()) {
            // A native helper holds the address-space lease while running.
            // Publish a stable ordinary backing before exporting its owner
            // token. Active mirrors will drop the old slot by identity.
            note_canonical_page_change_locked(page_base(address));
            page.backing = copy_page_backing(page);
            changed = true;
        }
        if (changed) {
            refresh_jit_page_locked(page_base(address));
            note_native_page_change_locked(page_base(address));
            bump_executable_content_generation_locked();
            if (page_accessible_locked(address / page_size, MemoryPermission::Execute))
                bump_executable_code_generation_locked();
        }
    }
    const auto offset = address & (page_size - 1U);
    if (auto file = page.backing->shared_file_identity(offset))
        return file;
    page.backing->shared_identity_published_.store(true, std::memory_order_relaxed);
    return SharedMemoryIdentity { page.backing, offset };
}

std::uint64_t AddressSpace::resolved_reservation_key_locked(
    const GuestPageBacking& backing, std::uint32_t address) const noexcept
{
    note_canonical_page_change_locked(page_base(address));
    return backing_reservation_key(backing, address);
}

std::uint64_t AddressSpace::exclusive_reservation_key(
    std::uint32_t address) const noexcept
{
    try {
        auto lock = read_lock();
        const auto* page = resolve_page_locked(address);
        if (page != nullptr && page->backing)
            return resolved_reservation_key_locked(*page->backing, address);
    } catch (...) {
        // A resolver is called from generated guest code. If a host allocation
        // or lock operation fails, preserve the safe legacy virtual-address key
        // and let the ordinary memory callback report the actual fault.
    }
    return static_cast<std::uint64_t>(address & exclusive_granule_mask);
}

void AddressSpace::set_parallel_access(bool enabled)
{
    std::unique_lock lock { mutex_, std::defer_lock };
    if (!owns_exclusive_access())
        lock.lock();
    private_reservation_ = {};
    parallel_access_ = enabled;
    jit_page_table_enabled_ = true;
    if (!jit_read_page_table_ && !jit_write_page_table_)
        return;
    refresh_resident_jit_pages_locked(0, std::uint64_t { 1 } << 32U);
}

void AddressSpace::set_exclusive_write_observer(std::function<void()> observer)
{
    auto lock = write_lock();
    if (static_cast<bool>(exclusive_write_observer_) != static_cast<bool>(observer))
        invalidate_canonical_validation_locked();
    exclusive_write_observer_ = std::move(observer);
    clear_parallel_views_locked();
}

std::uint8_t** AddressSpace::jit_page_table() { return jit_write_page_table(); }

std::uint8_t** AddressSpace::jit_instruction_page_table()
{
    auto lock = write_lock();
    if (!jit_instruction_page_table_) {
        jit_instruction_page_table_ = std::make_unique<JitPageTableStorage>();
        // The JIT binds instruction and data tables together. Populate the
        // newly allocated tables with one resident walk under this gate.
        const auto* scope = parallel_scope();
        if (jit_page_table_enabled_ && !jit_read_page_table_ && !jit_write_page_table_ &&
            !(scope && (scope->enabled_ || (scope->lease_ && scope->lease_->held())))) {
            ensure_jit_page_tables_locked();
            return jit_instruction_page_table_->entries();
        }
        refresh_resident_jit_pages_locked(0, std::uint64_t { 1 } << 32U);
    }
    return jit_instruction_page_table_->entries();
}

bool AddressSpace::prepare_instruction_fetch(std::uint32_t address, std::size_t size)
{
    auto lock = write_lock();
    account_vm_access_locked(address, size, MemoryPermission::Execute, true);
    if (!range_accessible_locked(address, size, MemoryPermission::Execute))
        return false;
    return !range_needs_file_fault_locked(address, size) || fault_file_pages_locked(address, size);
}

std::uint8_t** AddressSpace::jit_read_page_table()
{
    const auto* scope = parallel_scope();
    if (scope && scope->lease_ && scope->lease_->held())
        return parallel_table_locked(scope, false);
    if (scope && scope->enabled_) {
        // ParallelAccess prepared these stable, channel-local tables already.
        // Binding a pointer does not require stopping other native channels.
        auto lock = metadata_lock();
        return parallel_table_locked(scope, false);
    }
    auto lock = metadata_lock();
    if (!jit_page_table_enabled_)
        return nullptr;
    if (lock.owns_lock() && (!jit_read_page_table_ || !jit_write_page_table_))
        mutex_.quiesce();
    ensure_jit_page_tables_locked();
    if (auto** table = parallel_table_locked(scope, false))
        return table;
    bool direct_reads = !parallel_access_;
    if constexpr (JitBackendCapabilities::runtime_memory_table_links)
        direct_reads = !lock.owns_lock();
    if (!direct_reads) {
        // Checked stores update scalar values under the address-space lock.
        // A raw load on another lane could otherwise observe a partial store.
        static JitPageTableStorage checked_reads;
        return checked_reads.entries();
    }
    return jit_read_page_table_->entries();
}

std::uint8_t** AddressSpace::jit_write_page_table()
{
    const auto* scope = parallel_scope();
    if (scope && scope->lease_ && scope->lease_->held())
        return parallel_table_locked(scope, true);
    if (scope && scope->enabled_) {
        // ParallelAccess prepared these stable, channel-local tables already.
        // Binding a pointer does not require stopping other native channels.
        auto lock = metadata_lock();
        return parallel_table_locked(scope, true);
    }
    auto lock = metadata_lock();
    if (!jit_page_table_enabled_ || !jit_write_page_table_enabled_)
        return nullptr;
    if (lock.owns_lock() && (!jit_read_page_table_ || !jit_write_page_table_))
        mutex_.quiesce();
    ensure_jit_page_tables_locked();
    if (auto** table = parallel_table_locked(scope, true))
        return table;
    bool direct_writes = !parallel_access_;
    if constexpr (JitBackendCapabilities::runtime_memory_table_links)
        direct_writes = !lock.owns_lock();
    // The ARM64 executor exits generated code for LDREX and reacquires
    // its tables on re-entry. Select the checked view until STREX/CLREX
    // so even a same-lane store restoring the old bytes revokes the stamp.
    if (!direct_writes || private_reservation_.token.load(std::memory_order_relaxed)) {
        // Shared by every parallel lane. Serialized slices can select the
        // guarded private-write table through their executor's runtime link.
        static JitPageTableStorage checked_writes;
        return checked_writes.entries();
    }
    return jit_write_page_table_->entries();
}

const std::uint8_t* AddressSpace::jit_private_exclusive_bitmap()
{
    const auto* scope = parallel_scope();
    if (scope && (scope->enabled_ || (scope->lease_ && scope->lease_->held())))
        return nullptr;
    auto lock = metadata_lock();
    if (!jit_page_table_enabled_ || !jit_write_page_table_enabled_ ||
        exclusive_write_observer_ || private_reservation_.token.load(std::memory_order_relaxed) != 0U)
        return nullptr;
    bool direct_writes = !parallel_access_;
    if constexpr (JitBackendCapabilities::runtime_memory_table_links)
        direct_writes = !lock.owns_lock();
    if (!direct_writes)
        return nullptr;
    ensure_jit_page_tables_locked();
    return jit_private_exclusive_bitmap_ ? jit_private_exclusive_bitmap_->bytes() : nullptr;
}

void AddressSpace::disable_jit_page_table()
{
    auto lock = write_lock();
    jit_page_table_enabled_ = false;
    jit_write_page_table_enabled_ = false;
    clear_jit_page_table_locked();
}

void AddressSpace::disable_jit_write_page_table()
{
    auto lock = write_lock();
    jit_write_page_table_enabled_ = false;
    if (jit_write_page_table_)
        jit_write_page_table_->clear();
    if (jit_private_exclusive_bitmap_)
        jit_private_exclusive_bitmap_->clear();
    clear_parallel_views_locked();
    direct_jit_write_pages_.clear();
    direct_shared_jit_write_pages_.clear();
    exclusive_write_tracked_pages_.clear();
    exclusive_guard_stamps_.clear();
    clear_exclusive_write_backings_locked();
    exclusive_write_tracking_active_.store(false, std::memory_order_release);
}

void AddressSpace::track_exclusive_backing_locked(const GuestPageBacking* backing)
{
    const auto [entry, inserted] = exclusive_write_backings_.insert(backing);
    if (!inserted)
        return;
    try {
        exclusive_write_backing_keys_.push_back(backing);
    } catch (...) {
        exclusive_write_backings_.erase(entry);
        throw;
    }
}

void AddressSpace::clear_exclusive_write_backings_locked() noexcept
{
    // A hash-table clear visits every retained bucket. A previous large set
    // of reservations must not make each later single-page atomic write scan
    // that high-water capacity. Erase only keys inserted since the last reset.
    for (const auto* backing : exclusive_write_backing_keys_)
        exclusive_write_backings_.erase(backing);
    exclusive_write_backing_keys_.clear();
}

void AddressSpace::guard_exclusive_jit_page_locked(std::uint32_t address, bool remove_shared_entry)
{
    // Reservation entry only revokes direct writes. Mapping, translation and
    // backing changes refresh all tables separately; preserve their read and
    // instruction entries here while invalidating every leased native view.
    note_canonical_page_change_locked(page_base(address));
    if (parallel_state_)
        invalidate_parallel_page_locked(address);
    if (!jit_write_page_table_)
        return;
    const auto base = page_base(address);
    auto& entry = jit_write_page_table_->entries()[base / page_size];
    if (entry == nullptr)
        return;
    entry = nullptr;
    if (jit_private_exclusive_bitmap_)
        jit_private_exclusive_bitmap_->set_bit(base / page_size, false);
    direct_jit_write_pages_.erase(base);
    if (remove_shared_entry)
        direct_shared_jit_write_pages_.erase(base);
}

void AddressSpace::track_exclusive_access(
    std::uint32_t address, std::size_t size, const ExecutionMemoryContext* context)
{
    if (size == 0 || range_overflows(address, size))
        return;
    const auto first = page_base(address);
    const auto end = page_range_end(address, size);
    // Private scalar reservations revoke only this page's native views. Reuse
    // the checked-store conflict boundary; shared, COW and cross-page ranges
    // still drain every native channel before inspecting aliases.
    auto lock = scalar_access_lock(address, size, true, context);
    if (!jit_write_page_table_enabled_)
        return;
    for (std::uint64_t base = first; base < end; base += page_size) {
        const auto page_address = static_cast<std::uint32_t>(base);
        const auto mask = reservation_granule_mask(address, size, page_address);
        const auto [reservation, inserted] =
            exclusive_write_tracked_pages_.try_emplace(page_address, mask);
        if (!inserted)
            reservation.value() |= mask;
        const auto* page = find_page_locked(page_address);
        const bool shared = page && page->shared_writable && page->backing;
        if (shared)
            track_exclusive_backing_locked(page->backing.get());
        if (inserted)
            guard_exclusive_jit_page_locked(page_address, shared);
        if (!shared)
            continue;

        // Keep every local alias guarded, including already guarded aliases
        // when another granule on the physical page acquires a reservation.
        const auto* backing = page->backing.get();
        for (auto alias_entry = exclusive_write_tracked_pages_.begin();
            alias_entry != exclusive_write_tracked_pages_.end(); ++alias_entry) {
            const auto* alias = find_page_locked(alias_entry.key());
            if (alias != nullptr && alias->shared_writable &&
                alias->backing.get() == backing)
                alias_entry.value() |= mask;
        }
        // Remove matching entries through the iterator before revoking
        // their direct writes. Robin-map erasure can move the next slot.
        for (auto it = direct_shared_jit_write_pages_.begin();
             it != direct_shared_jit_write_pages_.end();) {
            const auto alias_address = *it;
            const auto* alias = find_page_locked(alias_address);
            if (!alias || !alias->shared_writable || alias->backing.get() != backing) {
                ++it;
                continue;
            }
            exclusive_write_tracked_pages_[alias_address] |= mask;
            it = direct_shared_jit_write_pages_.erase(it);
            guard_exclusive_jit_page_locked(alias_address, false);
        }
    }
    if (!exclusive_write_tracking_active_.load(std::memory_order_relaxed))
        exclusive_write_tracking_active_.store(true, std::memory_order_release);
}

void AddressSpace::clear_exclusive_access_tracking()
{
    auto lock = write_lock();
    private_reservation_ = {};
    if (!exclusive_write_tracking_active_.load(std::memory_order_acquire))
        return;
    for (auto page = exclusive_write_tracked_pages_.begin();
        page != exclusive_write_tracked_pages_.end();) {
        const auto address = page->first;
        page = exclusive_write_tracked_pages_.erase(page);
        refresh_jit_page_locked(address, JitPageRefresh::Write);
    }
    clear_exclusive_write_backings_locked();
    exclusive_guard_stamps_.clear();
    exclusive_write_tracking_active_.store(false, std::memory_order_release);
}

void AddressSpace::release_exclusive_write_tracking_locked(
    std::uint32_t address, std::size_t size)
{
    if (size == 0 || range_overflows(address, size) ||
        !exclusive_write_tracking_active_.load(std::memory_order_relaxed))
        return;
    const auto first = page_base(address);
    const auto end = page_range_end(address, size);
    if (end == static_cast<std::uint64_t>(first) + page_size) {
        const auto* written_page = find_page_locked(first);
        if (written_page == nullptr || !written_page->shared_writable ||
            !written_page->backing) {
            // A private page cannot invalidate a writable shared alias. Most
            // scalar writes therefore need one lookup, not a scan of every
            // reservation held elsewhere in this address space.
            const auto marker = exclusive_write_tracked_pages_.find(first);
            if (marker == exclusive_write_tracked_pages_.end())
                return;
            marker.value() &= ~reservation_granule_mask(address, size, first);
            if (marker->second == 0U) {
                // This branch needs no successor iterator: finding it would
                // walk unused buckets in a sparse table after the last marker.
                exclusive_write_tracked_pages_.erase(first);
                refresh_jit_page_locked(first, JitPageRefresh::Write, written_page);
                if (exclusive_write_tracked_pages_.empty()) {
                    clear_exclusive_write_backings_locked();
                    exclusive_write_tracking_active_.store(
                        false, std::memory_order_release);
                }
            }
            return;
        }
        if (!exclusive_write_backings_.contains(written_page->backing.get()) &&
            !exclusive_write_tracked_pages_.contains(first)) {
            return;
        }
    }
    for (auto marker = exclusive_write_tracked_pages_.begin();
        marker != exclusive_write_tracked_pages_.end();) {
        const auto page_address = marker->first;
        const auto* marker_page = find_page_locked(page_address);
        for (std::uint64_t base = first; base < end; base += page_size) {
            const auto written_address = static_cast<std::uint32_t>(base);
            const auto* written_page = find_page_locked(written_address);
            if (page_address == written_address ||
                (marker_page != nullptr && marker_page->shared_writable &&
                    marker_page->backing && written_page != nullptr &&
                    written_page->shared_writable &&
                    written_page->backing == marker_page->backing)) {
                marker.value() &=
                    ~reservation_granule_mask(address, size, written_address);
            }
        }
        if (marker->second != 0U) {
            ++marker;
            continue;
        }
        marker = exclusive_write_tracked_pages_.erase(marker);
        refresh_jit_page_locked(page_address, JitPageRefresh::Write, marker_page);
    }
    if (exclusive_write_tracked_pages_.empty()) {
        clear_exclusive_write_backings_locked();
        exclusive_write_tracking_active_.store(
            false, std::memory_order_release);
    }
}

void AddressSpace::synchronize_shared_write_tracking()
{
    auto target = GuestPageBacking::shared_write_tracking_epoch();
    if (target ==
        observed_shared_write_tracking_epoch_.load(std::memory_order_acquire)) {
        return;
    }
    auto lock = write_lock();
    // Capture the target again after serializing parallel address-space users.
    // A still newer epoch published during the scan remains pending for the
    // next safe point rather than being accidentally acknowledged here.
    target = GuestPageBacking::shared_write_tracking_epoch();
    if (target ==
        observed_shared_write_tracking_epoch_.load(std::memory_order_relaxed)) {
        return;
    }
    invalidate_shared_write_jit_pages_locked();
    observed_shared_write_tracking_epoch_.store(
        target, std::memory_order_release);
}

AddressSpace::WriteLock AddressSpace::metadata_lock(const ExecutionMemoryContext* context) const
{
    WriteLock lock { mutex_, std::defer_lock };
    if (parallel_access_ && !(context ? context->exclusive_ : owns_exclusive_access())) {
        mutex_.lock_metadata(context ? context->lease_ : mutex_.current_lease());
        lock = WriteLock { mutex_, std::adopt_lock };
    }
    return lock;
}

AddressSpace::ReadLock AddressSpace::read_lock() const
{
    ReadLock lock { mutex_, std::defer_lock };
    if (parallel_access_ && !owns_exclusive_access())
        lock.lock();
    return lock;
}

AddressSpace::WriteLock AddressSpace::write_lock()
{
    WriteLock lock { mutex_, std::defer_lock };
    if (parallel_access_ && !owns_exclusive_access())
        lock.lock();
    return lock;
}

thread_local const AddressSpace::ExclusiveAccess*
    AddressSpace::exclusive_access_ = nullptr;

bool AddressSpace::owns_exclusive_access() const noexcept
{
    for (auto* scope = exclusive_access_; scope != nullptr;
        scope = scope->previous_) {
        if (&scope->memory_ == this)
            return true;
    }
    return false;
}

AddressSpace::ExclusiveAccess::ExclusiveAccess(AddressSpace& memory, bool carrier)
    : memory_ { memory }
    , lock_ { memory.mutex_, std::defer_lock }
    , previous_ { exclusive_access_ }
{
    if (memory.parallel_access_ && !memory.owns_exclusive_access()) {
        if (carrier) {
            memory.mutex_.lock_carrier(false);
            lock_ = std::unique_lock { memory.mutex_, std::adopt_lock };
        } else
            lock_.lock();
    }
    exclusive_access_ = this;
}

AddressSpace::ExclusiveAccess::~ExclusiveAccess()
{
    if (lock_.owns_lock() && memory_.private_reservation_.token.load(std::memory_order_relaxed))
        memory_.private_reservation_ = {};
    exclusive_access_ = previous_;
}

bool AddressSpace::map(
    std::uint32_t address, std::uint32_t size, MemoryPermission permissions,
    VmMappingAttributes attributes)
{
    if (size == 0 || range_overflows(address, size)) {
        return size == 0;
    }
    const auto first = page_base(address);
    const auto end = page_range_end(address, size);
    auto lock = write_lock();
    if (!admit_native_mapping_locked(first, end))
        return false;
    map_range_locked(first, end, permissions, attributes);
    return true;
}

std::optional<std::uint64_t> AddressSpace::native_host_load_end_locked(
    std::uint32_t first, std::uint64_t end) const
{
    return native_memory_session_ ? native_load_end(
        native_memory_session_->host_image_loads(), first, end) : std::nullopt;
}

std::optional<std::uint64_t> AddressSpace::native_host_load_end(
    std::uint32_t address, std::uint32_t size) const
{
    if (size == 0 || range_overflows(address, size))
        return {};
    const auto lock = read_lock();
    if (native_layout_staging_exec_)
        return {}; // New image construction can retire the stopped worker.
    return native_host_load_end_locked(page_base(address), page_range_end(address, size));
}

bool AddressSpace::admit_native_mapping_locked(
    std::uint32_t first, std::uint64_t end)
{
    if (!native_host_load_end_locked(first, end))
        return true;
    if (!native_layout_staging_exec_)
        return false;
    // The old image was stopped and RESET_IMAGE completed. The new image is
    // not runnable until its fixed mappings and entry point are published.
    native_memory_session_.reset();
    set_runner_state_locked(NativeRunnerState::Unattached);
    native_layout_staging_exec_ = false;
    return true;
}

void AddressSpace::map_range_locked(std::uint32_t first, std::uint64_t end,
    MemoryPermission permissions, VmMappingAttributes attributes)
{
    const bool executable_mapping_changed =
        has_permission(permissions, MemoryPermission::Execute) ||
        vm_map_.overlaps(first, end, MemoryPermission::Execute);
    invalidate_mapping_leases_locked(first, end);
    immutable_change_locked(first, end);
    if (!vm_map_.overlaps(first, end))
        anonymous_extents_.emplace(first, AnonymousExtent { end });
    vm_map_.map_or(first, end, permissions, attributes);
    mapped_page_count_ = vm_map_.mapped_bytes() / page_size;
    if (has_permission(permissions, MemoryPermission::Write))
        update_shared_permissions_locked(first, end, true);
    add_page_permissions_locked(first, end, permissions);
    if (has_permission(permissions, MemoryPermission::Execute)) {
        stamp_instruction_pages_locked(first, end);
        refresh_jit_page_range_locked(first, end);
    } else if (jit_read_page_table_ || jit_write_page_table_) {
        // map_or adds permissions. A data-only addition cannot change execute
        // access, and data translations exist only for materialized pages.
        refresh_resident_jit_pages_locked(first, end);
    }
    note_native_range_change_locked(first, end);
    bump_executable_content_generation_locked();
    if (executable_mapping_changed)
        bump_executable_code_generation_locked();
}

bool AddressSpace::supports_native_anywhere_probe() const
{
    const auto lock = read_lock();
    return native_memory_session_ && native_memory_session_->supports_anywhere_probe();
}

bool AddressSpace::supports_native_anywhere_search() const
{
    const auto lock = read_lock();
    return native_memory_session_ && native_memory_session_->supports_anywhere_search();
}

std::optional<std::uint32_t> AddressSpace::map_native_anonymous_anywhere(
    std::uint32_t start, std::uint32_t size, MemoryPermission permissions,
    VmMappingAttributes attributes)
{
    if (!size || (start | size) % page_size)
        return {};
    auto lock = write_lock();
    if (!native_memory_session_ || !native_memory_session_->supports_anywhere_search())
        return {};

    // The native MAP protocol uses representable exclusive page ends.
    constexpr auto limit = UINT32_MAX & ~(page_size - 1U);
    for (std::uint64_t cursor = start; cursor + size <= limit;) {
        const auto base = static_cast<std::uint32_t>(cursor);
        const auto region = vm_map_.cached_region_at_or_after(base);
        const auto gap_end = region ? std::min(region->address, limit) : limit;
        if (cursor + size <= gap_end) {
            const auto selected = native_memory_session_->find_anywhere_range(base, size, gap_end);
            if (selected) {
                const auto end = std::uint64_t { *selected } + size;
                if (*selected < cursor || end > gap_end || *selected % page_size ||
                    !admit_native_mapping_locked(*selected, end))
                    return {};
                map_range_locked(*selected, end, permissions, attributes);
                if (native_memory_session_)
                    native_memory_session_->anonymous_allocation(*selected, end);
                return selected;
            }
        }
        if (!region || region->end <= cursor)
            break;
        cursor = region->end;
    }
    return {};
}

bool AddressSpace::map_anonymous(std::uint32_t address, std::uint32_t size,
    MemoryPermission permissions, AnonymousMappingMode mode,
    VmMappingAttributes attributes)
{
    if (size == 0U || range_overflows(address, size))
        return false;
    const auto first = page_base(address);
    const auto end = page_range_end(address, size);
    auto lock = write_lock();
    if (!admit_native_mapping_locked(first, end))
        return false;
    if (mode == AnonymousMappingMode::Replace) {
        invalidate_mapping_leases_locked(first, end);
        unmap_range_locked(first, end);
    } else {
        if (vm_map_.overlaps(first, end))
            return false;
        if (mode == AnonymousMappingMode::Anywhere && native_memory_session_ &&
            native_memory_session_->supports_anywhere_probe()) {
            const auto extent = end - first;
            if (extent > UINT32_MAX || !native_memory_session_->permits_anywhere_range(
                    first, static_cast<std::uint32_t>(extent)))
                return false;
        }
    }
    map_range_locked(first, end, permissions, attributes);
    // Mach anywhere allocations also use Exclusive after choosing their
    // address. Preserve the original bounds before adjacent regions merge.
    if (native_memory_session_ && (mode == AnonymousMappingMode::Anywhere ||
            (mode == AnonymousMappingMode::Exclusive &&
                permissions == (MemoryPermission::Read | MemoryPermission::Write))))
        native_memory_session_->anonymous_allocation(first, end);
    return true;
}

std::size_t AddressSpace::discard_private_pages(std::uint32_t address, std::uint32_t size)
{
    if (!size || range_overflows(address, size))
        return 0;
    constexpr auto mask = std::uint64_t { page_size - 1U };
    const auto first = (std::uint64_t { address } + mask) & ~mask;
    const auto end = (std::uint64_t { address } + size) & ~mask;
    if (first >= end)
        return 0;
    auto lock = write_lock();
    return discard_private_pages_locked(static_cast<std::uint32_t>(first), end);
}

std::size_t AddressSpace::discard_private_pages_locked(std::uint32_t first, std::uint64_t end)
{
    // A shared fork page map can own just one reference on behalf of both
    // tasks. No private stores have occurred since publication in that case.
    if (pages_->shared.load(std::memory_order_acquire))
        return 0;
    constexpr auto rw = permission_bits(MemoryPermission::Read | MemoryPermission::Write);
    std::size_t released = 0;
    bool released_slots = false;
    restore_cold_range_locked(first, end);
    visit_pages_locked(first, end, [&](std::uint32_t base, Page& page) {
        const auto& backing = page.backing;
        if (!backing || page_permission_locked(base / page_size) != (mapped_page_flag | rw) ||
            page.instructions || page.file_cached || page.file_writeback_capable ||
            page.externally_mutable_backing() || page.copy_on_write_possible ||
            backing.use_count() != 1 || backing->file_backed() || backing->has_immutable_bytes() ||
            backing->shared_write_tracking_enabled() || backing->surface_tracker() ||
            backing->shared_identity_published_.load(std::memory_order_relaxed) ||
            backing->reservation_granules_.load(std::memory_order_acquire) ||
            exclusive_write_tracked_pages_.contains(base) || find_file_mapping_locked(base))
            return;
        const auto limit = std::uint64_t { base } + page_size;
        if (std::ranges::any_of(mapping_leases_, [&](const auto& entry) {
                const auto& lease = entry.second;
                return !lease.observation_only && lease.begin < limit && lease.end > base;
            }))
            return;
        released_slots |= bool(backing->native_slot());
        if (guard_storage_)
            immutable_change_locked(base, limit, true);
        // Retain the dirty stamp for tracked writes, including zero refaults.
        // A stopped runner can still pin a canonical slot until its refresh.
        if (write_tracked_pages_.contains(base)) {
            page.backing.reset();
            page.write_generation = ++write_generation_;
        } else {
            pages_->erase(base);
        }
        trim_vm_translations_locked(base, limit, 0);
        refresh_jit_page_locked(base);
        note_native_page_change_locked(base);
        ++released;
    });
    resident_current_.fetch_sub(released, std::memory_order_relaxed);
    if (released_slots)
        reclaim_canonical_storage(1);
    return released;
}

void AddressSpace::unmap_anonymous_extents_locked(std::uint32_t first, std::uint64_t end)
{
    auto it = anonymous_extents_.upper_bound(first);
    if (it != anonymous_extents_.begin())
        --it;
    while (it != anonymous_extents_.end() && it->first < end) {
        auto& extent = it->second;
        if (extent.end <= first) {
            ++it;
            continue;
        }
        if (extent.end > end) {
            // A hole does not create two independent purgeable objects.
            if (it->first < first && !extent.state)
                extent.state = std::make_shared<PurgableState>();
            anonymous_extents_.emplace(static_cast<std::uint32_t>(end), extent);
        }
        if (it->first < first) {
            extent.end = first;
            ++it;
        } else {
            it = anonymous_extents_.erase(it);
        }
    }
}

AddressSpace::PurgableResult AddressSpace::purgable_control(
    std::uint32_t address, std::uint32_t command, std::uint32_t& state)
{
    using namespace vm_purgable;
    if (command == purge_all) {
        purge_volatile_objects();
        return PurgableResult::Success;
    }
    if ((command != get_state && command != set_state) ||
        (command == set_state && (state & ~argument_mask)))
        return PurgableResult::InvalidArgument;
    auto lock = write_lock();
    const auto region = vm_map_.cached_region_at_or_after(address);
    if (!region || region->address > address)
        return PurgableResult::InvalidAddress;
    if (!has_permission(region->permissions, MemoryPermission::Write))
        return PurgableResult::ProtectionFailure;
    if (region->purgable) {
        const auto previous = region->purgable->control(command, state);
        if (!previous)
            return PurgableResult::InvalidArgument;
        state = *previous;
        return PurgableResult::Success;
    }
    // A32 allocation callers do not forward VM_FLAGS_PURGABLE. Preserve
    // their implicit nonvolatile default only for known anonymous objects.
    auto it = anonymous_extents_.upper_bound(address);
    if (it == anonymous_extents_.begin() || (--it)->second.end <= address)
        return PurgableResult::InvalidArgument;
    auto& object = it->second.state;
    const auto previous = object ? object->value : nonvolatile;
    if (previous == denied)
        return PurgableResult::InvalidArgument;
    if (command == set_state) {
        if (!object)
            object = std::make_shared<PurgableState>();
        object->debug_empty |= (state & debug_empty) != 0;
        const auto requested = state & state_mask;
        const auto visit_object = [&](auto visit) {
            if (object.use_count() == 1) {
                visit(it->first, it->second.end);
                return;
            }
            for (const auto& [base, extent] : anonymous_extents_)
                if (extent.state == object)
                    visit(base, extent.end);
        };
        if (requested == empty || (requested == volatile_memory && object->debug_empty)) {
            if (previous != empty) {
                visit_object([&](std::uint32_t first, std::uint64_t end) {
                    discard_private_pages_locked(first, end);
                });
            }
            object->value = empty;
        } else if (requested == volatile_memory && previous == empty) {
            // An empty object stays empty until it has been repopulated.
            // Returning EMPTY on the next lock is how clients detect loss.
            visit_object([&](std::uint32_t first, std::uint64_t end) {
                if (!all_resident_pages_locked(first, end,
                        [](std::uint32_t, const Page& page) { return !page.backing && !page.cold; }))
                    object->value = volatile_memory;
            });
        } else {
            object->value = requested;
        }
    }
    state = previous;
    return PurgableResult::Success;
}

void AddressSpace::purge_volatile_objects()
{
    auto lock = write_lock();
    for (const auto& [base, extent] : anonymous_extents_) {
        if (extent.state && extent.state->value == vm_purgable::volatile_memory)
            discard_private_pages_locked(base, extent.end);
    }
    for (const auto& [base, extent] : anonymous_extents_) {
        if (extent.state && extent.state->value == vm_purgable::volatile_memory)
            extent.state->value = vm_purgable::empty;
    }
    if (vm_map_.has_purgable_regions()) {
        for (std::uint64_t cursor = 0; cursor <= UINT32_MAX;) {
            const auto region = vm_map_.cached_region_at_or_after(static_cast<std::uint32_t>(cursor));
            if (!region)
                break;
            if (region->purgable)
                region->purgable->purge_if_volatile();
            cursor = region->end;
        }
    }
}

bool AddressSpace::unmap(std::uint32_t address, std::uint32_t size)
{
    if (size == 0 || range_overflows(address, size)) {
        return size == 0;
    }
    const auto first = page_base(address);
    const auto end = page_range_end(address, size);
    auto lock = write_lock();
    invalidate_mapping_leases_locked(first, end);
    unmap_range_locked(first, end);
    return true;
}

void AddressSpace::unmap_range_locked(
    std::uint32_t address, std::uint64_t end, bool flush_shared_files)
{
    const bool had_executable_pages =
        vm_map_.overlaps(address, end, MemoryPermission::Execute);
    if (private_reservation_.token.load(std::memory_order_relaxed) &&
        private_reservation_.address >= address && private_reservation_.address < end)
        private_reservation_ = {};
    if (flush_shared_files)
        flush_shared_file_pages_locked(address, end);
    immutable_change_locked(address, end);
    unmap_anonymous_extents_locked(address, end);
    vm_map_.unmap(address, end);
    mapped_page_count_ = vm_map_.mapped_bytes() / page_size;
    translation_profile_map_.unmap(address, end);
    unmap_file_mappings_locked(address, end);
    atlas_pages_.erase(atlas_pages_.lower_bound(address),
        end > UINT32_MAX ? atlas_pages_.end() : atlas_pages_.lower_bound(static_cast<std::uint32_t>(end)));
    // Pending mirrors can outlive the mapping and its write-tracking entry.
    note_native_range_change_locked(address, end);
    native_write_tracked_pages_.erase_range(address, end);
    native_canonical_tracked_pages_.erase_range(address, end);
    if (pages_->shared.load(std::memory_order_acquire) && has_pages_locked(address, end))
        detach_page_map_locked();
    auto resident = resident_current_.load(std::memory_order_relaxed);
    visit_pages_locked(address, end, [&](std::uint32_t base, const Page& page) {
        if (page.cold)
            native_cold_pages_->erase(base);
        if (page.backing)
            --resident;
        if (page.writable_alias())
            adjust_shared_locked(shared_bucket(page), -1,
                -(page.shared_writable && writable_page_locked(base)));
        pages_->erase(base);
        refresh_jit_page_locked(base);
    });
    if (native_cold_pages_ && native_cold_pages_->empty())
        native_cold_pages_.reset();
    resident_current_.store(resident, std::memory_order_relaxed);
    clear_page_permissions_locked(address, end);
    // Execute permission can have a translation even without a data page.
    if (jit_instruction_page_table_)
        jit_instruction_page_table_->clear_range(address / page_size, static_cast<std::size_t>(end / page_size));
    if (!exclusive_write_tracked_pages_.empty() &&
        (end - address) / page_size > exclusive_write_tracked_pages_.bucket_count()) {
        for (auto it = exclusive_write_tracked_pages_.begin(); it != exclusive_write_tracked_pages_.end();) {
            if (it->first >= address && it->first < end)
                it = exclusive_write_tracked_pages_.erase(it);
            else
                ++it;
        }
    } else if (!exclusive_write_tracked_pages_.empty()) {
        for (std::uint64_t base = address; base < end; base += page_size)
            exclusive_write_tracked_pages_.erase(static_cast<std::uint32_t>(base));
    }
    if (exclusive_write_tracked_pages_.empty()) {
        clear_exclusive_write_backings_locked();
        exclusive_write_tracking_active_.store(
            false, std::memory_order_release);
    }
    bump_executable_content_generation_locked();
    if (had_executable_pages)
        bump_executable_code_generation_locked();
}

AddressSpace::FileSyncResult AddressSpace::synchronize_file_mappings(
    std::uint32_t address, std::uint32_t size, bool synchronous)
{
    const auto request = prepare_file_mappings_sync(address, size, synchronous);
    if (!request)
        return FileSyncResult::Unmapped;
    (*request)->wait();
    return (*request)->succeeded() ? FileSyncResult::Success : FileSyncResult::IoError;
}

std::optional<std::shared_ptr<FileWritebackRequest>>
AddressSpace::prepare_file_mappings_sync(
    std::uint32_t address, std::uint32_t size, bool synchronous)
{
    if (size == 0 || range_overflows(address, size))
        return std::nullopt;
    const auto first = page_base(address);
    const auto end = page_range_end(address, size);
    auto lock = write_lock();
    if (!vm_map_.accessible(first, end, MemoryPermission::None))
        return std::nullopt;
    return flush_shared_file_pages_locked(first, end, synchronous);
}

std::shared_ptr<FileWritebackRequest> AddressSpace::flush_shared_file_pages_locked(
    std::uint32_t address, std::uint64_t end, bool synchronous)
{
    SharedFileWriteback writeback { shared_file_writer_ };
    // Every shared file page owns a read stripe even after write permission
    // is removed. Private mappings never need a writeback scan.
    if (!native_shared_read_mask())
        return writeback.finish(synchronous);
    visit_pages_locked(address, end, [&](std::uint32_t, const Page& page) {
        if (page.file_writeback && page.backing && page.backing->file_backed())
            writeback.append(page.backing);
    });
    return writeback.finish(synchronous);
}

void AddressSpace::invalidate_mapping_leases_locked(
    std::uint32_t address, std::uint64_t end)
{
    if (native_release_store_ && native_release_store_->entry >= address &&
        native_release_store_->entry < end)
        native_release_store_.reset();
    std::erase_if(native_fast_traps_, [address, end](const auto& site) {
        return site.address >= address && site.address < end;
    });
    std::erase_if(mapping_leases_, [address, end](const auto& entry) {
        const auto overlaps =
            static_cast<std::uint64_t>(entry.second.begin) < end &&
            entry.second.end > address;
        if (overlaps) {
            if (const auto live = entry.second.observation.lock())
                live->store(false, std::memory_order_release);
        }
        return overlaps || (entry.second.observation_only &&
                               entry.second.observation.expired());
    });
    invalidate_read_guards_locked(address, end);
}

void AddressSpace::invalidate_read_guards_locked(std::uint32_t address, std::uint64_t end)
{
    for (auto& [token, lease] : mapping_leases_) {
        if (lease.read_pages.empty() || lease.observation.expired() ||
            !std::ranges::any_of(lease.read_pages,
                [&](auto base) { return base >= address && base < end; }))
            continue;
        // Host-owned metadata. Use the ordinary COW and mirror notifications
        // even when the guest has made the flag read-only.
        constexpr std::uint32_t zero = 0;
        const CopyInOperation clear { lease.read_flag, std::as_bytes(std::span { &zero, 1 }) };
        copy_in_batch_locked({ &clear, 1 }, false);
        lease.read_pages.clear();
    }
}

void AddressSpace::guard_readable_pages(const MappingObservation& mapping,
    std::uint32_t flag, std::span<const std::uint32_t> page_bases)
{
    auto lock = write_lock();
    for (auto& [token, lease] : mapping_leases_) {
        if (flag >= lease.begin && std::uint64_t { flag } + 4 <= lease.end &&
            mapping.live_ && lease.observation.lock() == mapping.live_) {
            lease.read_flag = flag;
            lease.read_pages.assign(page_bases.begin(), page_bases.end());
            return;
        }
    }
}

class AddressSpace::RetiredMappings {
public:
    VmMap vm_map;
    VmMap translation_profile_map;
    std::shared_ptr<SharedPageMap> pages { std::make_shared<SharedPageMap>() };
    std::map<std::uint32_t, FileMapping> file_mappings;
    std::array<std::shared_ptr<PagePermissionChunk>, page_permission_chunk_count> page_permissions;
    std::array<std::unique_ptr<PagePermissionChunk>, page_permission_chunk_count> vm_translations;
};

void AddressSpace::clear()
{
    static_cast<void>(retire_mappings());
}

std::shared_ptr<AddressSpace::RetiredMappings> AddressSpace::retire_mappings(Retirement reason)
{
    auto retired = std::make_shared<RetiredMappings>();
    auto lock = write_lock();
    flush_shared_file_pages_locked(0, std::uint64_t { 1 } << 32U);
    native_exec_after_worker_ = reason == Retirement::Exec &&
        (native_exec_after_worker_ || native_runner_state_atomic() != NativeRunnerState::Unattached);
    ++native_image_epoch_;
    ++native_layout_generation_;
    native_compress_cursor_ = 0;
    native_cold_pages_.reset();
    native_hibernate_after_ = {};
    std::unique_ptr<execution::NativeMemorySession> session;
    if (reason == Retirement::Exit)
        session = std::move(native_memory_session_);
    else if (reason != Retirement::Exec || !native_memory_session_ ||
        !native_memory_session_->reset_for_exec())
        native_memory_session_.reset();
    set_runner_state_locked(native_memory_session_ ? NativeRunnerState::Attached : NativeRunnerState::Unattached);
    native_layout_staging_exec_ = reason == Retirement::Exec &&
        native_memory_session_ != nullptr;
    native_image_probe_address_.reset();
    native_release_store_.reset();
    native_fast_traps_.clear();
    trim_empty_storage(native_fast_traps_);
    native_canonical_arenas_.fill({});
    imported_native_slots_ = false;
    invalidate_native_mirrors_locked();
    native_write_tracked_pages_.clear();
    native_canonical_tracked_pages_.clear();
    atlas_pages_.clear();
    native_shared_read_counts_.fill(0);
    native_shared_write_counts_.fill(0);
    native_shared_read_mask_ = native_shared_write_mask_ = 0;
    // Revoke every live lookup before the serial commit can publish a new VM.
    // JIT table addresses remain stable because executors retain those tables.
    anonymous_extents_.clear();
    std::swap(vm_map_, retired->vm_map);
    std::swap(translation_profile_map_, retired->translation_profile_map);
    pages_.swap(retired->pages);
    file_mappings_.swap(retired->file_mappings);
    file_mapping_hint_ = file_mappings_.end();
    pager_span_.store({}, std::memory_order_release);
    page_permissions_.swap(retired->page_permissions);
    shared_permission_chunks_.reset();
    vm_translations_.swap(retired->vm_translations);
    mapped_page_count_ = 0;
    resident_current_ = 0;
    resident_maximum_ = 0;
    clear_jit_page_table_locked();
    private_reservation_ = {};
    exclusive_write_tracked_pages_.clear();
    exclusive_guard_stamps_.clear();
    clear_exclusive_write_backings_locked();
    exclusive_write_tracking_active_.store(false, std::memory_order_release);
    tracked_write_ranges_.clear();
    write_tracked_pages_.clear();
    trim_empty_storage(direct_jit_write_pages_);
    trim_empty_storage(direct_shared_jit_write_pages_);
    trim_empty_storage(exclusive_write_tracked_pages_);
    trim_empty_storage(exclusive_guard_stamps_);
    trim_empty_storage(exclusive_write_backings_);
    trim_empty_storage(exclusive_write_backing_keys_);
    trim_empty_storage(tracked_write_ranges_);
    trim_empty_storage(write_tracked_pages_);
    invalidate_mapping_leases_locked(0, std::uint64_t { 1 } << 32U);
    bump_executable_content_generation_locked();
    bump_executable_code_generation_locked();
    if (guard_storage_) {
        immutable_guard_.store(nullptr, std::memory_order_release);
        mutex_.interrupt_all_leases();
        guard_storage_->reset();
    }
    if (lock.owns_lock())
        lock.unlock();
    retire_native_session(std::move(session));
    return retired;
}

bool AddressSpace::inherit(std::uint32_t address, std::uint32_t size,
    VmInheritance inheritance)
{
    if (size == 0 || range_overflows(address, size))
        return size == 0;
    const auto first = page_base(address);
    const auto end = page_range_end(address, size);
    auto lock = write_lock();
    if (!vm_map_.inherit(first, end, inheritance))
        return false;
    ++native_layout_generation_;
    immutable_change_locked(first, end);
    return true;
}

void AddressSpace::mark_translation_profile_stable(
    std::uint32_t address, std::uint32_t size)
{
    if (size == 0 || range_overflows(address, size))
        return;
    const auto first = page_base(address);
    const auto end = page_range_end(address, size);
    auto lock = write_lock();
    if (!vm_map_.accessible(first, end, MemoryPermission::Execute))
        return;
    if (translation_profile_map_.accessible(
            first, end, MemoryPermission::Execute)) {
        return;
    }
    translation_profile_map_.map_or(first, end, MemoryPermission::Execute);
    auto generation =
        translation_profile_mapping_generation_.load(std::memory_order_relaxed);
    if (++generation == 0U)
        generation = 1U;
    translation_profile_mapping_generation_.store(
        generation, std::memory_order_release);
}

bool AddressSpace::translation_profile_stable(
    std::uint32_t address, std::size_t size) const
{
    if (size == 0 || range_overflows(address, size))
        return false;
    const auto end = static_cast<std::uint64_t>(address) + size;
    auto lock = read_lock();
    return vm_map_.accessible(address, end, MemoryPermission::Execute) &&
           translation_profile_map_.accessible(
               address, end, MemoryPermission::Execute);
}

bool AddressSpace::copy_in(
    std::uint32_t address, std::span<const std::byte> data)
{
    const CopyInOperation operation { address, data };
    auto lock = write_lock();
    return copy_in_batch_locked({ &operation, 1U }, false);
}

bool AddressSpace::copy_in_batch(std::span<const CopyInOperation> operations)
{
    if (operations.empty())
        return true;
    auto lock = write_lock();
    return copy_in_batch_locked(operations, false);
}

bool AddressSpace::copy_to_user(std::uint32_t address,
    std::span<const std::byte> data, std::size_t* transferred)
{
    if (transferred)
        *transferred = 0;
    if (data.empty())
        return true;
    auto lock = write_lock();
    std::size_t copied = 0;
    while (copied < data.size()) {
        const auto current = static_cast<std::uint64_t>(address) + copied;
        if (current > UINT32_MAX)
            return false;
        const auto chunk = std::min<std::size_t>(data.size() - copied,
            page_size - (current & (page_size - 1U)));
        const CopyInOperation operation { static_cast<std::uint32_t>(current),
            data.subspan(copied, chunk) };
        if (!copy_in_batch_locked({ &operation, 1U }, true))
            return false;
        copied += chunk;
        if (transferred)
            *transferred = copied;
    }
    return true;
}

bool AddressSpace::try_copy_to_private_data(std::span<const CopyInOperation> operations)
{
    auto lock = write_lock();
    for (const auto& operation : operations) {
        if (!private_data_range_locked(operation.address, operation.data.size(),
                MemoryPermission::Write))
            return false;
    }
    return copy_in_batch_locked(operations, true);
}

std::optional<std::vector<std::byte>> AddressSpace::try_read_private_data(
    std::uint32_t address, std::size_t size)
{
    const ExclusiveAccess access { *this };
    if (!private_data_range_locked(address, size, MemoryPermission::Read))
        return std::nullopt;
    return read_bytes(address, size);
}

bool AddressSpace::private_data_range_locked(std::uint32_t address,
    std::size_t size, MemoryPermission access) const
{
    if (size == 0)
        return true;
    if (range_overflows(address, size))
        return false;
    const auto end = static_cast<std::uint64_t>(address) + size;
    for (std::uint64_t base = page_base(address); base < end; base += page_size) {
        const auto current = static_cast<std::uint32_t>(base);
        const auto flags = page_permission_locked(current / page_size);
        if ((flags & permission_bits(access)) == 0U ||
            (access == MemoryPermission::Write &&
                (flags & permission_bits(MemoryPermission::Execute)) != 0U))
            return false;
        const auto* page = find_page_locked(current);
        // Leave aliases and demand-paged files to the guest. Anonymous zero
        // pages and private COW backings can be written without a file fault.
        if (page && page->externally_mutable_backing())
            return false;
        if (page && page->backing) {
            if (page->backing->shared_write_tracking_enabled())
                return false;
        } else if (find_file_mapping_locked(current)) {
            return false;
        }
    }
    return true;
}

bool AddressSpace::direct_private_data_range_locked(std::uint32_t address,
    std::size_t size, MemoryPermission access) const
{
    const auto& table = access == MemoryPermission::Write
                            ? jit_write_page_table_
                            : jit_read_page_table_;
    if (size == 0U)
        return true;
    if (!table || range_overflows(address, size))
        return false;

    // Reuse the JIT's permission, translation, COW, write observation and
    // exclusive reservation checks. Serialized JIT views can also expose
    // shared mappings, which are unsuitable for a host bulk operation.
    const auto end = page_range_end(address, size);
    for (std::uint64_t base = page_base(address); base < end; base += page_size) {
        if (!table->entries()[base / page_size])
            return false;
        const auto* page = find_page_locked(static_cast<std::uint32_t>(base));
        if (!page || !page->backing || page->externally_mutable_backing() ||
            page->backing->shared_write_tracking_enabled())
            return false;
    }
    return true;
}

bool AddressSpace::try_write_leased_locked(
    std::uint32_t address, std::span<const std::byte> bytes)
{
    const auto base = page_base(address);
    const auto offset = address - base;
    if (exclusive_write_observer_ ||
        !owns_exclusive_access() || !jit_write_page_table_enabled_ ||
        bytes.empty() || bytes.size() > page_size - offset)
        return false;

    // Unlike a raw JIT store we can notify the native mirror. Keep all
    // other translation, protection, COW and reservation checks intact.
    const auto index = base / page_size;
    auto* page = find_page_locked(base);
    if (!allows_direct_write_locked(base, page,
            page_permission_locked(index), vm_translation_locked(index), false) ||
        page->externally_mutable_backing() ||
        page->backing.use_count() != 1 || page->backing->file_backed() ||
        page->backing->has_immutable_bytes())
        return false;
    std::memcpy(page->backing->writable_bytes().data() + offset,
        bytes.data(), bytes.size());
    mark_shared_backing_written_locked(*page, offset, bytes.size());
    mark_scalar_written_locked(address, bytes.size(), *page);
    return true;
}

bool AddressSpace::try_direct_preceding_store_locked(const CopyInOperation& store)
{
    if (store.data.empty())
        return true;
    const auto offset = store.address & (page_size - 1U);
    if (store.data.size() > page_size - offset ||
        !direct_private_data_range_locked(
            store.address, store.data.size(), MemoryPermission::Write))
        return false;
    const auto* page = find_page_locked(store.address);
    std::memmove(page->backing->writable_bytes().data() + offset,
        store.data.data(), store.data.size());
    return true;
}

bool AddressSpace::try_move_private_data(std::uint32_t destination,
    std::uint32_t source, std::uint32_t size,
    const CopyInOperation& preceding_store)
{
    auto lock = write_lock();
    if (!direct_private_data_range_locked(source, size, MemoryPermission::Read) ||
        !direct_private_data_range_locked(
            destination, size, MemoryPermission::Write) ||
        !try_direct_preceding_store_locked(preceding_store))
        return false;

    // Limit each memmove to one source and destination page. Advance in
    // guest address order so overlap across page boundaries behaves like
    // a single memmove, even when the host pages are elsewhere in memory.
    const bool backward = source < destination && destination - source < size;
    for (auto remaining = size; remaining != 0U;) {
        const auto cursor = backward ? remaining - 1U : size - remaining;
        const auto source_offset = (source + cursor) & (page_size - 1U);
        const auto destination_offset = (destination + cursor) & (page_size - 1U);
        const auto chunk = backward
                               ? std::min({ remaining, source_offset + 1U,
                                     destination_offset + 1U })
                               : std::min({ remaining, page_size - source_offset,
                                     page_size - destination_offset });
        const auto offset = backward ? remaining - chunk : cursor;
        const auto from = source + offset;
        const auto to = destination + offset;
        const auto* source_page = find_page_locked(from);
        const auto* destination_page = find_page_locked(to);
        std::memmove(destination_page->backing->writable_bytes().data() +
                (to & (page_size - 1U)),
            source_page->backing->bytes().data() + (from & (page_size - 1U)),
            chunk);
        remaining -= chunk;
    }
    return true;
}

bool AddressSpace::try_fill_private_data(std::uint32_t destination,
    std::byte value, std::uint32_t size,
    const CopyInOperation& preceding_store)
{
    auto lock = write_lock();
    if (!direct_private_data_range_locked(
            destination, size, MemoryPermission::Write) ||
        !try_direct_preceding_store_locked(preceding_store))
        return false;

    for (auto remaining = size; remaining != 0U;) {
        const auto address = destination + (size - remaining);
        const auto offset = address & (page_size - 1U);
        const auto chunk = std::min(remaining, page_size - offset);
        const auto* page = find_page_locked(address);
        std::memset(page->backing->writable_bytes().data() + offset,
            std::to_integer<int>(value), chunk);
        remaining -= chunk;
    }
    return true;
}

bool AddressSpace::copy_in_batch_locked(
    std::span<const CopyInOperation> operations, bool guest_write)
{
    if (operations.empty())
        return true;
    const bool collect_stats = performance_counters().enabled();
    if (collect_stats) {
        write_batch_calls.fetch_add(1, std::memory_order_relaxed);
        write_batch_operations.fetch_add(
            operations.size(), std::memory_order_relaxed);
    }
    const auto inaccessible = [collect_stats] {
        if (collect_stats)
            write_batch_failures.fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    const auto access = guest_write ? MemoryPermission::Write : MemoryPermission::None;

    // Small host-to-guest spans commonly stay on one page. Preserve the same
    // copy-on-write, reservation and generation updates without allocating
    // vectors and sorting a one-element page set for each scanline.
    if (operations.size() == 1U) {
        const auto& operation = operations.front();
        const auto offset = operation.address & (page_size - 1U);
        if (operation.data.empty())
            return true;
        if (operation.data.size() <= page_size - offset) {
            // Host initialization only requires a mapping. Guest stores
            // also fault in write permission before resolving COW.
            if (!prepare_page_access_locked(operation.address / page_size, access,
                    guest_write ? TaskVmEvents::current() : nullptr))
                return inaccessible();
            auto* initialized = ensure_page_locked(operation.address);
            if (!initialized)
                return false;
            auto& page = *initialized;
            auto& backing = writable_backing_locked(operation.address, page, nullptr, guest_write);
            auto instruction_write =
                backing.lock_instruction_write(page.shared_writable);
            std::copy(operation.data.begin(), operation.data.end(),
                backing.writable_bytes().begin() + offset);
            mark_shared_backing_written_locked(
                page, offset, operation.data.size());
            refresh_jit_page_locked(operation.address, JitPageRefresh::All, &page);
            if (guard_storage_)
                mark_written_locked(operation.address, operation.data.size());
            else
                mark_scalar_written_locked(operation.address, operation.data.size(), page);
            if (collect_stats)
                write_touched_pages.fetch_add(1U, std::memory_order_relaxed);
            return true;
        }
    }

    for (const auto& operation : operations) {
        if (guest_write)
            account_vm_access_locked(operation.address, operation.data.size(), access);
        if (operation.data.size() > std::numeric_limits<std::uint32_t>::max() ||
            !range_accessible_locked(operation.address, operation.data.size(), access))
            return inaccessible();
    }

    const auto copy_operation = [&](const CopyInOperation& operation, auto touched) {
        std::size_t copied = 0;
        while (copied < operation.data.size()) {
            const auto current =
                operation.address + static_cast<std::uint32_t>(copied);
            auto* initialized = ensure_page_locked(current);
            if (!initialized)
                return false;
            auto& page = *initialized;
            const auto offset = current & (page_size - 1U);
            const auto chunk = std::min<std::size_t>(
                page_size - offset, operation.data.size() - copied);
            // A later page-in may fail before the batch notification.
            if (page.file_cached && guard_storage_)
                immutable_change_locked(page_base(current), std::uint64_t{current} + chunk, true);
            auto& backing = writable_backing_locked(current, page, nullptr, guest_write);
            auto instruction_write =
                backing.lock_instruction_write(page.shared_writable);
            std::copy_n(
                operation.data.begin() + static_cast<std::ptrdiff_t>(copied),
                chunk, backing.writable_bytes().begin() + offset);
            mark_shared_backing_written_locked(page, offset, chunk);
            touched(page_base(current));
            copied += chunk;
        }
        return true;
    };

    // A single contiguous write already visits each page in order once.
    if (operations.size() == 1U) {
        const auto& operation = operations.front();
        if (!copy_operation(operation, [](std::uint32_t) {}))
            return false;
        const auto first = page_base(operation.address);
        const auto end = page_range_end(operation.address, operation.data.size());
        if (collect_stats)
            write_touched_pages.fetch_add((end - first) / page_size, std::memory_order_relaxed);
        for (std::uint64_t base = first; base < end; base += page_size)
            refresh_jit_page_locked(static_cast<std::uint32_t>(base));
        mark_written_locked(operation.address, operation.data.size());
        return true;
    }

    // Small scatter writes (including the initial stack) often all hit
    // one page. Keep each write notification, but refresh each page once.
    boost::container::small_vector<std::uint32_t, 8> touched_pages;
    boost::container::small_vector<WrittenRange, 16> written_ranges;
    written_ranges.reserve(operations.size());
    bool ordered = true;
    for (const auto& operation : operations) {
        if (operation.data.empty())
            continue;
        written_ranges.push_back(WrittenRange { operation.address,
            static_cast<std::uint32_t>(operation.data.size()) });
        if (!copy_operation(operation, [&](std::uint32_t base) {
                if (!touched_pages.empty()) {
                    if (touched_pages.back() == base)
                        return;
                    ordered &= touched_pages.back() < base;
                }
                touched_pages.push_back(base);
            }))
            return false;
    }
    if (!ordered) {
        std::sort(touched_pages.begin(), touched_pages.end());
        touched_pages.erase(std::unique(touched_pages.begin(), touched_pages.end()),
            touched_pages.end());
    }
    if (collect_stats)
        write_touched_pages.fetch_add(
            touched_pages.size(), std::memory_order_relaxed);
    for (const auto page_address : touched_pages)
        refresh_jit_page_locked(page_address);
    mark_written_batch_locked({ written_ranges.data(), written_ranges.size() });
    return true;
}

bool AddressSpace::copy_out(
    std::uint32_t address, std::span<std::byte> data) const
{
    if (data.empty())
        return true;
    const auto offset = address & (page_size - 1U);
    const bool single = data.size() <= page_size - offset;
    if (!single && range_overflows(address, data.size()))
        return false;
    // read_lock holds the same exclusive gate as write_lock. Keep the
    // validated mappings stable through page-in and the final byte copy.
    auto lock = read_lock();
    auto* memory = const_cast<AddressSpace*>(this);
    if (single) {
        if (!memory->prepare_page_access_locked(address / page_size,
                MemoryPermission::Read, TaskVmEvents::current()))
            return false;
        if (const auto* page = resolve_page_locked(address); page && page->backing) {
            copy_backed_bytes(*page, offset, data);
            return true;
        }
        if (!find_file_mapping_locked(address)) {
            std::ranges::fill(data, std::byte {});
            return true;
        }
        const auto* page = [&] {
            const PerformanceLatencyScope timing { PerfLatencyKind::VmFileFault };
            return memory->ensure_page_locked(address);
        }();
        if (!page || !page->backing)
            return false;
        copy_backed_bytes(*page, offset, data);
        return true;
    } else {
        memory->account_vm_access_locked(address, data.size(), MemoryPermission::Read);
        if (!range_accessible_locked(address, data.size(), MemoryPermission::Read))
            return false;
        if (range_needs_file_fault_locked(address, data.size()) &&
            !memory->fault_file_pages_locked(address, data.size()))
            return false;
    }
    copy_resident_bytes_locked(address, data);
    return true;
}

bool AddressSpace::private_anonymous_range(std::uint32_t address, std::uint32_t size) const
{
    if (!size || range_overflows(address, size))
        return false;
    // This classification only reads mapping and backing metadata. It does
    // not inspect guest bytes or revoke direct pointers in other JIT lanes.
    auto lock = metadata_lock();
    return private_anonymous_range_locked(page_base(address), std::uint64_t { address } + size);
}

bool AddressSpace::writable_private_data_range(std::uint32_t address, std::uint32_t size) const
{
    if (!size || range_overflows(address, size))
        return false;
    const auto end = std::uint64_t { address } + size;
    const auto first = page_base(address);
    auto lock = metadata_lock();
    // The scalar permission index mirrors the VM map's page-rounded rights.
    // For larger buffers check coverage and both rights in one interval walk.
    if (end - first <= page_size) {
        constexpr auto required = mapped_page_flag | permission_bits(MemoryPermission::Write);
        constexpr auto mask = required | permission_bits(MemoryPermission::Execute);
        if ((page_permission_locked(first / page_size) & mask) != required)
            return false;
    } else if (!vm_map_.writable_data(first, end)) {
        return false;
    }
    return private_anonymous_range_locked(first, end);
}

bool AddressSpace::private_anonymous_range_locked(std::uint32_t first, std::uint64_t end) const
{
    // Include unfaulted file pages. The first containing or following
    // interval also leaves a reusable hint for repeated stack probes.
    const auto file = file_mapping_at_or_after_locked(first);
    if (file != file_mappings_.end() && file->first < end)
        return false;
    const auto is_private = [](std::uint32_t, const Page& page) {
        return !page.externally_mutable_backing() && !page.file_cached &&
            (!page.backing || !page.backing->file_backed());
    };
    if (end - first <= page_size) {
        const auto* page = find_page_locked(first);
        return !page || is_private(first, *page);
    }
    return all_resident_pages_locked(first, end, is_private);
}

std::optional<std::string> AddressSpace::read_resident_c_string(
    std::uint32_t address, std::size_t max_bytes) const
{
    auto lock = read_lock();
    std::string result;
    while (result.size() < max_bytes) {
        const auto offset = address & (page_size - 1U);
        const auto chunk = std::min<std::size_t>(page_size - offset, max_bytes - result.size());
        const auto* page = find_page_locked(address);
        if (!page || !page->backing || !range_accessible_locked(address, chunk, MemoryPermission::Read) ||
            range_needs_file_fault_locked(address, chunk))
            return std::nullopt;
        const auto physical = page->backing->try_lock_instruction_read();
        if (!physical)
            return std::nullopt;
        const auto* start = reinterpret_cast<const char*>(page->backing->bytes().data() + offset);
        const auto* end = static_cast<const char*>(std::memchr(start, 0, chunk));
        const auto length = end ? static_cast<std::size_t>(end - start) : chunk;
        const_cast<AddressSpace*>(this)->account_vm_access_locked(
            address, length + (end ? 1U : 0U), MemoryPermission::Read);
        result.append(start, length);
        if (end)
            return result;
        if (chunk > UINT32_MAX - address)
            break;
        address += static_cast<std::uint32_t>(chunk);
    }
    return std::nullopt;
}

std::optional<std::uint32_t> AddressSpace::read_resident_u32(std::uint32_t address) const
{
    auto lock = read_lock();
    if (range_overflows(address, 4) || !range_accessible_locked(address, 4, MemoryPermission::Read) ||
        range_needs_file_fault_locked(address, 4))
        return std::nullopt;
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4;) {
        const auto* page = find_page_locked(address + i);
        if (!page || !page->backing)
            return std::nullopt;
        const auto physical = page->backing->try_lock_instruction_read();
        if (!physical)
            return std::nullopt;
        auto offset = (address + i) & (page_size - 1U);
        do {
            value |= std::to_integer<std::uint32_t>(page->backing->bytes()[offset++]) << (8U * i);
        } while (++i < 4 && offset < page_size);
    }
    const_cast<AddressSpace*>(this)->account_vm_access_locked(address, 4, MemoryPermission::Read);
    return value;
}

bool AddressSpace::matches_resident_bytes(
    std::uint32_t address, std::span<const std::byte> expected) const
{
    return matches_resident_bytes_impl(address, expected, false);
}

bool AddressSpace::matches_private_resident_bytes(
    std::uint32_t address, std::span<const std::byte> expected) const
{
    return matches_resident_bytes_impl(address, expected, true);
}

bool AddressSpace::matches_resident_bytes_impl(std::uint32_t address,
    std::span<const std::byte> expected, bool require_private) const
{
    if (expected.empty() || range_overflows(address, expected.size()))
        return false;
    auto lock = read_lock();
    if (!range_accessible_locked(address, expected.size(), MemoryPermission::Read) ||
        range_needs_file_fault_locked(address, expected.size()))
        return false;
    const_cast<AddressSpace*>(this)->account_vm_access_locked(
        address, expected.size(), MemoryPermission::Read);
    while (!expected.empty()) {
        const auto* page = find_page_locked(address);
        if (!page || !page->backing)
            return false;
        if (require_private && (page->file_cached || page->externally_mutable_backing() ||
                page->backing->shared_write_tracking_enabled() || page->instructions))
            return false;
        const auto offset = address & (page_size - 1U);
        const auto chunk = std::min<std::size_t>(page_size - offset, expected.size());
        const auto backing_read = page->backing->lock_instruction_read(
            page->externally_mutable_backing());
        if (std::memcmp(page->backing->bytes().data() + offset, expected.data(), chunk) != 0)
            return false;
        expected = expected.subspan(chunk);
        address += static_cast<std::uint32_t>(chunk);
    }
    return true;
}

void AddressSpace::copy_resident_bytes_locked(
    std::uint32_t address, std::span<std::byte> data) const
{
    while (!data.empty()) {
        const auto* page = resolve_page_locked(address);
        const auto offset = address & (page_size - 1U);
        const auto chunk = std::min<std::size_t>(page_size - offset, data.size());
        if (page && page->backing)
            copy_backed_bytes(*page, offset, data.first(chunk));
        else
            std::fill_n(data.begin(), chunk, std::byte { });
        data = data.subspan(chunk);
        address += static_cast<std::uint32_t>(chunk);
    }
}

bool AddressSpace::map_file(std::uint32_t address, std::uint32_t size,
    MemoryPermission permissions, const std::filesystem::path& path,
    std::uint64_t file_offset,
    std::optional<GuestFileGeneration> expected_generation,
    std::optional<ContentIdentity> expected_content_identity,
    std::shared_ptr<const std::vector<std::byte>> immutable_snapshot,
    std::shared_ptr<const ImmutableFileView> immutable_file_view,
    FileMappingBatchContext* batch_context, VmMappingAttributes attributes)
{
    if (size == 0 || range_overflows(address, size) ||
        address % page_size != 0 || file_offset % page_size != 0) {
        return false;
    }
    const auto backing = file_page_cache_->open_mapping(path, file_offset, size,
        std::move(expected_generation), std::move(expected_content_identity),
        std::move(immutable_snapshot), std::move(immutable_file_view),
        batch_context ? batch_context->backing
                      : std::shared_ptr<const GuestFileBacking> { });
    if (!backing)
        return false;

    if (!map_file_backing(address, size, permissions, *backing,
            file_page_cache_, PageMappingMode::CopyOnWrite, attributes))
        return false;
    if (batch_context && !batch_context->backing)
        batch_context->backing = *backing;
    return true;
}

bool AddressSpace::install_immutable_patched_pages(std::uint32_t base,
    const ImmutableFileView& source, std::uint64_t offset,
    const std::shared_ptr<GuestFileBacking>& atlas, std::uint32_t page_index,
    std::uint32_t count)
{
    const auto size = std::uint64_t { count } * page_size;
    const auto end = base + size;
    if (!count || base % page_size || offset % page_size || end > UINT32_MAX ||
        !atlas || !atlas->immutable_file_view ||
        (std::uint64_t { page_index } + count) * page_size > atlas->immutable_file_view->size() ||
        offset > source.size() || size > source.size() - offset)
        return false;
    auto lock = write_lock();
    const auto entry = file_mapping_at_or_after_locked(base);
    if (entry == file_mappings_.end() || entry->first > base)
        return false;
    const auto& mapping = entry->second;
    if (mapping.end < end || mapping.mode != PageMappingMode::CopyOnWrite ||
        mapping.needs_copy || mapping.transform || !mapping.backing ||
        mapping.backing->immutable_file_view.get() != &source ||
        offset + size > mapping.backing->end_offset ||
        mapping.file_offset + (base - entry->first) != offset)
        return false;

    for (auto va = base; va < end; va += page_size) {
        if ((page_permission_locked(va / page_size) & 7U) != 5U ||
            (native_release_store_ && page_base(native_release_store_->entry) == va))
            return false;
        if (count == 1) {
            const auto existing = atlas_pages_.find(va);
            if (existing != atlas_pages_.end())
                return existing->second.view == atlas->immutable_file_view &&
                    existing->second.page_index == page_index;
        }
        const auto* page = find_page_locked(va);
        if (page && (page->instructions || page->write_generation || page->shared_writable ||
                page->copy_may_observe_shared || page->file_writeback_capable ||
                (page->backing && (!page->file_cached ||
                    page->backing->bytes().data() != source.bytes().data() + offset + (va - base)))))
            return false;
    }
    ensure_unique_page_map_locked();
    immutable_change_locked(base, end, true);
    for (auto va = base; va < end; va += page_size, ++page_index) {
        const auto position = std::uint64_t { page_index } * page_size;
        const auto& view = atlas->immutable_file_view;
        auto backing = std::make_shared<GuestPageBacking>(GuestPageBacking::BorrowedBytes {
            view->range(position, page_size).first<page_size>(), atlas, position });
        auto* resident = find_page_locked(va);
        auto& page = resident ? *resident : *insert_page_locked(va);
        if (!page.backing)
            record_resident_page_locked();
        note_canonical_page_change_locked(va);
        page.backing = std::move(backing);
        page.file_cached = page.copy_on_write_possible = true;
        atlas_pages_.insert_or_assign(va, AtlasPageOverride { view, page_index });
        refresh_jit_page_locked(va);
    }
    mark_written_locked(base, static_cast<std::size_t>(size));
    return true;
}

bool AddressSpace::map_file_backing(std::uint32_t address, std::uint32_t size,
    MemoryPermission permissions, std::shared_ptr<GuestFileBacking> backing,
    std::shared_ptr<FilePageCache> cache, PageMappingMode mode,
    VmMappingAttributes attributes, std::shared_ptr<VmPurgableObject> purgable)
{
    const PerformanceLatencyScope timing { PerfLatencyKind::VmFileMap };
    if (!backing || !cache || size == 0 || range_overflows(address, size) ||
        address % page_size != 0 || backing->first_offset % page_size != 0 ||
        backing->end_offset <= backing->first_offset ||
        (static_cast<std::uint64_t>(size) - 1U) / page_size >
            (backing->end_offset - backing->first_offset - 1U) / page_size ||
        (mode != PageMappingMode::CopyOnWrite &&
            (backing->immutable_snapshot || backing->immutable_file_view)))
        return false;
    // Resolve the actual guest-selected generation and acquire its immutable
    // views outside the VM transaction. Never reopen a cache by pathname.
    std::shared_ptr<const DyldSharedCache> generation;
    if (immutable_cache_ && backing->immutable_file_view) {
        generation = DyldSharedCache::generation_for_view(*backing->immutable_file_view);
        if (generation) {
            std::lock_guard publish{immutable_cache_->mutex};
            if (!immutable_cache_->domain) {
                auto domain = std::make_shared<const SharedImmutableCodeDomain>(*generation);
                const auto words = (domain->page_count + 63) / 64;
                immutable_cache_->global_excluded_pages = SharedImmutableCodeCache::Bitmap(words);
                immutable_cache_->published_pages = SharedImmutableCodeCache::Bitmap(words);
                immutable_cache_->generation = generation;
                immutable_cache_->domain = std::move(domain);
            }
        }
    }
    auto lock = write_lock();
    const auto end = page_range_end(address, size);
    if (vm_map_.overlaps(address, end) ||
        !admit_native_mapping_locked(address, end))
        return false;
    invalidate_mapping_leases_locked(address, end);
    const auto file_offset = backing->first_offset;
    // A private view of a live named object observes shared writes until
    // its first store. Use the same alias accounting as VM_PROT_COPY.
    const bool shadow = backing->shared_anonymous_pages && mode == PageMappingMode::CopyOnWrite;
    if (shadow)
        mode = PageMappingMode::Shared;
    const auto [mapping, inserted] = file_mappings_.emplace(address,
        FileMapping { end, file_offset, std::move(backing), std::move(cache), mode, shadow });
    if (!inserted)
        return false;
    file_mapping_hint_ = file_mappings_.end();
    if (mapping->second.needs_pager()) {
        const auto span = pager_span_.load(std::memory_order_relaxed);
        pager_span_.store({ std::min(span.first, address),
            std::max(span.last, static_cast<std::uint32_t>(end - 1U)) }, std::memory_order_release);
    }
    if (immutable_cache_)
        observe_immutable_mapping_locked(address, mapping->second, permissions, generation);
    if (mode != PageMappingMode::CopyOnWrite)
        adjust_shared_locked(shared_bucket(mapping->second.backing.get()), 1,
            !shadow && has_permission(permissions, MemoryPermission::Write));
    vm_map_.map_or(address, end, permissions, attributes, std::move(purgable));
    mapped_page_count_ = vm_map_.mapped_bytes() / page_size;
    // The range has no resident pages or previous permissions to preserve.
    set_page_permissions_locked(address, end, permissions);
    if (mode == PageMappingMode::CopyOnWrite)
        note_native_range_change_locked(address, end);
    else
        invalidate_native_mirrors_locked();
    bump_executable_content_generation_locked();
    if (has_permission(permissions, MemoryPermission::Execute))
        bump_executable_code_generation_locked();
    return true;
}

bool AddressSpace::transform_file_mapping(std::uint32_t address,
    std::shared_ptr<const FilePageTransform> transform)
{
    auto lock = write_lock();
    const auto mapping = file_mappings_.find(address);
    if (mapping == file_mappings_.end() ||
        mapping->second.mode != PageMappingMode::CopyOnWrite)
        return false;
    if (has_pages_locked(address, mapping->second.end))
        return false;
    immutable_change_locked(address, mapping->second.end, true);
    note_native_range_change_locked(address, mapping->second.end);
    mapping->second.transform = std::move(transform);
    bump_executable_content_generation_locked();
    return true;
}

std::optional<std::vector<std::shared_ptr<GuestPageBacking>>>
AddressSpace::share_pages(std::uint32_t address, std::uint32_t size)
{
    if (size == 0 || address % page_size != 0 || size % page_size != 0 ||
        range_overflows(address, size)) {
        return std::nullopt;
    }

    auto lock = write_lock();
    const auto end = page_range_end(address, size);
    if (!range_accessible_locked(address, size, MemoryPermission::None))
        return std::nullopt;

    std::vector<std::shared_ptr<GuestPageBacking>> result;
    result.reserve(size / page_size);
    if (!share_pages_locked(address, end, &result))
        return std::nullopt;
    return result;
}

bool AddressSpace::share_pages_locked(std::uint32_t address, std::uint64_t end,
    std::vector<std::shared_ptr<GuestPageBacking>>* output)
{
    const bool shared_page_map = pages_->shared.load(std::memory_order_acquire);
    for (std::uint64_t base = address; base < end; base += page_size) {
        if (!ensure_page_locked(static_cast<std::uint32_t>(base)))
            return false;
    }
    immutable_change_locked(address, end, true);
    note_canonical_range_change_locked(address, end);
    const auto initial_tracking_epoch =
        GuestPageBacking::shared_write_tracking_epoch();
    std::size_t tracking_transitions = 0;
    bool has_tracked_shared_backing = false;
    bool tracked_backing_may_have_aliases = false;
    SharedPageGroup group;
    for (std::uint64_t base = address; base < end; base += page_size) {
        auto& page = *find_page_locked(static_cast<std::uint32_t>(base));
        if (page.copy_may_observe_shared)
            adjust_shared_locked(shared_bucket(page), -1, 0);
        if (!page.backing) {
            page.backing = std::make_shared<GuestPageBacking>();
            record_resident_page_locked();
        } else if (page.backing->native_slot() || page.needs_private_copy()) {
            page.backing = copy_page_backing(page);
        }
        page.file_cached = false;
        atlas_pages_.erase(static_cast<std::uint32_t>(base));
        group.attach(*page.backing);
        if (!page.shared_writable)
            adjust_shared_locked(shared_bucket(page), 1, writable_page_locked(static_cast<std::uint32_t>(base)));
        page.shared_writable = true;
        page.copy_may_observe_shared = false;
        if (page.instructions)
            mark_written_locked(static_cast<std::uint32_t>(base), page_size);
        page.copy_on_write_possible = false;
        if (tracks_write_locked(static_cast<std::uint32_t>(base), page_size)) {
            // A private page has no other virtual alias whose direct JIT write
            // entry can become stale. refresh_jit_page_locked below handles
            // this mapping directly; retain the full scan only for genuinely
            // shared backings or a concurrently published tracking transition.
            tracked_backing_may_have_aliases |= page.backing.use_count() != 1;
            if (page.backing->enable_shared_write_tracking())
                ++tracking_transitions;
            has_tracked_shared_backing = true;
        }
        refresh_jit_page_locked(static_cast<std::uint32_t>(base));
        if (output)
            output->push_back(page.backing);
    }
    if (has_tracked_shared_backing) {
        finish_shared_write_tracking_locked(initial_tracking_epoch,
            tracking_transitions, tracked_backing_may_have_aliases);
    }
    // A tracking transition on an aliased backing can change the native
    // eligibility of a view outside this interval. Keep the full fallback
    // for that case and for a concurrent transition in another task.
    if ((tracking_transitions && tracked_backing_may_have_aliases) ||
        GuestPageBacking::shared_write_tracking_epoch() !=
            initial_tracking_epoch + tracking_transitions) {
        invalidate_native_mirrors_locked();
    } else {
        // A canonical backing is detached before export. Its old address
        // was marked above. Only a page-map split can acquire backing
        // references outside this range on the local tracking path.
        if (shared_page_map)
            invalidate_canonical_validation_locked();
        note_native_range_change_locked(address, end);
    }
    bump_executable_content_generation_locked();
    if (vm_map_.overlaps(address, end, MemoryPermission::Execute))
        bump_executable_code_generation_locked();
    return true;
}

std::optional<AddressSpace::SharedMapping> AddressSpace::snapshot_mapping(
    std::uint32_t address, std::uint32_t size)
{
    if (!size || (address | size) % page_size || range_overflows(address, size))
        return std::nullopt;
    auto lock = write_lock();
    const auto end = std::uint64_t { address } + size;
    SharedMapping result;
    for (std::uint64_t cursor = address; cursor < end;) {
        auto region = vm_map_.cached_region_at_or_after(static_cast<std::uint32_t>(cursor));
        if (!region || region->address > cursor)
            return std::nullopt;
        cursor = std::min(region->end, end);
        region->address = static_cast<std::uint32_t>(
            std::max(region->address, address) - address);
        region->end = cursor - address;
        region->purgable.reset();
        result.permissions = static_cast<MemoryPermission>(
            permission_bits(result.permissions) & permission_bits(region->permissions));
        result.maximum_permissions = static_cast<MemoryPermission>(
            permission_bits(result.maximum_permissions) & permission_bits(region->maximum_permissions));
        result.regions.push_back(*region);
    }

    // A missing anonymous page is already a frozen zero page. Resolve file
    // faults before revoking writes, as a failed fault must not expose holes.
    result.pages.resize(size / page_size);
    if (range_needs_file_fault_locked(address, size) &&
        !fault_file_pages_locked(address, size))
        return std::nullopt;
    if (!has_pages_locked(address, end))
        return result;
    ensure_unique_page_map_locked();
    SurfaceCpuAccessSet surfaces;
    restore_cold_range_locked(address, end);
    const bool captured = all_resident_pages_locked(address, end,
        [&](std::uint32_t base, Page& page) {
            if (!page.backing)
                return true;
            auto& snapshot = result.pages[(base - address) / page_size];
            // Other writers cannot be revoked by this map's gate. Preserve
            // their shared identity and isolate just those bytes now.
            if (page.externally_mutable_backing() || page.backing->surface_tracker() ||
                page.backing->shared_identity_published_.load(std::memory_order_relaxed) ||
                page.backing->reservation_granules_.load(std::memory_order_acquire)) {
                if (!surfaces.acquire(page.backing->surface_publication_gate()))
                    return false;
                snapshot = copy_page_backing(page);
                return true;
            }
            snapshot = page.backing;
            snapshot->mark_copy_on_write_shared();
            page.copy_on_write_possible = true;
            trim_vm_translations_locked(base, std::uint64_t { base } + page_size,
                permission_bits(MemoryPermission::Read | MemoryPermission::Execute));
            refresh_jit_page_locked(base, JitPageRefresh::All, &page);
            note_native_page_change_locked(base);
            return true;
        });
    if (!captured)
        return std::nullopt;
    return result;
}

namespace {
    // Mach's page vector is sliced before it reaches the mapper. A null
    // shared_ptr with a typed control block carries the sparse pager and
    // absolute offset through arbitrary slices without a global registry.
    struct NamedMemory {
        std::shared_ptr<SharedAnonymousPages> pages = std::make_shared<SharedAnonymousPages>();
        std::shared_ptr<GuestFileIoState> identity = std::make_shared<GuestFileIoState>();
        std::shared_ptr<VmPurgableObject> purgable;
    };
    struct NamedPageSlot {
        std::shared_ptr<NamedMemory> object;
        std::uint32_t offset;
        void operator()(GuestPageBacking*) const noexcept {}
    };
}

std::vector<std::shared_ptr<GuestPageBacking>> AddressSpace::named_memory_pages(
    std::uint32_t size, const std::shared_ptr<VmPurgableObject>& purgable)
{
    auto object = std::make_shared<NamedMemory>();
    object->purgable = purgable;
    std::vector<std::shared_ptr<GuestPageBacking>> slots;
    slots.reserve(size / page_size);
    for (std::uint32_t i = 0; i < size / page_size; ++i)
        slots.emplace_back(nullptr, NamedPageSlot { object, i * page_size });
    return slots;
}

bool AddressSpace::map_page_backings(std::uint32_t address, std::uint32_t size,
    MemoryPermission permissions,
    std::span<const std::shared_ptr<GuestPageBacking>> backings,
    PageMappingMode mode, std::uint64_t* mapping_lease_token,
    VmMappingAttributes attributes)
{
    if (!backings.empty() && !backings.front()) {
        const auto* first = std::get_deleter<NamedPageSlot>(backings.front());
        if (mapping_lease_token)
            *mapping_lease_token = 0;
        if (!first || mapping_lease_token || size % page_size ||
            backings.size() != size / page_size ||
            (mode != PageMappingMode::Shared && mode != PageMappingMode::CopyOnWrite))
            return false;
        for (std::size_t i = 1; i < backings.size(); ++i) {
            const auto* slot = std::get_deleter<NamedPageSlot>(backings[i]);
            if (!slot || slot->object != first->object ||
                slot->offset != first->offset + i * page_size)
                return false;
        }
        auto file = std::make_shared<GuestFileBacking>(std::filesystem::path {},
            first->offset, std::uint64_t { first->offset } + size);
        file->shared_anonymous_pages = first->object->pages;
        file->object_identity = first->object->identity;
        return map_file_backing(address, size, permissions, std::move(file),
            file_page_cache_, mode, attributes,
            mode == PageMappingMode::Shared ? first->object->purgable : nullptr);
    }
    const MappingRegion region { 0U, size, permissions, attributes.inheritance,
        attributes.maximum_permissions };
    return map_page_ranges(address, size, backings,
        std::span<const MappingRegion> { &region, 1 }, mode,
        attributes.inheritance, mapping_lease_token);
}

bool AddressSpace::map_page_ranges(std::uint32_t address, std::uint32_t size,
    std::span<const std::shared_ptr<GuestPageBacking>> backings,
    std::span<const MappingRegion> regions, PageMappingMode mode,
    VmInheritance inheritance, std::uint64_t* mapping_lease_token)
{
    if (mapping_lease_token)
        *mapping_lease_token = 0;
    if (size == 0 || address % page_size != 0 || size % page_size != 0 ||
        range_overflows(address, size) || backings.size() != size / page_size ||
        std::any_of(backings.begin(), backings.end(),
            [mode](const auto& backing) {
                if (mode == PageMappingMode::Snapshot)
                    return false;
                return !backing || (mode != PageMappingMode::CopyOnWrite &&
                    backing->has_immutable_bytes());
            })) {
        return false;
    }

    std::uint64_t covered = 0;
    for (const auto& region : regions) {
        if (region.address != covered || region.end <= covered ||
            region.end > size || region.end % page_size != 0)
            return false;
        covered = region.end;
    }
    if (covered != size)
        return false;

    auto lock = write_lock();
    const auto end = page_range_end(address, size);
    if (vm_map_.overlaps(address, end) || !admit_native_mapping_locked(address, end))
        return false;
    SurfaceCpuAccessSet surface_access;
    for (const auto& backing : backings) {
        if (backing && !surface_access.acquire(backing->surface_publication_gate()))
            return false;
    }
    invalidate_mapping_leases_locked(address, end);
    immutable_change_locked(address, end, true);
    const bool shared_writable = mode == PageMappingMode::Shared || mode == PageMappingMode::SharedFile;
    const auto initial_tracking_epoch =
        GuestPageBacking::shared_write_tracking_epoch();
    std::size_t tracking_transitions = 0;
    bool check_all_canonical = pages_->shared.load(std::memory_order_acquire);
    if (has_pages_locked(address, end))
        return false;
    if (check_all_canonical)
        detach_page_map_locked();
    // An imported COW view can still observe writes through the owner's
    // shared mapping before detaching. Borrowed immutable bytes are the only
    // imported backing that cannot become writable through another mapping.
    bool has_tracked_shared_backing = false;
    SharedPageGroup group;
    auto region = regions.begin();
    for (std::size_t index = 0; index < backings.size(); ++index) {
        if (!backings[index]) // Unmaterialized snapshot page.
            continue;
        const auto offset = static_cast<std::uint32_t>(index * page_size);
        while (offset >= region->end)
            ++region;
        const auto permissions = region->permissions;
        const auto base = address + offset;
        if (backings[index]->native_slot()) {
            imported_native_slots_ = true;
            check_all_canonical = true;
        }
        const auto file_writeback_capable =
            mode == PageMappingMode::SharedFile &&
            backings[index]->file_backed();
        const auto file_writeback =
            file_writeback_capable &&
            has_permission(permissions, MemoryPermission::Write);
        // ARM32 can read an imported backing without ARM64 observation hooks,
        // including before the first write to a copy-on-write mapping.
        if (auto* tracker = backings[index]->surface_tracker())
            tracker->disable();
        auto& page = *insert_page_locked(base);
        page.backing = backings[index];
        page.file_cached = page.backing->has_immutable_bytes();
        page.shared_writable = shared_writable;
        page.file_writeback_capable = file_writeback_capable;
        page.file_writeback = file_writeback;
        page.copy_on_write_possible = mode == PageMappingMode::CopyOnWrite ||
            (mode == PageMappingMode::Snapshot && page.backing->copy_on_write_shared());
        page.copy_may_observe_shared = mode == PageMappingMode::CopyOnWrite && !page.file_cached;
        record_resident_page_locked();
        if (page.writable_alias()) {
            group.attach(*page.backing);
            adjust_shared_locked(shared_bucket(page), 1,
                shared_writable && has_permission(permissions, MemoryPermission::Write));
        }
        if (shared_writable && tracks_write_locked(base, page_size)) {
            if (page.backing->enable_shared_write_tracking())
                ++tracking_transitions;
            has_tracked_shared_backing = true;
        }
    }
    for (const auto& mapped_region : regions) {
        const auto first = address + mapped_region.address;
        const auto region_end = std::uint64_t { address } + mapped_region.end;
        vm_map_.map_or(first, region_end, mapped_region.permissions,
            { mapped_region.maximum_permissions, inheritance });
        add_page_permissions_locked(first, region_end, mapped_region.permissions);
    }
    mapped_page_count_ = vm_map_.mapped_bytes() / page_size;
    if (has_tracked_shared_backing) {
        // Imported backings are supplied by an existing shared object and can
        // already have aliases in this task.
        finish_shared_write_tracking_locked(
            initial_tracking_epoch, tracking_transitions, true);
    }
    refresh_jit_page_range_locked(address, end);
    // A vacant interval cannot replace a direct mapping. Importing an
    // ordinary backing cannot add an owner to a canonical backing outside
    // it. Retain full validation for page-map splits and slot imports.
    if (tracking_transitions ||
        GuestPageBacking::shared_write_tracking_epoch() != initial_tracking_epoch) {
        invalidate_native_mirrors_locked();
    } else {
        if (check_all_canonical)
            invalidate_canonical_validation_locked();
        note_native_range_change_locked(address, end);
    }
    bump_executable_content_generation_locked();
    if (vm_map_.overlaps(address, end, MemoryPermission::Execute))
        bump_executable_code_generation_locked();
    if (mapping_lease_token)
        *mapping_lease_token = create_mapping_lease_locked(address, end);
    return true;
}

std::uint64_t AddressSpace::create_mapping_lease_locked(
    std::uint32_t address, std::uint64_t end)
{
    auto token = next_mapping_lease_token_++;
    while (token == 0 || mapping_leases_.contains(token))
        token = next_mapping_lease_token_++;
    mapping_leases_.emplace(token, MappingLease { address, end });
    return token;
}

std::uint64_t AddressSpace::map_anonymous_with_lease(
    std::uint32_t address, std::uint32_t size,
    std::span<const std::byte> initial_data)
{
    if (size == 0 || address % page_size != 0 || size % page_size != 0 ||
        range_overflows(address, size) || initial_data.size() > size)
        return 0;

    auto lock = write_lock();
    const auto end = page_range_end(address, size);
    if (vm_map_.overlaps(address, end))
        return 0;

    constexpr auto permissions = MemoryPermission::Read | MemoryPermission::Write;
    if (!admit_native_mapping_locked(address, end))
        return 0;
    try {
        map_range_locked(address, end, permissions, { permissions });
        const CopyInOperation operation { address, initial_data };
        if (copy_in_batch_locked({ &operation, 1U }, false))
            return create_mapping_lease_locked(address, end);
    } catch (const std::bad_alloc&) {
        // Discard partially initialized guest pages on allocation failure.
    }
    unmap_range_locked(address, end, false);
    return 0;
}

bool AddressSpace::read_mapping_lease(std::uint64_t token,
    std::uint32_t offset, std::span<std::byte> data)
{
    auto lock = read_lock();
    const auto lease = mapping_leases_.find(token);
    if (lease == mapping_leases_.end() || lease->second.observation_only)
        return false;
    const auto& range = lease->second;
    if (offset > range.end - range.begin ||
        data.size() > range.end - range.begin - offset)
        return false;
    if (data.empty())
        return true;
    const auto address = static_cast<std::uint32_t>(range.begin + offset);
    if (!range_accessible_locked(address, data.size(), MemoryPermission::Read) ||
        range_needs_file_fault_locked(address, data.size()))
        return false;
    copy_resident_bytes_locked(address, data);
    return true;
}

bool AddressSpace::unmap_mapping_lease(std::uint64_t mapping_lease_token,
    std::span<std::byte> data)
{
    if (mapping_lease_token == 0U)
        return false;
    auto lock = write_lock();
    const auto lease = mapping_leases_.find(mapping_lease_token);
    if (lease == mapping_leases_.end() || lease->second.observation_only)
        return false;
    const auto range = lease->second;
    const auto can_copy = data.empty() ||
                          (data.size() <= range.end - range.begin &&
                              range_accessible_locked(range.begin, data.size(),
                                  MemoryPermission::Read) &&
                              !range_needs_file_fault_locked(range.begin, data.size()));
    if (can_copy)
        copy_resident_bytes_locked(range.begin, data);
    mapping_leases_.erase(lease);
    invalidate_mapping_leases_locked(range.begin, range.end);
    unmap_range_locked(range.begin, range.end);
    return can_copy;
}

AddressSpace::MappingObservation AddressSpace::observe_mapping(
    std::uint32_t address, std::size_t size)
{
    if (size == 0 || range_overflows(address, size))
        return {};
    auto lock = write_lock();
    auto observation = observe_mapping_locked(address, size);
    // Observing an existing mapping never grants code-page write access.
    observation.token_ = 0;
    return observation;
}

AddressSpace::MappingObservation AddressSpace::observe_mapping_locked(
    std::uint32_t address, std::size_t size)
{
    MappingObservation result;
    if (!range_accessible_locked(address, size, MemoryPermission::None))
        return result;
    std::erase_if(mapping_leases_, [](const auto& entry) {
        return entry.second.observation_only &&
               entry.second.observation.expired();
    });
    result.live_ = std::make_shared<std::atomic_bool>(true);
    auto token = next_mapping_lease_token_++;
    while (token == 0 || mapping_leases_.contains(token))
        token = next_mapping_lease_token_++;
    mapping_leases_.emplace(
        token, MappingLease { page_base(address), page_range_end(address, size),
                   true, result.live_ });
    result.token_ = token;
    return result;
}

bool AddressSpace::write_code_page(std::uint32_t address,
    std::span<const std::byte> code, MappingObservation& owner)
{
    const auto page = page_base(address);
    const auto end = page_range_end(page, page_size);
    if (code.empty() || code.size() > end - address)
        return false;
    auto lock = write_lock();
    if (!owner.valid()) {
        // Never revive aliases in the unused tail of a revoked page.
        if (address != page || vm_map_.overlaps(page, end) ||
            !admit_native_mapping_locked(page, end))
            return false;
        constexpr auto rx = MemoryPermission::Read | MemoryPermission::Execute;
        map_range_locked(page, end, rx, { rx });
        owner = observe_mapping_locked(page, page_size);
    }
    const auto lease = mapping_leases_.find(owner.token_);
    if (lease == mapping_leases_.end() || lease->second.begin != page ||
        lease->second.end != end || lease->second.observation.lock() != owner.live_)
        return false;
    const CopyInOperation operation { address, code };
    return copy_in_batch_locked({ &operation, 1U }, false);
}

std::optional<std::vector<std::byte>> AddressSpace::read_bytes(
    std::uint32_t address, std::size_t size) const
{
    for (;;) {
        {
            auto lock = read_lock();
            const_cast<AddressSpace*>(this)->account_vm_access_locked(
                address, size, MemoryPermission::Read);
            if (!range_accessible_locked(
                    address, size, MemoryPermission::Read)) {
                return std::nullopt;
            }
            if (!range_needs_file_fault_locked(address, size)) {
                // Unmaterialized anonymous pages retain the vector's initial zeros.
                std::vector<std::byte> result(size);
                std::size_t copied = 0;
                while (copied < size) {
                    const auto current =
                        address + static_cast<std::uint32_t>(copied);
                    const auto* page = resolve_page_locked(current);
                    const auto offset = current & (page_size - 1U);
                    const auto chunk = std::min<std::size_t>(
                        page_size - offset, size - copied);
                    if (page != nullptr && page->backing) {
                        const auto backing_read = page->backing->lock_instruction_read(
                            page->externally_mutable_backing());
                        std::copy_n(page->backing->bytes().begin() + offset,
                            chunk,
                            result.begin() +
                                static_cast<std::ptrdiff_t>(copied));
                    }
                    copied += chunk;
                }
                return result;
            }
        }
        if (!const_cast<AddressSpace*>(this)->fault_file_pages(address, size)) {
            return std::nullopt;
        }
    }
}

std::optional<std::string> AddressSpace::read_c_string(
    std::uint32_t address, std::size_t maximum_size) const
{
    std::string result;
    result.reserve(std::min<std::size_t>(maximum_size, 256));
    std::size_t consumed = 0;
    while (consumed < maximum_size) {
        if (range_overflows(address, consumed + 1U))
            return std::nullopt;
        const auto current = address + static_cast<std::uint32_t>(consumed);
        bool needs_fault = false;
        {
            auto lock = read_lock();
            const_cast<AddressSpace*>(this)->account_vm_access_locked(
                current, 1, MemoryPermission::Read);
            if (!range_accessible_locked(current, 1, MemoryPermission::Read)) {
                return std::nullopt;
            }
            const auto* page = resolve_page_locked(current);
            if ((page == nullptr || !page->backing) &&
                find_file_mapping_locked(current) != nullptr) {
                needs_fault = true;
            } else {
                const auto offset = current & (page_size - 1U);
                const auto chunk = std::min<std::size_t>(
                    page_size - offset, maximum_size - consumed);
                if (page == nullptr || !page->backing)
                    return result;
                const auto backing_read = page->backing->lock_instruction_read(
                    page->externally_mutable_backing());
                const auto bytes = page->backing->bytes();
                for (std::size_t index = 0; index < chunk; ++index) {
                    const auto value = std::to_integer<char>(
                        bytes[offset + index]);
                    if (value == '\0')
                        return result;
                    result.push_back(value);
                }
                consumed += chunk;
            }
        }
        if (needs_fault &&
            !const_cast<AddressSpace*>(this)->fault_file_pages(current, 1)) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

AddressSpace::FileMappingMap::const_iterator AddressSpace::update_file_mapping_hint_locked(
    std::uint32_t address) const
{
    if (file_mappings_.empty() || address >= file_mappings_.rbegin()->second.end)
        return file_mappings_.end();
    auto entry = file_mappings_.begin();
    file_hint_begin_ = 0;
    if (address >= entry->first) {
        entry = file_mappings_.upper_bound(address);
        const auto previous = std::prev(entry);
        if (address < previous->second.end) {
            entry = previous;
            file_hint_begin_ = entry->first;
        } else {
            // The entire gap and its successor have the same answer.
            file_hint_begin_ = static_cast<std::uint32_t>(previous->second.end);
        }
    }
    file_mapping_hint_ = entry;
    return entry;
}

const AddressSpace::FileMapping* AddressSpace::find_file_mapping_locked(
    std::uint32_t address) const
{
    const auto mapping = file_mapping_at_or_after_locked(address);
    return mapping != file_mappings_.end() && mapping->first <= address ? &mapping->second : nullptr;
}

AddressSpace::Page* AddressSpace::SharedPageMap::insert(
    std::uint32_t base, std::unique_ptr<Page> page)
{
    const auto index = base / page_size;
    auto& chunk = chunks[index / pages_per_chunk];
    if (!chunk)
        chunk = std::make_unique<PageChunk>();
    const auto offset = index % pages_per_chunk;
    chunk->pages[offset] = std::move(page);
    chunk->occupied[offset / 64] |= std::uint64_t { 1 } << (offset % 64);
    return chunk->pages[offset].get();
}

void AddressSpace::SharedPageMap::erase(std::uint32_t base)
{
    const auto index = base / page_size;
    auto& chunk = chunks[index / pages_per_chunk];
    const auto offset = index % pages_per_chunk;
    chunk->pages[offset].reset();
    auto& word = chunk->occupied[offset / 64];
    word &= ~(std::uint64_t { 1 } << (offset % 64));
    if (!word && chunk->occupied == decltype(chunk->occupied) {})
        chunk.reset();
}

void AddressSpace::restore_cold_page_locked(std::uint32_t base, Page& page)
{
    // Allocate before consuming the record. Allocation or decode failure
    // leaves the authoritative bytes in the store, never a demand-zero hole.
    auto backing = std::make_shared<GuestPageBacking>();
    native_cold_pages_->restore(base, backing->writable_bytes());
    page.backing = std::move(backing);
    page.cold = false;
    if (native_cold_pages_->empty())
        native_cold_pages_.reset();
    record_resident_page_locked();
    note_native_page_change_locked(base);
    refresh_jit_page_locked(base, JitPageRefresh::All, &page);
}

void AddressSpace::restore_cold_range_locked(std::uint32_t first, std::uint64_t end)
{
    if (native_cold_pages_)
        visit_pages_locked(first, end, [&](std::uint32_t base, Page& page) {
            if (page.cold)
                restore_cold_page_locked(base, page);
        });
}

AddressSpace::Page* AddressSpace::initialize_page_locked(std::uint32_t base, Page* page)
{
    const bool inserted = !page;
    if (inserted)
        page = insert_page_locked(base);
    if (page->cold) {
        restore_cold_page_locked(base, *page);
        return page;
    }
    const auto entry = file_mapping_at_or_after_locked(base);
    if (entry != file_mappings_.end() && entry->first <= base) {
        performance_counters().record_page_miss();
        const auto& [start, mapping] = *entry;
        const auto file_offset = mapping.file_offset + (base - start);
        const auto byte_count = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            page_size, mapping.backing->end_offset - file_offset));
        if (!fault_file_page_locked(base, *page, mapping, file_offset, byte_count)) {
            if (inserted)
                pages_->erase(base);
            return nullptr;
        }
        refresh_jit_page_locked(base, JitPageRefresh::All, page);
    }
    return page;
}

bool AddressSpace::fault_file_page_locked(std::uint32_t address, Page& page,
    const FileMapping& mapping, std::uint64_t file_offset,
    std::uint32_t byte_count, std::shared_ptr<GuestPageBacking> backing)
{
    const bool shared = mapping.mode != PageMappingMode::CopyOnWrite;
    if (mapping.transform && mapping.backing->immutable_file_view && byte_count == page_size)
        backing = mapping.transform->try_resident_page(
            *mapping.backing->immutable_file_view, file_offset);
    if (!mapping.transform || !backing) {
        if (!backing)
            backing = mapping.cache->load_page(
                mapping.backing, file_offset, byte_count, shared);
        // Only publish fully initialized resident bytes to the ordinary read
        // and JIT fast paths. Shared mappings use the same page-in path.
        backing->materialize();
        if (mapping.transform) {
            backing = mapping.transform->apply(
                *mapping.cache, std::move(backing), file_offset);
            if (!backing)
                return false;
        }
    }
    if (mapping.transform && backing->native_slot())
        imported_native_slots_ = true;
    if (!page.backing)
        record_resident_page_locked();
    page.backing = std::move(backing);
    if (mapping.backing->shared_anonymous_pages && mapping.backing->object_identity) {
        // Match shared_bucket(GuestFileBacking*) before publishing a new
        // alias. A fault during native execution must not add a stripe that
        // was absent from the admission mask at the start of the slice.
        const auto identity = reinterpret_cast<std::uintptr_t>(mapping.backing->object_identity.get());
        page.backing->shared_group_id.store(identity >> 4, std::memory_order_relaxed);
        if (vm_map_.has_purgable_regions()) {
            const auto region = vm_map_.cached_region_at_or_after(address);
            if (region && region->purgable)
                region->purgable->track_page(page.backing);
        }
    }
    page.file_cached = !shared || mapping.needs_copy;
    page.copy_on_write_possible = !shared || mapping.needs_copy;
    page.copy_may_observe_shared = shared && mapping.needs_copy;
    page.shared_writable = shared && !mapping.needs_copy;
    const bool writable = page.shared_writable && writable_page_locked(address);
    if (shared)
        adjust_shared_locked(shared_bucket(page), 1, writable);
    page.file_writeback_capable =
        mapping.mode == PageMappingMode::SharedFile && !mapping.needs_copy;
    page.file_writeback = page.file_writeback_capable && writable;
    if (page.shared_writable && tracks_write_locked(address, page_size)) {
        const auto epoch = GuestPageBacking::shared_write_tracking_epoch();
        const auto changed = page.backing->enable_shared_write_tracking();
        finish_shared_write_tracking_locked(epoch, changed ? 1U : 0U, true);
    }
    return true;
}

bool AddressSpace::range_needs_file_fault_locked(
    std::uint32_t address, std::size_t size) const
{
    if (size == 0 || range_overflows(address, size) || file_mappings_.empty())
        return false;
    const auto first = page_base(address);
    const auto end = page_range_end(address, size);
    for (std::uint64_t base = first; base < end; base += page_size) {
        const auto current = static_cast<std::uint32_t>(base);
        if (const auto* page = find_page_locked(current); page && page->backing)
            continue;
        const auto entry = file_mapping_at_or_after_locked(current);
        if (entry == file_mappings_.end() || entry->first >= end)
            break;
        if (entry->first <= current)
            return true;
        base = entry->first - page_size;
    }
    return false;
}

bool AddressSpace::fault_file_pages(std::uint32_t address, std::size_t size)
{
    const PerformanceLatencyScope timing { PerfLatencyKind::VmFileFault };
    if (size == 0 || range_overflows(address, size))
        return size == 0;
    auto lock = write_lock();
    return range_accessible_locked(address, size, MemoryPermission::None) &&
        install_file_pages_locked(address, size);
}

bool AddressSpace::fault_file_pages_locked(std::uint32_t address, std::size_t size)
{
    const PerformanceLatencyScope timing { PerfLatencyKind::VmFileFault };
    return install_file_pages_locked(address, size);
}

bool AddressSpace::install_file_pages_locked(std::uint32_t address, std::size_t size)
{
    bool shared_map = pages_->shared.load(std::memory_order_acquire);
    const auto first = page_base(address);
    const auto end = page_range_end(address, size);
    auto entry = file_mapping_at_or_after_locked(first);
    for (; entry != file_mappings_.end() && entry->first < end; ++entry) {
        const auto& [start, mapping] = *entry;
        const auto stop = std::min(end, mapping.end);
        for (std::uint64_t base = std::max(first, start); base < stop; base += page_size) {
            const auto current = static_cast<std::uint32_t>(base);
            auto* page = find_page_locked(current);
            if (page && page->backing)
                continue;
            // A range probe can encounter only resident pages. Detaching the
            // entire fork-shared map is necessary only on the first mutation.
            if (shared_map) {
                detach_page_map_locked();
                shared_map = false;
                page = find_page_locked(current);
            }
            const auto offset = mapping.file_offset + (base - start);
            const auto available = mapping.backing->end_offset - offset;
            const auto install = [&](std::uint32_t va, Page* slot, std::uint64_t file_offset,
                                     std::uint32_t count, std::shared_ptr<GuestPageBacking> backing) {
                performance_counters().record_page_miss();
                const bool inserted = !slot;
                if (inserted)
                    slot = insert_page_locked(va);
                if (!fault_file_page_locked(va, *slot, mapping, file_offset, count, std::move(backing))) {
                    if (inserted)
                        pages_->erase(va);
                    return false;
                }
                refresh_jit_page_locked(va, JitPageRefresh::All, slot);
                return true;
            };

            // Batch only demanded, absent full pages within this precise
            // mapping and file extent. Never span an overlay, COW resident,
            // transform, sparse gap, or partial final page.
            if (stop - base >= 2U * page_size && !page && !mapping.transform &&
                mapping.mode == PageMappingMode::CopyOnWrite &&
                (mapping.backing->immutable_file_view || mapping.backing->immutable_snapshot)) {
                const auto limit = static_cast<std::size_t>(std::min<std::uint64_t>(
                    guest_file_read_batch_pages, std::min(stop - base, available) / page_size));
                std::size_t count = 1;
                // Consult the occupancy words directly. Stop even at a slot
                // with no backing, just as the individual page lookup does.
                while (count < limit) {
                    const auto index = static_cast<std::size_t>(base / page_size) + count;
                    const auto& chunk = pages_->chunks[index / pages_per_chunk];
                    const auto run = std::min(limit - count, 64U - index % 64U);
                    if (chunk) {
                        const auto bits = chunk->occupied[(index % pages_per_chunk) / 64U] >> (index % 64U);
                        const auto gap = static_cast<std::size_t>(std::countr_zero(bits));
                        if (gap < run) {
                            count += gap;
                            break;
                        }
                    }
                    count += run;
                }
                if (count > 1) {
                    std::array<std::shared_ptr<GuestPageBacking>, guest_file_read_batch_pages> pages;
                    if (mapping.cache->load_immutable_pages(mapping.backing, offset,
                            std::span { pages }.first(count))) {
                        for (std::size_t i = 0; i < count; ++i) {
                            if (!install(static_cast<std::uint32_t>(base + i * page_size), nullptr,
                                    offset + i * page_size, page_size, std::move(pages[i])))
                                return false;
                        }
                        base += (count - 1U) * page_size;
                        continue;
                    }
                }
            }
            if (!install(current, page, offset,
                    static_cast<std::uint32_t>(std::min<std::uint64_t>(page_size, available)), {}))
                return false;
        }
    }
    return true;
}

void AddressSpace::unmap_file_mappings_locked(
    std::uint32_t address, std::uint64_t end)
{
    if (file_mappings_.empty())
        return;
    file_mapping_hint_ = file_mappings_.end();
    auto mapping = file_mappings_.lower_bound(address);
    if (mapping != file_mappings_.begin()) {
        const auto previous = std::prev(mapping);
        if (previous->second.end > address)
            mapping = previous;
    }

    std::vector<std::pair<std::uint32_t, FileMapping>> replacements;
    const auto make_backing = [](const GuestFileBacking& source,
                                  std::uint64_t first_offset,
                                  std::uint64_t end_offset) {
        auto backing = std::make_shared<GuestFileBacking>(
            source.path, first_offset, end_offset);
        backing->cache_path = source.cache_path;
        backing->file_size = source.file_size;
        backing->modified = source.modified;
        backing->generation = source.generation;
        backing->generation_revision = source.generation_revision;
        backing->content_identity = source.content_identity;
        backing->immutable_snapshot = source.immutable_snapshot;
        backing->immutable_file_view = source.immutable_file_view;
        backing->shared_anonymous_pages = source.shared_anonymous_pages;
        backing->generation_registry = source.generation_registry;
        backing->io_state = source.io_state;
        backing->object_identity = source.object_identity;
        return backing;
    };

    while (mapping != file_mappings_.end() && mapping->first < end) {
        const auto start = mapping->first;
        const auto source = mapping->second;
        if (source.end <= address) {
            ++mapping;
            continue;
        }
        if (source.mode != PageMappingMode::CopyOnWrite)
            adjust_shared_locked(shared_bucket(source.backing.get()), -1, -(!source.needs_copy && writable_page_locked(start)));
        mapping = file_mappings_.erase(mapping);

        if (start < address) {
            const auto left_file_end =
                std::min<std::uint64_t>(source.backing->end_offset,
                    source.file_offset +
                        (static_cast<std::uint64_t>(address) - start));
            replacements.emplace_back(
                start, FileMapping { address, source.file_offset,
                           make_backing(*source.backing, source.file_offset,
                               left_file_end),
                           source.cache, source.mode, source.needs_copy,
                           source.transform });
        }
        if (source.end > end) {
            const auto right_start = static_cast<std::uint32_t>(end);
            const auto right_file_offset =
                source.file_offset + (end - static_cast<std::uint64_t>(start));
            replacements.emplace_back(right_start,
                FileMapping { source.end, right_file_offset,
                    make_backing(*source.backing, right_file_offset,
                        source.backing->end_offset),
                    source.cache, source.mode, source.needs_copy,
                    source.transform });
        }
    }
    for (auto& replacement : replacements) {
        if (replacement.second.mode != PageMappingMode::CopyOnWrite)
            adjust_shared_locked(shared_bucket(replacement.second.backing.get()), 1,
                !replacement.second.needs_copy && writable_page_locked(replacement.first));
        file_mappings_.emplace(
            replacement.first, std::move(replacement.second));
    }
    // Only removing an endpoint can shrink the span. Protection splits
    // preserve coverage and the backing's pager classification.
    auto span = pager_span_.load(std::memory_order_relaxed);
    const bool trims_first = address <= span.first && span.first < end;
    const bool trims_last = address <= span.last && span.last < end;
    if (!span.last || (!trims_first && !trims_last))
        return;
    const auto needs_pager = [](const auto& entry) { return entry.second.needs_pager(); };
    if (trims_first) {
        const auto first = std::find_if(file_mappings_.begin(), file_mappings_.end(), needs_pager);
        if (first == file_mappings_.end()) {
            pager_span_.store({}, std::memory_order_release);
            return;
        }
        span.first = first->first;
    }
    if (trims_last) {
        const auto last = std::find_if(file_mappings_.rbegin(), file_mappings_.rend(), needs_pager);
        span.last = static_cast<std::uint32_t>(last->second.end - 1U);
    }
    pager_span_.store(span, std::memory_order_release);
}

void AddressSpace::detach_page_map_locked()
{
    auto detached = std::make_shared<SharedPageMap>();
    visit_pages_locked(0, std::uint64_t { 1 } << 32U, [&](std::uint32_t base, const Page& page) {
        detached->insert(base, std::make_unique<Page>(page));
    });
    pages_ = std::move(detached);
}

void AddressSpace::refresh_resident_jit_pages_locked(std::uint32_t first, std::uint64_t end)
{
    visit_pages_locked(first, end, [this](std::uint32_t base, const Page& page) {
        refresh_jit_page_locked(base, JitPageRefresh::All, &page);
    });
}

void AddressSpace::ensure_jit_page_tables_locked()
{
    if (jit_read_page_table_ && jit_write_page_table_ && jit_private_exclusive_bitmap_)
        return;
    if (!jit_read_page_table_)
        jit_read_page_table_ = std::make_unique<JitPageTableStorage>();
    if (!jit_write_page_table_)
        jit_write_page_table_ = std::make_unique<JitPageTableStorage>();
    if (!jit_private_exclusive_bitmap_)
        jit_private_exclusive_bitmap_ = std::make_unique<JitPageBitmapStorage>();
    direct_jit_write_pages_.clear();
    direct_shared_jit_write_pages_.clear();
    refresh_resident_jit_pages_locked(0, std::uint64_t { 1 } << 32U);
}

void AddressSpace::refresh_jit_page_tables_locked(std::uint32_t address,
    JitPageRefresh refresh, const Page* page)
{
    // Removing a reservation guard restores only write eligibility. Its old
    // native write views were revoked on entry, and existing read views still
    // name the same backing; keep them until a mapping/content change.
    if (refresh == JitPageRefresh::All && parallel_state_)
        invalidate_parallel_page_locked(address);
    const auto base = page_base(address);
    const auto index = base / page_size;
    // Mapping publication and COW may replace the backing of a guarded page.
    // Record the new identity before exposing any updated JIT pointers.
    if (refresh == JitPageRefresh::All && !exclusive_write_tracked_pages_.empty() &&
        exclusive_write_tracked_pages_.contains(base)) {
        if (!page)
            page = find_page_locked(base);
        if (page != nullptr && page->shared_writable && page->backing)
            track_exclusive_backing_locked(page->backing.get());
    }
    // Exclusive guards revoke only writes. Restoring one must still apply
    // every write restriction, while preserving read/execute translations.
    auto* read_table = refresh == JitPageRefresh::All ? jit_read_page_table_.get() : nullptr;
    auto* write_entry = jit_write_page_table_ ? &jit_write_page_table_->entries()[index] : nullptr;
    if (write_entry && *write_entry) {
        // A fork revokes writes even in dormant worker views. Unlike a
        // backing change, it leaves the read pointer and touched set valid.
        if (refresh != JitPageRefresh::All && parallel_state_) {
            for (auto& [slot, view] : parallel_state_->views) {
                static_cast<void>(slot);
                view->writes.set_entry(index, nullptr);
            }
        }
        *write_entry = nullptr;
        if (jit_private_exclusive_bitmap_)
            jit_private_exclusive_bitmap_->set_bit(index, false);
        direct_jit_write_pages_.erase(base);
        if (!direct_shared_jit_write_pages_.empty())
            direct_shared_jit_write_pages_.erase(base);
    }
    // A newly private COW page cannot regain write access during fork.
    if (refresh == JitPageRefresh::RevokeWrite)
        return;
    const auto flags = page_permission_locked(index);
    const auto installed = (task_vm_events_ || (refresh == JitPageRefresh::All && jit_instruction_page_table_))
        ? vm_translation_locked(index) : std::uint8_t { 7 };
    if (refresh == JitPageRefresh::All && jit_instruction_page_table_) {
        static std::uint8_t present;
        const auto rights = flags & installed;
        jit_instruction_page_table_->set_entry(index,
            (rights & permission_bits(MemoryPermission::Execute)) ? &present : nullptr);
    }
    if (!jit_read_page_table_ && !jit_write_page_table_)
        return;
    if (!jit_page_table_enabled_) {
        if (read_table)
            read_table->set_entry(index, nullptr);
        return;
    }

    constexpr auto read_required = static_cast<std::uint8_t>(
        mapped_page_flag | permission_bits(MemoryPermission::Read));
    if (!page)
        page = find_page_locked(base);
    // The table is selected only while this address space is exclusively
    // owned. Shared mappings still require their backing's synchronization.
    const auto translation = task_vm_events_ ? installed : std::uint8_t { 7 };
    if (read_table) {
        std::uint8_t* pointer = nullptr;
        if ((translation & permission_bits(MemoryPermission::Read)) != 0U &&
            (flags & read_required) == read_required && page && page->backing &&
            !page->externally_mutable_backing() &&
            (!parallel_access_ || !page->backing->shared_write_tracking_enabled()))
            pointer = jit_page_pointer(page->backing->bytes().data(), base);
        read_table->set_entry(index, pointer);
    }

    if (!jit_write_page_table_enabled_ || !write_entry ||
        !allows_direct_write_locked(base, page, flags, static_cast<std::uint8_t>(translation), true)) {
        return;
    }
    *write_entry = jit_page_pointer(page->backing->writable_bytes().data(), base);
    if (jit_private_exclusive_bitmap_ && !page->shared_writable)
        jit_private_exclusive_bitmap_->set_bit(index, true);
    direct_jit_write_pages_.insert(base);
    if (page->shared_writable)
        direct_shared_jit_write_pages_.insert(base);
}

bool AddressSpace::allows_direct_write_locked(std::uint32_t base,
    const Page* page, std::uint8_t flags, std::uint8_t translation, bool observes_native_mirror) const
{
    constexpr auto write_required = static_cast<std::uint8_t>(
        mapped_page_flag | permission_bits(MemoryPermission::Read) |
        permission_bits(MemoryPermission::Write));
    return (translation & permission_bits(MemoryPermission::Write)) != 0U &&
           (flags & write_required) == write_required &&
           (flags & permission_bits(MemoryPermission::Execute)) == 0U &&
           page && page->backing && !page->file_cached && !page->instructions &&
           (!page->copy_on_write_possible || page->shared_writable) &&
           (!parallel_access_ || !page->shared_writable) &&
           !page->backing->shared_write_tracking_enabled() &&
           (write_tracked_pages_.empty() || !write_tracked_pages_.contains(base)) &&
           (!observes_native_mirror || !native_write_tracked_pages_.contains(base)) &&
           (exclusive_write_tracked_pages_.empty() || !exclusive_write_tracked_pages_.contains(base));
}

void AddressSpace::refresh_jit_page_range_locked(
    std::uint32_t address, std::uint64_t end)
{
    if ((!jit_read_page_table_ && !jit_write_page_table_ && !jit_instruction_page_table_) || end <= address) {
        return;
    }
    const auto first = page_base(address);
    for (std::uint64_t base = first; base < end; base += page_size) {
        refresh_jit_page_locked(static_cast<std::uint32_t>(base));
    }
}

void AddressSpace::invalidate_shared_write_jit_pages_locked()
{
    clear_parallel_views_locked();
    if (!jit_write_page_table_)
        return;
    auto** entries = jit_write_page_table_->entries();
    for (auto address = direct_jit_write_pages_.begin();
        address != direct_jit_write_pages_.end();) {
        const auto* page = find_page_locked(*address);
        if (page && page->backing &&
            page->backing->shared_write_tracking_enabled()) {
            entries[*address / page_size] = nullptr;
            if (jit_private_exclusive_bitmap_)
                jit_private_exclusive_bitmap_->set_bit(*address / page_size, false);
            direct_shared_jit_write_pages_.erase(*address);
            address = direct_jit_write_pages_.erase(address);
        } else {
            ++address;
        }
    }
}

void AddressSpace::finish_shared_write_tracking_locked(
    std::uint64_t initial_epoch, std::size_t local_transitions,
    bool backing_may_have_aliases)
{
    // Capture before scanning. A transition racing after this point retains a
    // newer epoch and is handled by the next execution safe point.
    const auto observed_epoch = GuestPageBacking::shared_write_tracking_epoch();
    const auto expected_epoch =
        initial_epoch + static_cast<std::uint64_t>(local_transitions);
    if (backing_may_have_aliases || observed_epoch != expected_epoch)
        invalidate_shared_write_jit_pages_locked();
    observed_shared_write_tracking_epoch_.store(
        observed_epoch, std::memory_order_release);
}

void AddressSpace::clear_jit_page_table_locked()
{
    if (jit_instruction_page_table_)
        jit_instruction_page_table_->clear();
    if (jit_read_page_table_)
        jit_read_page_table_->clear();
    if (jit_write_page_table_)
        jit_write_page_table_->clear();
    if (jit_private_exclusive_bitmap_)
        jit_private_exclusive_bitmap_->clear();
    clear_parallel_views_locked();
    direct_jit_write_pages_.clear();
    direct_shared_jit_write_pages_.clear();
}

std::byte AddressSpace::read_byte_locked(const Page* page, std::uint32_t offset)
{
    if (page == nullptr || !page->backing)
        return std::byte { };
    return page->backing->bytes()[offset];
}

GuestPageBacking& AddressSpace::writable_backing_locked(
    std::uint32_t address, Page& page, bool* jit_eligibility_changed, bool guest_write,
    const ExecutionMemoryContext* context, bool backing_locked)
{
    const bool eligibility_changed =
        !page.backing || page.file_cached || page.copy_on_write_possible;
    if (jit_eligibility_changed)
        *jit_eligibility_changed = eligibility_changed;
    if (!eligibility_changed)
        return *page.backing;
    if (page.copy_may_observe_shared)
        adjust_shared_locked(shared_bucket(page), -1, 0);
    if (!page.backing) {
        page.backing = std::make_shared<GuestPageBacking>();
        record_resident_page_locked();
    } else if (page.needs_private_copy()) {
        if (performance_counters().enabled())
            write_copy_on_write_detaches.fetch_add(1, std::memory_order_relaxed);
        page.backing = copy_page_backing(page, backing_locked);
        // A later page fault can abort a batch before mark_written_locked.
        if (page_permission_locked(address / page_size) & permission_bits(MemoryPermission::Execute))
            bump_executable_content_generation_locked();
        if (guest_write)
            if (auto* actor = access_actor(context))
                actor->copy_on_write();
    }
    page.file_cached = false;
    page.copy_on_write_possible = false;
    page.copy_may_observe_shared = false;
    if (!atlas_pages_.empty())
        atlas_pages_.erase(page_base(address));
    return *page.backing;
}

AddressSpaceWriteStats address_space_write_stats() noexcept
{
    return AddressSpaceWriteStats { write_batch_calls.load(
                                        std::memory_order_relaxed),
        write_batch_operations.load(std::memory_order_relaxed),
        write_batch_failures.load(std::memory_order_relaxed),
        write_touched_pages.load(std::memory_order_relaxed),
        write_copy_on_write_detaches.load(std::memory_order_relaxed) };
}

bool AddressSpace::reservation_invalidation_required_locked(
    const Page& page) const noexcept
{
    // A serialized address space has no reservation to invalidate once its
    // last exclusive page marker is consumed. Shared physical pages can carry
    // a reservation from another address-space alias, while parallel execution
    // and modes without the guarded direct-write table cannot make that proof.
    return private_reservation_.token.load(std::memory_order_relaxed) || page.shared_writable ||
           (page.backing && page.backing->shared_write_tracking_enabled()) ||
           parallel_access_ || !jit_write_page_table_enabled_ ||
           exclusive_write_tracking_active_.load(std::memory_order_relaxed);
}

void AddressSpace::mark_shared_backing_written_locked(
    Page& page, std::uint32_t offset, std::size_t size)
{
    if (page.backing) {
        if (reservation_invalidation_required_locked(page))
            page.backing->invalidate_reservation_identity(offset, size);
        page.backing->mark_shared_write();
    }
    if (exclusive_write_observer_)
        exclusive_write_observer_();
}

bool AddressSpace::tracks_write_locked(
    std::uint32_t address, std::size_t size) const
{
    const bool watched = !write_tracked_pages_.empty();
    if ((!watched && native_write_tracked_pages_.empty()) || !size)
        return false;
    const auto first = page_base(address);
    if (size <= page_size - (address - first))
        return native_write_tracked_pages_.contains(first) ||
            (watched && write_tracked_pages_.contains(first));
    const auto end = static_cast<std::uint64_t>(address) + size;
    if (native_write_tracked_pages_.next(first, end) < end)
        return true;
    if (watched) {
        for (std::uint64_t base = first; base < end; base += page_size)
            if (write_tracked_pages_.contains(static_cast<std::uint32_t>(base)))
                return true;
    }
    return false;
}

// Checked scalar stores share the same instruction-content notification as
// bulk writes. Keep ordinary data-page stores on their existing cheap path.
void AddressSpace::mark_scalar_written_locked(
    std::uint32_t address, std::size_t size, Page& page)
{
    if (page.instructions ||
        (page_permission_locked(address / page_size) &
            permission_bits(MemoryPermission::Execute)) != 0U) {
        mark_written_locked(address, size);
    } else if (tracks_write_locked(address, size)) {
        page.write_generation = ++write_generation_;
        const auto base = page_base(address);
        if (!page.backing || !page.backing->native_slot()) {
            note_native_page_change_locked(base);
            return;
        }
        // A scalar store into a live slot changes bytes already visible to
        // its canonical mapping. COW and materialization create ordinary
        // backings. Keep the local journal even after a slot was demoted,
        // and leave pending observer and permission revocations intact.
        if (auto* session = native_memory_session_.get();
            session && native_write_tracked_pages_.contains(base))
            session->record_changed_page(base);
    }
}

void AddressSpace::mark_written_locked(std::uint32_t address, std::size_t size)
{
    if (size == 0)
        return;
    const auto range =
        WrittenRange { address, static_cast<std::uint32_t>(size) };
    mark_written_batch_locked(std::span<const WrittenRange> { &range, 1U });
}

void AddressSpace::mark_written_batch_locked(
    std::span<const WrittenRange> ranges)
{
    bool executable_write = false;
    for (const auto& range : ranges) {
        if (range.size == 0U)
            continue;
        const auto end = static_cast<std::uint64_t>(range.address) + range.size;
        if (guard_storage_)
            immutable_change_locked(page_base(range.address), end, true);
        bool range_executable = false;
        for (std::uint64_t base = page_base(range.address); base < end;
            base += page_size) {
            range_executable |=
                (page_permission_locked(static_cast<std::size_t>(base / page_size)) &
                    permission_bits(MemoryPermission::Execute)) != 0U;
            auto* page = find_page_locked(static_cast<std::uint32_t>(base));
            if (page && page->instructions) {
                page->instructions.reset();
                refresh_jit_page_locked(static_cast<std::uint32_t>(base));
            }
        }
        executable_write |= range_executable;
        if (!range_executable && !tracks_write_locked(range.address, range.size))
            continue;
        ++write_generation_;
        const auto first = page_base(range.address);
        const auto last = page_base(
            range.address + static_cast<std::uint32_t>(range.size - 1U));
        for (std::uint64_t base = first; base <= last; base += page_size) {
            const auto current = static_cast<std::uint32_t>(base);
            auto* page = find_page_locked(current);
            if (page != nullptr)
                page->write_generation = write_generation_;
            if (!range_executable && page && page->backing && page->backing->native_slot()) {
                if (auto* session = native_memory_session_.get();
                    session && native_write_tracked_pages_.contains(current))
                    session->record_changed_page(current);
            } else {
                note_native_page_change_locked(current);
            }
        }
    }
    if (executable_write) {
        bump_executable_content_generation_locked();
        bump_executable_code_generation_locked();
    }
}

void AddressSpace::advance_canonical_epoch_locked() const noexcept
{
    auto epoch = native_canonical_epoch_.load(std::memory_order_relaxed);
    while (epoch != UINT64_MAX &&
        !native_canonical_epoch_.compare_exchange_weak(epoch, epoch + 1U,
            std::memory_order_relaxed)) {
    }
}

void AddressSpace::note_canonical_page_change_locked(std::uint32_t base) const noexcept
{
    if (native_canonical_tracked_pages_.contains(base)) {
        mark_canonical_dirty_locked(base);
        advance_canonical_epoch_locked();
    }
}

void AddressSpace::mark_canonical_dirty_locked(std::uint32_t base) const noexcept
{
    // Writers can share the memory gate. Each publishes to a distinct slot,
    // consumed only after the native lease takes that gate exclusively.
    if (native_canonical_dirty_all_.load(std::memory_order_relaxed))
        return;
    const auto index = native_canonical_change_count_.fetch_add(1, std::memory_order_relaxed);
    if (index < native_canonical_changes_.size())
        native_canonical_changes_[index] = base;
    else
        native_canonical_dirty_all_.store(true, std::memory_order_relaxed);
}

void AddressSpace::note_canonical_range_change_locked(
    std::uint32_t first, std::uint64_t end) const noexcept
{
    auto page = native_canonical_tracked_pages_.next(first, end);
    if (page >= end)
        return;
    for (unsigned count = 0; page < end; ++count) {
        if (count == 64U) {
            native_canonical_dirty_all_.store(true, std::memory_order_relaxed);
            break;
        }
        mark_canonical_dirty_locked(static_cast<std::uint32_t>(page));
        page = native_canonical_tracked_pages_.next(page + page_size, end);
    }
    advance_canonical_epoch_locked();
}

void AddressSpace::invalidate_canonical_validation_locked() const noexcept
{
    if (!native_canonical_tracked_pages_.empty()) {
        native_canonical_dirty_all_.store(true, std::memory_order_relaxed);
        advance_canonical_epoch_locked();
    }
}

void AddressSpace::note_native_page_change_locked(std::uint32_t base) noexcept
{
    note_canonical_page_change_locked(base);
    if (auto* session = native_memory_session_.get();
        session && native_write_tracked_pages_.contains(base))
        session->record_changed_page(base);
}

void AddressSpace::note_native_range_change_locked(
    std::uint32_t first, std::uint64_t end) noexcept
{
    note_canonical_range_change_locked(first, end);
    auto* session = native_memory_session_.get();
    if (!session || session->mapping_changed(first, end) || session->needs_full_refresh())
        return;
    for (auto page = native_write_tracked_pages_.next(first, end); page < end;
         page = native_write_tracked_pages_.next(page + page_size, end)) {
        session->record_changed_page(static_cast<std::uint32_t>(page));
        if (session->needs_full_refresh())
            break;
    }
}

void AddressSpace::invalidate_native_mirrors_locked() const noexcept
{
    invalidate_canonical_validation_locked();
    if (auto* session = native_memory_session_.get())
        session->invalidate_mirrors();
}

void AddressSpace::bump_executable_content_generation_locked() noexcept
{
    const auto previous =
        executable_content_generation_.fetch_add(1U, std::memory_order_release);
    if (previous == std::numeric_limits<std::uint64_t>::max()) {
        executable_content_generation_.store(1U, std::memory_order_release);
    }
}

void AddressSpace::bump_executable_code_generation_locked() noexcept
{
    const auto previous =
        executable_code_generation_.fetch_add(1U, std::memory_order_release);
    if (previous == std::numeric_limits<std::uint64_t>::max())
        executable_code_generation_.store(1U, std::memory_order_release);
}
void AddressSpace::stamp_instruction_pages_locked(
    std::uint32_t address, std::uint64_t end)
{
    // Execute permission can return after untracked data writes, including
    // direct JIT stores. Reuse the local write stamp at that boundary; ordinary
    // data mapping changes need not revoke instruction views elsewhere.
    if (!has_pages_locked(address, end))
        return;
    ensure_unique_page_map_locked();
    const auto generation = ++write_generation_;
    visit_pages_locked(address, end, [generation](std::uint32_t, Page& page) {
        page.write_generation = generation;
    });
}

bool AddressSpace::range_accessible_locked(
    std::uint32_t address, std::size_t size, MemoryPermission access) const
{
    if (size == 0)
        return true;
    if (size <= page_size - (address & (page_size - 1U)))
        return page_accessible_locked(address / page_size, access);
    return !range_overflows(address, size) &&
        vm_map_.accessible(page_base(address), page_range_end(address, size), access);
}

template <typename T>
std::optional<T> AddressSpace::read_integer(
    std::uint32_t address, MemoryPermission access, const ExecutionMemoryContext* context) const
{
    static_assert(std::is_unsigned_v<T>);
    auto lock = scalar_access_lock(address, sizeof(T), false, context);
    auto* memory = const_cast<AddressSpace*>(this);
    if (!memory->prepare_scalar_access_locked(address, sizeof(T), access, access_actor(context)))
        return std::nullopt;

    // A missing backing or crossing access already quiesced every conflicting
    // lease in scalar_access_lock. Keep that transaction across fault-in and
    // use the slot returned after a possible fork-map detach.
    const auto offset = address & (page_size - 1U);
    if (offset <= page_size - sizeof(T)) {
        const auto* page = resolve_page_locked(address);
        if (!page || !page->backing) {
            if (!find_file_mapping_locked(address))
                return T {};
            const PerformanceLatencyScope timing { PerfLatencyKind::VmFileFault };
            page = memory->ensure_page_locked(address);
            if (!page || !page->backing)
                return std::nullopt;
        }
        const bool overlay = access == MemoryPermission::Execute && page->instructions;
        const auto backing_read = page->backing->lock_instruction_read(
            !overlay && page->externally_mutable_backing());
        const auto* bytes = overlay ? page->instructions->data() : page->backing->bytes().data();
        const auto value = load_little<T>(bytes + offset);
        if (!context || context->parallel_)
            memory->grant_parallel_page_locked(address, false, context);
        return value;
    }
    if (range_needs_file_fault_locked(address, sizeof(T)) &&
        !memory->fault_file_pages_locked(address, sizeof(T)))
        return std::nullopt;
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        const auto current = address + static_cast<std::uint32_t>(i);
        const auto* page = resolve_page_locked(current);
        const auto byte_offset = current & (page_size - 1U);
        const bool overlay = access == MemoryPermission::Execute && page && page->instructions;
        const auto backing_read = !overlay && page && page->backing
            ? page->backing->lock_instruction_read(page->externally_mutable_backing())
            : std::shared_lock<std::shared_mutex> {};
        const auto byte = std::to_integer<T>(overlay
            ? (*page->instructions)[byte_offset] : read_byte_locked(page, byte_offset));
        value |= static_cast<T>(byte << (i * 8U));
    }
    return value;
}

template <typename T>
bool AddressSpace::write_integer(std::uint32_t address, T value,
    const ExecutionMemoryContext* context)
{
    static_assert(std::is_unsigned_v<T>);
    auto lock = scalar_access_lock(address, sizeof(T), true, context);
    if (!prepare_scalar_access_locked(address, sizeof(T), MemoryPermission::Write,
            access_actor(context))) {
        return false;
    }
    const auto offset = address & (page_size - 1U);
    if (offset <= page_size - sizeof(T)) {
        auto* initialized = ensure_page_locked(address);
        if (!initialized)
            return false;
        auto& page = *initialized;
        bool jit_eligibility_changed = false;
        auto& backing = writable_backing_locked(
            address, page, &jit_eligibility_changed, true, context);
        auto instruction_write =
            backing.lock_instruction_write(page.shared_writable);
        if (jit_eligibility_changed)
            refresh_jit_page_locked(address, JitPageRefresh::All, &page);
        store_little(backing.writable_bytes().data() + offset, value);
        mark_shared_backing_written_locked(page, offset, sizeof(T));
        mark_scalar_written_locked(address, sizeof(T), page);
        // Invalidate the physical reservation before removing its virtual
        // page guard. The refresh can then restore only an otherwise eligible
        // direct-write entry without a second AddressSpace pass.
        release_exclusive_write_tracking_locked(address, sizeof(T));
        grant_parallel_page_locked(address, true, context);
        return true;
    }
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        const auto current = address + static_cast<std::uint32_t>(i);
        auto* initialized = ensure_page_locked(current);
        if (!initialized)
            return false;
        auto& page = *initialized;
        bool jit_eligibility_changed = false;
        auto& backing = writable_backing_locked(
            current, page, &jit_eligibility_changed, true, context);
        auto instruction_write =
            backing.lock_instruction_write(page.shared_writable);
        if (jit_eligibility_changed)
            refresh_jit_page_locked(current, JitPageRefresh::All, &page);
        backing.writable_bytes()[current & (page_size - 1U)] =
            static_cast<std::byte>((value >> (i * 8U)) & static_cast<T>(0xffU));
        mark_shared_backing_written_locked(
            page, current & (page_size - 1U), 1U);
    }
    mark_written_locked(address, sizeof(T));
    release_exclusive_write_tracking_locked(address, sizeof(T));
    return true;
}

template <typename T, bool Reserved>
bool AddressSpace::compare_exchange_integer(
    std::uint32_t address, T expected, T value, ExclusiveAttempt* attempt,
    const ExecutionMemoryContext* context)
{
    static_assert(std::is_unsigned_v<T>);
    auto lock = scalar_access_lock(address, sizeof(T), true, context);
    auto* actor = access_actor(context);
    // A first read may install all mapped permissions. Defer it until both
    // the physical reservation (if any) and the value have been validated.
    const auto failed = [&] {
        account_vm_access_locked(address, sizeof(T), MemoryPermission::Read,
            false, actor, true);
        return false;
    };
    if (!range_accessible_locked(address, sizeof(T),
            MemoryPermission::Read | MemoryPermission::Write)) {
        if constexpr (!Reserved)
            release_exclusive_write_tracking_locked(address, sizeof(T));
        return failed();
    }
    const auto offset = address & (page_size - 1U);
    if (offset <= page_size - sizeof(T)) {
        auto* initialized = ensure_page_locked(address);
        if (!initialized)
            return failed();
        auto& page = *initialized;
        if constexpr (Reserved)
            attempt->accessible = true;
        const AtomicPageLock physical { page };
        if constexpr (Reserved) {
            // Validate while holding the same physical lock used by writers.
            // Value comparison alone misses intervening writes that restore it.
            note_canonical_page_change_locked(page_base(address));
            auto key = attempt->key;
            if (key & 1U) {
                if (private_reservation_.token.load(std::memory_order_relaxed) != key ||
                    private_reservation_.address != address || page.shared_writable)
                    return failed();
                key = private_reservation_.physical;
                private_reservation_ = {};
            }
            if (!page.backing ||
                backing_reservation_key(*page.backing, address) != key)
                return failed();
        }
        const auto current_value = page.backing
            ? load_little<T>(page.backing->bytes().data() + offset) : T {};
        if (current_value != expected) {
            if constexpr (!Reserved)
                release_exclusive_write_tracking_locked(address, sizeof(T));
            return failed();
        }
        // The check above established RW. Preserve separate first-read
        // and first-write charges on COW pages, after the comparison.
        constexpr auto rw = permission_bits(MemoryPermission::Read | MemoryPermission::Write);
        if (actor && (vm_translation_locked(address / page_size) & rw) != rw) {
            account_vm_access_locked(address, sizeof(T), MemoryPermission::Read, false, actor);
            account_vm_access_locked(address, sizeof(T), MemoryPermission::Write, false, actor);
        }
        bool jit_eligibility_changed = false;
        auto& backing = writable_backing_locked(
            address, page, &jit_eligibility_changed, true, context, /*backing_locked=*/true);
        if (jit_eligibility_changed)
            refresh_jit_page_locked(address, JitPageRefresh::All, &page);
        store_little(backing.writable_bytes().data() + offset, value);
        mark_shared_backing_written_locked(page, offset, sizeof(T));
        mark_scalar_written_locked(address, sizeof(T), page);
        release_exclusive_write_tracking_locked(address, sizeof(T));
        return true;
    }
    if constexpr (Reserved)
        return failed();
    const auto previous = exchange_split_integer_locked(address, &expected, value, context);
    if (!previous || *previous != expected) {
        if (previous)
            release_exclusive_write_tracking_locked(address, sizeof(T));
        return failed();
    }
    return true;
}

std::optional<bool> AddressSpace::store_exclusive(std::uint32_t address,
    unsigned size, std::uint64_t value,
    const execution::ExclusiveReservation& reservation)
{
    if ((size != 1 && size != 2 && size != 4 && size != 8) ||
        (address & (size - 1U)) != 0)
        return std::nullopt;
    if (reservation.key == 0 || reservation.size != size ||
        reservation.offset != (address & (guest_exclusive_granule_size - 1U)))
        return false;
    ExclusiveAttempt attempt { reservation.key };
    bool stored = false;
    switch (size) {
    case 1:
        stored = compare_exchange_integer<std::uint8_t, true>(address,
            static_cast<std::uint8_t>(reservation.value),
            static_cast<std::uint8_t>(value), &attempt);
        break;
    case 2:
        stored = compare_exchange_integer<std::uint16_t, true>(address,
            static_cast<std::uint16_t>(reservation.value),
            static_cast<std::uint16_t>(value), &attempt);
        break;
    case 4:
        stored = compare_exchange_integer<std::uint32_t, true>(address,
            static_cast<std::uint32_t>(reservation.value),
            static_cast<std::uint32_t>(value), &attempt);
        break;
    case 8:
        stored = compare_exchange_integer<std::uint64_t, true>(
            address, reservation.value, value, &attempt);
        break;
    }
    return attempt.accessible ? std::optional { stored } : std::nullopt;
}

template <typename T>
std::optional<T> AddressSpace::exchange_integer(std::uint32_t address, T value,
    const ExecutionMemoryContext* context)
{
    static_assert(std::is_unsigned_v<T>);
    auto lock = scalar_access_lock(address, sizeof(T), true, context);
    if (!prepare_scalar_access_locked(address, sizeof(T),
            MemoryPermission::Read | MemoryPermission::Write, access_actor(context))) {
        return std::nullopt;
    }
    const auto offset = address & (page_size - 1U);
    if (offset <= page_size - sizeof(T)) {
        auto* initialized = ensure_page_locked(address);
        if (!initialized)
            return std::nullopt;
        auto& page = *initialized;
        const AtomicPageLock physical { page };
        const auto previous = page.backing
            ? load_little<T>(page.backing->bytes().data() + offset) : T {};
        bool jit_eligibility_changed = false;
        auto& backing = writable_backing_locked(
            address, page, &jit_eligibility_changed, true, context, /*backing_locked=*/true);
        if (jit_eligibility_changed)
            refresh_jit_page_locked(address, JitPageRefresh::All, &page);
        store_little(backing.writable_bytes().data() + offset, value);
        mark_shared_backing_written_locked(page, offset, sizeof(T));
        mark_scalar_written_locked(address, sizeof(T), page);
        release_exclusive_write_tracking_locked(address, sizeof(T));
        return previous;
    }
    return exchange_split_integer_locked<T>(address, nullptr, value, context);
}

template <typename T>
std::optional<T> AddressSpace::exchange_split_integer_locked(std::uint32_t address,
    const T* expected, T value, const ExecutionMemoryContext* context)
{
    const auto next = page_base(address) + page_size;
    auto* first = ensure_page_locked(address);
    auto* second = ensure_page_locked(next);
    if (!first || !second)
        return std::nullopt;

    // Opposite virtual orders in two address spaces must take the same
    // physical lock order. For a repeated backing take its strongest lock once.
    auto* low = first;
    auto* high = second;
    if (std::less<GuestPageBacking*> {}(high->backing.get(), low->backing.get()))
        std::swap(low, high);
    if (low->backing == high->backing &&
        (high->shared_writable || !low->externally_mutable_backing()))
        std::swap(low, high);
    const AtomicPageLock low_lock { *low };
    std::optional<AtomicPageLock> high_lock;
    if (low->backing != high->backing)
        high_lock.emplace(*high);

    T previous = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        const auto current = address + static_cast<std::uint32_t>(i);
        previous |= static_cast<T>(std::to_integer<T>(read_byte_locked(
            current < next ? first : second, current & (page_size - 1U))) << (i * 8U));
    }
    if (expected) {
        if (previous != *expected)
            return previous;
        auto* actor = access_actor(context);
        account_vm_access_locked(address, sizeof(T), MemoryPermission::Read, false, actor);
        account_vm_access_locked(address, sizeof(T), MemoryPermission::Write, false, actor);
    }
    // Snapshot both halves before writing either, including when a private
    // view and a writable alias of the same backing are adjacent.
    for (auto* page : { first, second }) {
        const auto current = page == first ? address : next;
        bool changed = false;
        static_cast<void>(writable_backing_locked(
            current, *page, &changed, true, context, /*backing_locked=*/true));
        if (changed)
            refresh_jit_page_locked(current);
    }
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        const auto current = address + static_cast<std::uint32_t>(i);
        auto& page = current < next ? *first : *second;
        const auto offset = current & (page_size - 1U);
        page.backing->writable_bytes()[offset] =
            static_cast<std::byte>((value >> (i * 8U)) & static_cast<T>(0xffU));
        mark_shared_backing_written_locked(page, offset, 1U);
    }
    mark_written_locked(address, sizeof(T));
    release_exclusive_write_tracking_locked(address, sizeof(T));
    return previous;
}

std::optional<std::uint8_t> AddressSpace::read8(
    std::uint32_t address, MemoryPermission access,
    const ExecutionMemoryContext* context) const
{
    return read_integer<std::uint8_t>(address, access, context);
}
std::optional<std::uint16_t> AddressSpace::read16(
    std::uint32_t address, MemoryPermission access,
    const ExecutionMemoryContext* context) const
{
    return read_integer<std::uint16_t>(address, access, context);
}
std::optional<std::uint32_t> AddressSpace::read32(
    std::uint32_t address, MemoryPermission access,
    const ExecutionMemoryContext* context) const
{
    return read_integer<std::uint32_t>(address, access, context);
}
std::optional<std::uint64_t> AddressSpace::read64(
    std::uint32_t address, MemoryPermission access,
    const ExecutionMemoryContext* context) const
{
    return read_integer<std::uint64_t>(address, access, context);
}

bool AddressSpace::write8(std::uint32_t address, std::uint8_t value,
    const ExecutionMemoryContext* context)
{
    return write_integer(address, value, context);
}
bool AddressSpace::write16(std::uint32_t address, std::uint16_t value,
    const ExecutionMemoryContext* context)
{
    return write_integer(address, value, context);
}
bool AddressSpace::write32(std::uint32_t address, std::uint32_t value,
    const ExecutionMemoryContext* context)
{
    return write_integer(address, value, context);
}
bool AddressSpace::write64(std::uint32_t address, std::uint64_t value,
    const ExecutionMemoryContext* context)
{
    return write_integer(address, value, context);
}

bool AddressSpace::needs_file_fault(std::uint32_t address, std::size_t size) const
{
    auto lock = metadata_lock();
    return range_needs_file_fault_locked(address, size);
}

bool AddressSpace::accessible(
    std::uint32_t address, std::size_t size, MemoryPermission access) const
{
    auto lock = metadata_lock();
    return range_accessible_locked(address, size, access);
}

bool AddressSpace::has_executable_pages(
    std::uint32_t address, std::uint32_t size) const
{
    if (range_overflows(address, size))
        return true;
    if (!size)
        return false;
    const auto end = page_range_end(address, size);
    auto lock = metadata_lock();
    if (end - page_base(address) == page_size)
        return (page_permission_locked(address / page_size) & permission_bits(MemoryPermission::Execute)) != 0;
    return vm_map_.overlaps(page_base(address), end, MemoryPermission::Execute);
}

bool AddressSpace::is_read_only_executable(
    std::uint32_t address, std::size_t size) const
{
    if (size == 0 || range_overflows(address, size))
        return false;
    const auto end = page_range_end(address, size);
    auto lock = metadata_lock();
    for (std::uint64_t base = page_base(address); base < end;
        base += page_size) {
        if (!has_read_only_execute_permission(page_permission_locked(base / page_size)))
            return false;
        const auto page_address = static_cast<std::uint32_t>(base);
        const auto* page = find_page_locked(page_address);
        // Translation must not demand-read a cold file page to fold a
        // constant. Its first architectural access owns the page-in wait.
        if (page == nullptr || !page->backing)
            return false;
        if (page->instructions ||
            (!page->file_cached && !page->backing->file_backed()) ||
            page->shared_writable ||
            page->backing->shared_write_tracking_enabled()) {
            return false;
        }
    }
    return true;
}

std::optional<ExecutableBackingIdentity>
AddressSpace::executable_backing_identity(
    std::uint32_t address, std::size_t size,
    ExecutableBackingResidency residency) const
{
    if (size == 0 || range_overflows(address, size))
        return std::nullopt;
    const auto end = page_range_end(address, size);
    auto lock = metadata_lock();

    std::vector<ContentIdentity> source_identities;
    std::vector<std::byte> layout_material;
    for (std::uint64_t base = page_base(address); base < end;
        base += page_size) {
        if (!has_read_only_execute_permission(page_permission_locked(base / page_size)))
            return std::nullopt;
        const auto page_address = static_cast<std::uint32_t>(base);
        const auto mapping_iterator = file_mapping_at_or_after_locked(page_address);
        if (mapping_iterator == file_mappings_.end() || mapping_iterator->first > page_address)
            return std::nullopt;
        const auto& mapping = mapping_iterator->second;
        // A transform can change instruction bytes while keeping the file identity.
        if (page_address >= mapping.end || !mapping.backing || mapping.transform ||
            atlas_pages_.contains(page_address) || mapping.mode != PageMappingMode::CopyOnWrite) {
            return std::nullopt;
        }

        // The file mapping remains as range metadata after a private write.  A
        // later mprotect(PROT_EXEC) must not make that detached page look like
        // the original immutable file cache again.  Shared aliases are likewise
        // mutable even when this particular virtual mapping is currently RX.
        const auto* page = find_page_locked(page_address);
        if (residency == ExecutableBackingResidency::Resident && !page)
            return std::nullopt;
        if (page != nullptr &&
            (page->instructions || !page->backing || !page->file_cached ||
                page->shared_writable ||
                page->backing->shared_write_tracking_enabled())) {
            return std::nullopt;
        }

        const auto file_offset =
            mapping.file_offset + (static_cast<std::uint64_t>(page_address) -
                                      mapping_iterator->first);
        const auto& identity = mapping.backing->content_identity;
        if (end - page_base(address) == page_size) {
            // All live eligibility checks above still run under the memory
            // metadata lock. Cache only the deterministic single-page digests.
            return ExecutableIdentityCache::current().get(identity, base, mapping.end, file_offset);
        }
        if (std::find(source_identities.begin(), source_identities.end(),
                identity) == source_identities.end()) {
            source_identities.push_back(identity);
        }
        append_u64(layout_material, base);
        append_u64(layout_material, mapping.end);
        append_u64(layout_material, file_offset);
        append_identity(layout_material, identity);
        // ContentIdentity protects the bytes. Runtime file generation remains
        // on GuestFileBacking for vnode/mutation/writeback isolation, but it is
        // not portable Guest execution semantics and must not affect this
        // digest.
    }

    if (source_identities.empty())
        return std::nullopt;
    std::vector<std::byte> content_material;
    content_material.reserve(
        source_identities.size() * ContentIdentity { }.digest.size());
    for (const auto& identity : source_identities) {
        append_identity(content_material, identity);
    }
    return ExecutableBackingIdentity { sha256(content_material),
        sha256(layout_material) };
}

bool AddressSpace::matches_immutable_file_data(std::uint32_t base,
    std::span<const ImmutableFileDataRange> ranges,
    const ImmutableFileView& source) const
{
    if (ranges.empty() || base % page_size != 0U)
        return false;
    auto lock = metadata_lock();
    auto mapping = file_mappings_.end();
    std::uint64_t previous_end = 0;
    std::uint64_t previous_page = std::uint64_t { 1 } << 32U;
    const Page* page = nullptr;
    const auto required = permission_bits(MemoryPermission::Read | MemoryPermission::Execute);
    for (const auto& data : ranges) {
        const auto end = std::uint64_t { data.offset } + data.size;
        if (data.size == 0U || data.offset < previous_end ||
            end > source.size() || end > (std::uint64_t { 1 } << 32U) - base)
            return false;
        previous_end = end;
        for (std::uint64_t offset = data.offset; offset < end;) {
            const auto address = std::uint64_t { base } + offset;
            const auto page_address = page_base(static_cast<std::uint32_t>(address));
            const auto in_page = address - page_address;
            const auto size = std::min<std::uint64_t>(end - offset, page_size - in_page);
            if (page_address != previous_page) {
                if (mapping == file_mappings_.end()) {
                    const auto after = file_mappings_.upper_bound(page_address);
                    if (after == file_mappings_.begin())
                        return false;
                    mapping = std::prev(after);
                } else {
                    while (std::next(mapping) != file_mappings_.end() &&
                        std::next(mapping)->first <= page_address)
                        ++mapping;
                }
                const auto flags = page_permission_locked(page_address / page_size);
                if ((flags & required) != required ||
                    (flags & permission_bits(MemoryPermission::Write)) != 0U)
                    return false;
                const auto& file = mapping->second;
                const auto file_page = offset - in_page;
                if (page_address < mapping->first || std::uint64_t { page_address } + page_size > file.end ||
                    file.mode != PageMappingMode::CopyOnWrite || file.transform ||
                    !file.backing || !file.backing->immutable_file_view ||
                    file.backing->content_identity != source.content_identity() ||
                    file.backing->immutable_file_view->content_identity() != source.content_identity() ||
                    file.file_offset > file_page ||
                    page_address - mapping->first != file_page - file.file_offset)
                    return false;
                page = find_page_locked(page_address);
                // Instruction-fetch overlays have separate storage. A private
                // data patch is acceptable only if every requested byte agrees.
                if (page && (!page->backing || page->externally_mutable_backing() ||
                        page->backing->shared_write_tracking_enabled()))
                    return false;
                previous_page = page_address;
            }
            // A patched page still borrows immutable bytes, but they no
            // longer necessarily match the original member's file offsets.
            if (page && (!page->file_cached || atlas_pages_.contains(page_address) ||
                    page->write_generation)) {
                const auto bytes = page->backing->bytes().subspan(
                    static_cast<std::size_t>(in_page), static_cast<std::size_t>(size));
                const auto original = source.range(offset, size);
                if (original.size() != size || !std::ranges::equal(bytes, original))
                    return false;
            }
            offset += size;
        }
    }
    return true;
}

std::uint64_t AddressSpace::executable_code_generation() const noexcept
{
    return executable_code_generation_.load(std::memory_order_acquire);
}

std::uint64_t
AddressSpace::translation_profile_mapping_generation() const noexcept
{
    return translation_profile_mapping_generation_.load(
        std::memory_order_acquire);
}

bool AddressSpace::compare_exchange8(
    std::uint32_t address, std::uint8_t expected, std::uint8_t value,
    const ExecutionMemoryContext* context)
{
    return compare_exchange_integer(address, expected, value, nullptr, context);
}
bool AddressSpace::compare_exchange16(
    std::uint32_t address, std::uint16_t expected, std::uint16_t value,
    const ExecutionMemoryContext* context)
{
    return compare_exchange_integer(address, expected, value, nullptr, context);
}
bool AddressSpace::compare_exchange32(
    std::uint32_t address, std::uint32_t expected, std::uint32_t value,
    const ExecutionMemoryContext* context)
{
    return compare_exchange_integer(address, expected, value, nullptr, context);
}
bool AddressSpace::compare_exchange64(
    std::uint32_t address, std::uint64_t expected, std::uint64_t value,
    const ExecutionMemoryContext* context)
{
    return compare_exchange_integer(address, expected, value, nullptr, context);
}

std::optional<std::uint8_t> AddressSpace::exchange8(
    std::uint32_t address, std::uint8_t value,
    const ExecutionMemoryContext* context)
{
    return exchange_integer(address, value, context);
}

std::optional<std::uint32_t> AddressSpace::exchange32(
    std::uint32_t address, std::uint32_t value,
    const ExecutionMemoryContext* context)
{
    return exchange_integer(address, value, context);
}

bool AddressSpace::mapped(std::uint32_t address, std::size_t size) const
{
    auto lock = read_lock();
    return range_accessible_locked(address, size, MemoryPermission::None);
}

bool AddressSpace::track_write_generation(
    std::uint32_t address, std::size_t size)
{
    if (size == 0 || range_overflows(address, size))
        return false;
    auto lock = write_lock();
    if (!range_accessible_locked(address, size, MemoryPermission::None)) {
        return false;
    }
    invalidate_canonical_validation_locked();
    TrackedWriteRange tracked { address,
        static_cast<std::uint64_t>(address) + size };
    for (std::size_t index = 0; index < tracked_write_ranges_.size();) {
        const auto& existing = tracked_write_ranges_[index];
        if (tracked.end < existing.begin || existing.end < tracked.begin) {
            ++index;
            continue;
        }
        tracked.begin = std::min(tracked.begin, existing.begin);
        tracked.end = std::max(tracked.end, existing.end);
        tracked_write_ranges_.erase(
            tracked_write_ranges_.begin() + static_cast<std::ptrdiff_t>(index));
        index = 0;
    }
    tracked_write_ranges_.push_back(tracked);
    std::ranges::sort(tracked_write_ranges_, { },
        [](const TrackedWriteRange& range) { return range.begin; });
    const auto initial_tracking_epoch =
        GuestPageBacking::shared_write_tracking_epoch();
    std::size_t tracking_transitions = 0;
    bool has_shared_backing = false;
    const auto tracking_end = page_range_end(address, size);
    for (std::uint64_t base = page_base(address); base < tracking_end;
        base += page_size) {
        write_tracked_pages_.insert(static_cast<std::uint32_t>(base));
        auto* page = find_page_locked(static_cast<std::uint32_t>(base));
        if (page == nullptr || !page->shared_writable || !page->backing)
            continue;
        if (page->backing->enable_shared_write_tracking())
            ++tracking_transitions;
        has_shared_backing = true;
    }
    if (has_shared_backing) {
        finish_shared_write_tracking_locked(
            initial_tracking_epoch, tracking_transitions, true);
    }
    refresh_jit_page_range_locked(page_base(address), tracking_end);
    return true;
}

std::optional<std::uint64_t> AddressSpace::range_write_generation(
    std::uint32_t address, std::size_t size) const
{
    if (size == 0 || range_overflows(address, size))
        return std::nullopt;
    const auto first = page_base(address);
    const auto last =
        page_base(address + static_cast<std::uint32_t>(size - 1U));
    auto lock = read_lock();
    if (!range_accessible_locked(address, size, MemoryPermission::None)) {
        return std::nullopt;
    }
    std::uint64_t generation = 0;
    for (std::uint64_t base = first; base <= last; base += page_size) {
        const auto* page = find_page_locked(static_cast<std::uint32_t>(base));
        if (page != nullptr)
            generation = std::max(generation, page->write_generation);
    }
    return generation;
}

bool AddressSpace::publish_write_generation(
    std::uint32_t address, std::size_t size)
{
    if (size == 0 || range_overflows(address, size))
        return size == 0;
    const auto end = static_cast<std::uint64_t>(address) + size;
    auto lock = write_lock();
    if (!range_accessible_locked(address, size, MemoryPermission::None))
        return false;

    ensure_unique_page_map_locked();
    const auto generation = ++write_generation_;
    const auto first = page_base(address);
    const auto page_end = page_range_end(address, size);
    restore_cold_range_locked(first, page_end);
    immutable_change_locked(first, page_end, true);
    for (std::uint64_t base = first; base < page_end; base += page_size) {
        const auto current = static_cast<std::uint32_t>(base);
        auto* page = find_page_locked(current);
        if (page == nullptr || !page->backing)
            continue;
        page->write_generation = generation;
        page->backing->publish_shared_write();
        note_native_page_change_locked(current);
    }
    if (vm_map_.overlaps(address, end, MemoryPermission::Execute)) {
        bump_executable_content_generation_locked();
        bump_executable_code_generation_locked();
    }
    return true;
}

std::optional<AddressSpace::WriteGenerationChanges>
AddressSpace::write_generation_changes(std::uint32_t address, std::size_t size,
    std::uint64_t after_generation) const
{
    if (size == 0 || range_overflows(address, size))
        return std::nullopt;
    const auto requested_begin = static_cast<std::uint64_t>(address);
    const auto requested_end = requested_begin + size;
    const auto first = page_base(address);
    const auto end = page_range_end(address, size);
    auto lock = read_lock();
    if (!range_accessible_locked(address, size, MemoryPermission::None))
        return std::nullopt;

    WriteGenerationChanges result;
    for (std::uint64_t base = first; base < end; base += page_size) {
        const auto* page = find_page_locked(static_cast<std::uint32_t>(base));
        const auto generation = page ? page->write_generation : 0U;
        result.generation = std::max(result.generation, generation);
        if (generation <= after_generation)
            continue;
        const auto dirty_begin = std::max(base, requested_begin);
        const auto dirty_end = std::min(base + page_size, requested_end);
        if (dirty_end <= dirty_begin)
            continue;
        if (!result.ranges.empty()) {
            auto& previous = result.ranges.back();
            const auto previous_end =
                static_cast<std::uint64_t>(previous.address) + previous.size;
            if (previous_end == dirty_begin) {
                previous.size +=
                    static_cast<std::uint32_t>(dirty_end - dirty_begin);
                continue;
            }
        }
        result.ranges.push_back(
            WrittenRange { static_cast<std::uint32_t>(dirty_begin),
                static_cast<std::uint32_t>(dirty_end - dirty_begin) });
    }
    return result;
}

std::optional<AddressSpace::SharedWriteGenerationChanges>
AddressSpace::shared_write_generation_changes(std::uint32_t address,
    std::size_t size,
    std::span<const std::uint64_t> after_page_generations) const
{
    if (size == 0 || range_overflows(address, size))
        return std::nullopt;
    const auto requested_begin = static_cast<std::uint64_t>(address);
    const auto requested_end = requested_begin + size;
    const auto first = page_base(address);
    const auto end = page_range_end(address, size);
    auto lock = read_lock();
    if (!range_accessible_locked(address, size, MemoryPermission::None))
        return std::nullopt;

    SharedWriteGenerationChanges result;
    const auto range_page_count =
        static_cast<std::size_t>((end - first) / page_size);
    result.page_generations.reserve(range_page_count);
    const auto has_baseline = after_page_generations.size() == range_page_count;
    std::size_t page_index = 0;
    for (std::uint64_t base = first; base < end; base += page_size) {
        const auto* page = find_page_locked(static_cast<std::uint32_t>(base));
        const auto generation = page && page->backing
                                    ? page->backing->shared_write_generation()
                                    : 0U;
        result.page_generations.push_back(generation);
        const auto changed =
            !has_baseline || generation != after_page_generations[page_index];
        ++page_index;
        if (!changed)
            continue;
        const auto dirty_begin = std::max(base, requested_begin);
        const auto dirty_end = std::min(base + page_size, requested_end);
        if (dirty_end <= dirty_begin)
            continue;
        if (!result.ranges.empty()) {
            auto& previous = result.ranges.back();
            const auto previous_end =
                static_cast<std::uint64_t>(previous.address) + previous.size;
            if (previous_end == dirty_begin) {
                previous.size +=
                    static_cast<std::uint32_t>(dirty_end - dirty_begin);
                continue;
            }
        }
        result.ranges.push_back(
            WrittenRange { static_cast<std::uint32_t>(dirty_begin),
                static_cast<std::uint32_t>(dirty_end - dirty_begin) });
    }
    return result;
}

std::size_t AddressSpace::mapped_page_count() const
{
    return mapped_page_count_.load();
}

void AddressSpace::record_resident_page_locked()
{
    // The gate serializes writers. These counters publish no page data.
    const auto current = resident_current_.load(std::memory_order_relaxed) + 1;
    if (current > resident_maximum_.load(std::memory_order_relaxed))
        resident_maximum_.store(current, std::memory_order_relaxed);
    resident_current_.store(current, std::memory_order_relaxed);
}

AddressSpace::ResidentPageStatistics AddressSpace::resident_page_statistics() const
{
    const auto current = resident_current_.load();
    return { current, std::max(current, resident_maximum_.load()) };
}

std::size_t AddressSpace::resident_page_count() const
{
    return resident_page_statistics().current;
}

std::size_t AddressSpace::shared_page_count() const
{
    auto lock = read_lock();
    // Diagnostics count live peers. Only the sticky flag may authorize mutation.
    const bool shared_metadata = pages_.use_count() > 1;
    std::size_t count = 0;
    visit_pages_locked(0, std::uint64_t { 1 } << 32U, [&](std::uint32_t, const Page& page) {
        if (page.backing && (shared_metadata || page.backing.use_count() != 1))
            ++count;
    });
    return count;
}

std::size_t AddressSpace::cached_file_mapping_count() const
{
    auto lock = read_lock();
    std::size_t count = 0;
    visit_pages_locked(0, std::uint64_t { 1 } << 32U, [&](std::uint32_t, const Page& page) {
        count += page.file_cached;
    });
    return count;
}

std::size_t AddressSpace::cached_file_page_count() const
{
    return file_page_cache_->page_count();
}

FilePageCacheStats AddressSpace::file_page_cache_stats() const
{
    return file_page_cache_->stats();
}

std::size_t AddressSpace::mapping_region_count() const
{
    auto lock = read_lock();
    return vm_map_.region_count();
}

std::optional<AddressSpace::MappingRegion>
AddressSpace::mapping_region_at_or_after(std::uint32_t address) const
{
    auto lock = read_lock();
    return vm_map_.cached_region_at_or_after(address);
}

std::unique_ptr<AddressSpace> AddressSpace::clone() const
{
    std::unique_lock source_lock { mutex_, std::defer_lock };
    if (!owns_exclusive_access())
        source_lock.lock();
    // The fork map is shared, whereas cold records belong to one VM.
    const_cast<AddressSpace*>(this)->restore_cold_range_locked(0, std::uint64_t { 1 } << 32U);
    const auto non_copy_regions = vm_map_.non_copy_regions();
    auto* source = const_cast<AddressSpace*>(this);

    // VM_INHERIT_SHARE needs a common owner for future first writes. Named
    // objects already have one, even across disjoint or coalesced VM regions.
    for (const auto& region : non_copy_regions) {
        if (region.inheritance != VmInheritance::Share)
            continue;
        std::uint64_t cursor = region.address;
        for (auto it = file_mapping_at_or_after_locked(region.address);
             it != file_mappings_.end() && it->first < region.end; ++it) {
            const auto& file = it->second;
            if (!file.backing->shared_anonymous_pages || file.needs_copy ||
                file.mode != PageMappingMode::Shared)
                continue;
            if (cursor < it->first && !source->share_pages_locked(
                    static_cast<std::uint32_t>(cursor), it->first, nullptr))
                return nullptr;
            cursor = file.end;
        }
        if (cursor < region.end && !source->share_pages_locked(
                static_cast<std::uint32_t>(cursor), region.end, nullptr))
            return nullptr;
    }

    // Sharing the initial owners avoids constructing and discarding a fresh
    // cache and page map. share_pages_locked above may have detached pages_.
    auto result = std::unique_ptr<AddressSpace>(new AddressSpace(pages_, file_page_cache_));
    // Fork can change the write eligibility of every parent-private backing.
    invalidate_native_mirrors_locked();
    result->vm_map_ = vm_map_;
    for (const auto& [base, extent] : anonymous_extents_)
        result->anonymous_extents_.emplace_hint(result->anonymous_extents_.end(),
            base, AnonymousExtent { extent.end });
    result->translation_profile_map_ = translation_profile_map_;
    std::size_t non_copy_index = 0;
    constexpr auto write = permission_bits(MemoryPermission::Write);
    // A local slot pins its arena even after the native session ends.
    // Avoid fetching every backing's cold metadata on ordinary JIT forks.
    const bool check_slots = native_memory_session_ || imported_native_slots_ ||
        std::ranges::any_of(native_canonical_arenas_, [](const auto& arena) { return bool(arena); });
    const auto inherit_page = [&](std::uint32_t address, Page& page) {
        if (!page.backing)
            return;
        // A stopped native helper can still pin a slot after its session
        // ends. Replacing the backing requires a full refresh, even for
        // mappings that will be omitted from the child.
        const bool native = check_slots && page.backing->native_slot();
        if (native)
            page.backing = copy_page_backing(page);
        while (non_copy_index < non_copy_regions.size() &&
               non_copy_regions[non_copy_index].end <= address) {
            ++non_copy_index;
        }
        const auto absent_from_child =
            non_copy_index < non_copy_regions.size() &&
            non_copy_regions[non_copy_index].address <= address &&
            non_copy_regions[non_copy_index].end > address &&
            non_copy_regions[non_copy_index].inheritance ==
                VmInheritance::None;
        if (!absent_from_child && !page.shared_writable) {
            page.backing->mark_copy_on_write_shared();
            const bool was_cow = page.copy_on_write_possible;
            // Direct writes are impossible on a private COW page. A VM
            // write charge, however, can precede a failed multi-page store
            // or survive VM_PROT_COPY. Preserve fork's pmap accounting.
            if (!was_cow || (vm_translation_locked(address / page_size) & write)) {
                source->trim_vm_translations_locked(address,
                    static_cast<std::uint64_t>(address) + page_size,
                    static_cast<std::uint8_t>(7U & ~static_cast<unsigned>(write)));
            }
            if (!was_cow) {
                page.copy_on_write_possible = true;
                if (!native)
                    source->refresh_jit_page_locked(address, JitPageRefresh::RevokeWrite);
            }
        }
        if (native)
            source->refresh_jit_page_locked(address, JitPageRefresh::All, &page);
    };
    visit_pages_locked(0, std::uint64_t { 1 } << 32U, inherit_page);
    pages_->shared.store(true, std::memory_order_release);
    result->resident_current_ = resident_current_.load();
    result->mapped_page_count_ = mapped_page_count_.load();
    result->file_mappings_ = file_mappings_;
    result->file_mapping_hint_ = result->file_mappings_.end();
    result->pager_span_.store(pager_span_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    result->atlas_pages_ = atlas_pages_;
    result->native_shared_read_counts_ = native_shared_read_counts_;
    result->native_shared_write_counts_ = native_shared_write_counts_;
    result->native_shared_read_mask_ = native_shared_read_mask();
    result->native_shared_write_mask_ = native_shared_write_mask();
    result->page_permissions_ = page_permissions_;
    source->shared_permission_chunks_.set();
    result->shared_permission_chunks_.set();
    result->tracked_write_ranges_ = tracked_write_ranges_;
    result->write_tracked_pages_ = write_tracked_pages_;
    result->write_generation_ = write_generation_;
    result->executable_content_generation_.store(
        executable_content_generation_.load(std::memory_order_acquire),
        std::memory_order_release);
    result->translation_profile_mapping_generation_.store(
        translation_profile_mapping_generation_.load(
            std::memory_order_acquire),
        std::memory_order_release);
    // Never copy pending host observers or their per-page read lists.
    for (const auto& lease : mapping_leases_) {
        if (!lease.second.observation_only)
            result->mapping_leases_.insert(result->mapping_leases_.end(), lease);
    }
    result->next_mapping_lease_token_ = next_mapping_lease_token_;
    result->immutable_cache_ = immutable_cache_;
    if (immutable_guard()) {
        // The child must verify its own mappings and inherited overlays.
        auto child = std::make_unique<SharedImmutableCodeGuard>(*immutable_cache_);
        for (std::size_t i = 0; i < child->excluded_pages.size(); ++i)
            child->excluded_pages[i].store(guard_storage_->excluded_pages[i].load());
        if (guard_storage_->mismatched)
            child->reject_mapping();
        result->guard_storage_ = std::move(child);
        result->immutable_guard_.store(result->guard_storage_.get());
    }
    result->file_pager_ = file_pager_;
    result->shared_file_writer_ = shared_file_writer_;
    result->native_image_probe_address_ = native_image_probe_address_;
    result->native_release_store_ = native_release_store_;
    result->native_fast_traps_ = native_fast_traps_;

    result->exclusive_write_tracked_pages_ = exclusive_write_tracked_pages_;
    result->exclusive_write_backings_ = exclusive_write_backings_;
    result->exclusive_write_backing_keys_ = exclusive_write_backing_keys_;
    result->exclusive_write_tracking_active_.store(
        !result->exclusive_write_tracked_pages_.empty(),
        std::memory_order_release);
    result->parallel_access_ = parallel_access_;
    result->jit_page_table_enabled_ = jit_page_table_enabled_;

    // VM_INHERIT_NONE removes the complete mapping from the child while the
    // parent's interval and resident backing remain intact.
    for (const auto& region : non_copy_regions) {
        if (region.inheritance != VmInheritance::None)
            continue;
        result->invalidate_mapping_leases_locked(region.address, region.end);
        result->unmap_range_locked(region.address, region.end, false);
    }
    // Fork starts a new pmap lifetime, excluding VM_INHERIT_NONE pages and
    // the parent's historical high-water mark.
    result->resident_maximum_ = result->resident_current_.load();
    return result;
}

void AddressSpace::add_page_permissions_locked(
    std::uint32_t address, std::uint64_t end, MemoryPermission permissions)
{
    ++native_layout_generation_;
    restore_cold_range_locked(address, end);
    note_canonical_range_change_locked(address, end);
    const auto bits = permission_bits(permissions);
    const auto first_page = static_cast<std::size_t>(address / page_size);
    const auto after_page = static_cast<std::size_t>(end / page_size);
    for (auto page = first_page; page < after_page;) {
        const auto chunk_index = page / page_permission_chunk_size;
        const auto chunk_begin = page % page_permission_chunk_size;
        const auto chunk_end = std::min(
            page_permission_chunk_size - chunk_begin, after_page - page);
        const auto flags = static_cast<std::uint8_t>(mapped_page_flag | bits);
        const bool empty = !page_permissions_[chunk_index];
        auto& chunk = writable_page_permission_chunk_locked(page);
        if (empty) {
            std::fill_n(chunk.begin() + static_cast<std::ptrdiff_t>(chunk_begin), chunk_end, flags);
        } else {
            for (auto index = chunk_begin; index < chunk_begin + chunk_end; ++index)
                chunk[index] |= flags;
        }
        page += chunk_end;
    }
}

void AddressSpace::set_page_permissions_locked(
    std::uint32_t address, std::uint64_t end, MemoryPermission permissions)
{
    ++native_layout_generation_;
    restore_cold_range_locked(address, end);
    note_canonical_range_change_locked(address, end);
    const auto flags = static_cast<std::uint8_t>(
        mapped_page_flag | permission_bits(permissions));
    trim_vm_translations_locked(address, end, permission_bits(permissions));
    const auto first_page = static_cast<std::size_t>(address / page_size);
    const auto after_page = static_cast<std::size_t>(end / page_size);
    for (auto page = first_page; page < after_page;) {
        const auto chunk_index = page / page_permission_chunk_size;
        const auto chunk_begin = page % page_permission_chunk_size;
        const auto chunk_end = std::min(
            page_permission_chunk_size - chunk_begin, after_page - page);
        auto& chunk = page_permissions_[chunk_index];
        if (chunk_end == page_permission_chunk_size && permission_bits(permissions) < 8) {
            // Large cache mappings repeat the same complete chunks in
            // every process. Detach before the first partial edit.
            static const auto uniform = [] {
                std::array<std::shared_ptr<PagePermissionChunk>, 8> chunks;
                for (unsigned i = 0; i < chunks.size(); ++i) {
                    chunks[i] = std::make_shared<PagePermissionChunk>();
                    chunks[i]->fill(static_cast<std::uint8_t>(mapped_page_flag | i));
                }
                return chunks;
            }();
            chunk = uniform[permission_bits(permissions)];
            shared_permission_chunks_.set(chunk_index);
            page += chunk_end;
            continue;
        }
        auto& writable = writable_page_permission_chunk_locked(page);
        std::fill_n(writable.begin() + static_cast<std::ptrdiff_t>(chunk_begin), chunk_end, flags);
        page += chunk_end;
    }
}

void AddressSpace::clear_page_permissions_locked(
    std::uint32_t address, std::uint64_t end)
{
    ++native_layout_generation_;
    note_canonical_range_change_locked(address, end);
    trim_vm_translations_locked(address, end, 0U);
    const auto first_page = static_cast<std::size_t>(address / page_size);
    const auto after_page = static_cast<std::size_t>(end / page_size);
    for (auto page = first_page; page < after_page;) {
        const auto chunk_index = page / page_permission_chunk_size;
        const auto chunk_begin = page % page_permission_chunk_size;
        const auto chunk_end = std::min(
            page_permission_chunk_size - chunk_begin, after_page - page);
        auto& chunk = page_permissions_[chunk_index];
        if (chunk_end == page_permission_chunk_size) {
            chunk.reset();
            shared_permission_chunks_.reset(chunk_index);
        } else if (chunk) {
            auto& writable = writable_page_permission_chunk_locked(page);
            std::fill_n(writable.begin() + static_cast<std::ptrdiff_t>(chunk_begin),
                chunk_end, std::uint8_t { });
            if (empty_after_clear(writable, chunk_begin, chunk_end)) {
                chunk.reset();
                shared_permission_chunks_.reset(chunk_index);
            }
        }
        page += chunk_end;
    }
}

AddressSpace::PagePermissionChunk&
AddressSpace::writable_page_permission_chunk_locked(std::size_t page_index)
{
    const auto index = page_index / page_permission_chunk_size;
    auto& chunk = page_permissions_[index];
    if (!chunk)
        chunk = std::make_shared<PagePermissionChunk>();
    else if (!shared_permission_chunks_.test(index))
        return *chunk;
    else
        chunk = std::make_shared<PagePermissionChunk>(*chunk);
    shared_permission_chunks_.reset(index);
    return *chunk;
}

} // namespace ilemu
