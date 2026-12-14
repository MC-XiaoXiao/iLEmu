/* SPDX-License-Identifier: MPL-2.0 */

#include "execution/native_memory.hpp"
#include "foundation/address_space.hpp"
#include "foundation/native_host_load_guard.hpp"
#include "foundation/native_canonical_storage.hpp"
#include "jit_backend_capabilities.hpp"
#include "native_file_visibility.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>
#include <shared_mutex>
#include <utility>
#include <variant>

namespace ilemu {
namespace {
std::shared_mutex native_execution_admission;

class NativeAdmission {
public:
    explicit NativeAdmission(AddressSpace& memory) : access_ { memory }
    {
        // Recheck under this task's memory gate because admission may have
        // changed between scheduling and acquisition. Alias-capable guests
        // run alone until their writes have been published.
        if (memory.native_has_writable_aliases())
            admission_.emplace<std::unique_lock<std::shared_mutex>>(native_execution_admission);
        else
            admission_.emplace<std::shared_lock<std::shared_mutex>>(native_execution_admission);
    }

private:
    AddressSpace::ExclusiveAccess access_;
    std::variant<std::monostate, std::shared_lock<std::shared_mutex>,
        std::unique_lock<std::shared_mutex>> admission_;
};

class SoftwareAssistLease final : public execution::NativeSoftwareAssistLease {
public:
    explicit SoftwareAssistLease(AddressSpace& memory) : admission_ { memory } {}

private:
    NativeAdmission admission_;
};

constexpr auto native_permission(execution::NativeAccess access)
{
    return static_cast<MemoryPermission>(access);
}

constexpr auto native_page_base(std::uint32_t address)
{
    return address & ~(AddressSpace::page_size - 1U);
}

static_assert(execution::native_page_size == AddressSpace::page_size);
static_assert(native_permission(execution::NativeAccess::Read) ==
    MemoryPermission::Read);
static_assert(native_permission(execution::NativeAccess::Write) ==
    MemoryPermission::Write);
static_assert(native_permission(execution::NativeAccess::Execute) ==
    MemoryPermission::Execute);
}

class AddressSpace::NativeLease final : public execution::NativeMemoryLease {
public:
    NativeLease(AddressSpace& memory, std::optional<MemoryFault>& fault)
        : memory_ { memory }
        , admission_ { memory }
        , fault_ { fault }
    {
    }

    std::unique_ptr<execution::NativeMemorySession>& session() noexcept override
    {
        return memory_.native_memory_session_;
    }

    std::optional<std::uint32_t> image_probe_address() const noexcept override
    {
        return memory_.native_image_probe_address_;
    }

    bool allows_initial_image_retry() const noexcept override
    {
        const auto address = image_probe_address();
        return !memory_.native_exec_after_worker_ && address && *address != 0 &&
            *address == native_page_base(*address) &&
            memory_.range_accessible_locked(*address, page_size,
                MemoryPermission::Read | MemoryPermission::Execute);
    }

    std::optional<std::uint32_t> host_image_overlap(
        std::span<const execution::NativeHostLoad> loads) const override
    {
        return native_load_conflict(memory_.vm_map_, loads);
    }

    execution::NativePageResult snapshot_page(
        std::uint32_t address, execution::NativeAccess access) override
    {
        const auto permission = native_permission(access);
        TaskVmEvents::Scope actor { memory_.task_vm_events() };
        if (!memory_.prepare_file_access(address, 1, permission))
            return { .fault = execution_fault(address, permission, 5U) };

        memory_.account_vm_access_locked(address, 1, permission, true);
        if (!memory_.range_accessible_locked(address, 1, permission)) {
            const auto mapped = memory_.range_accessible_locked(
                address, 1, MemoryPermission::None);
            fault_ = MemoryFault { address, 1, permission,
                "unmapped address or protection failure" };
            return { .fault = execution_fault(address, permission, mapped ? 13U : 5U) };
        }

        if (memory_.range_needs_file_fault_locked(address, 1) &&
            !memory_.fault_file_pages(address, 1)) {
            fault_ = MemoryFault { address, 1, permission, "file page fault failed" };
            return { .fault = execution_fault(address, permission, 5U) };
        }

        const auto base = native_page_base(address);
        if (permission == MemoryPermission::Write) {
            const auto* page = memory_.find_page_locked(base);
            constexpr auto rw = unsigned(MemoryPermission::Read | MemoryPermission::Write);
            const bool demand_zero = (!page || (!page->backing && !page->instructions)) &&
                translated_permissions(base, page) == rw && !memory_.find_file_mapping_locked(base);
            if (demand_zero || (page && page->copy_may_observe_shared)) {
                // Materialize an anonymous page on the actual store fault so
                // its first snapshot can use private write guards. A COW page
                // observing a shared writer must also detach before retrying.
                // Only commit_dirty_page publishes the write.
                auto* target = memory_.ensure_page_locked(base);
                static_cast<void>(memory_.writable_backing_locked(*target, nullptr, true));
                memory_.refresh_jit_page_locked(base);
            }
        }
        if (auto page = refresh_page(base))
            return { .page = std::move(page) };
        return { .incompatibility =
            "the guest page has a separate instruction overlay" };
    }

    std::optional<execution::NativePage> refresh_page(std::uint32_t base) override
    {
        if (base != native_page_base(base) ||
            !memory_.range_accessible_locked(base, 1, MemoryPermission::None))
            return {};
        const auto* page = memory_.find_page_locked(base);
        if (page && page->instructions)
            return {};

        const auto permissions = translated_permissions(base, page);
        if (permissions == 0)
            return {};

        execution::NativePage result { .permissions = permissions };
        if (page && page->backing) {
            auto& backing = *page->backing;
            const auto shares_writes = has_writable_aliases(*page);
            if (shares_writes && !backing.shared_write_tracking_enabled()) {
                const auto epoch = GuestPageBacking::shared_write_tracking_epoch();
                const auto changed = backing.enable_shared_write_tracking();
                memory_.finish_shared_write_tracking_locked(epoch, changed ? 1U : 0U, true);
            }
            auto lock = backing.lock_instruction_read();
            if (shares_writes && can_track_external_writes(backing)) {
                result.external_write_token = backing.pin_shared_write_generation();
                result.external_write_generation = result.external_write_token->load(
                    std::memory_order_acquire);
            }
            std::ranges::copy(backing.bytes(), result.bytes.begin());
            result.storage = backing.storage_identity();
            result.write_generation = page->write_generation;
            result.shared_write_generation = backing.shared_write_generation();
            result.private_write_safe = private_write_safe(*page, permissions);
            result.private_read_safe = private_read_safe(*page, base, permissions);
            if (shares_writes)
                result.shared_storage = result.storage;
            const auto& release = memory_.native_release_store_;
            if (release && native_page_base(release->entry) == base &&
                !shares_writes && permissions == unsigned(
                    MemoryPermission::Read | MemoryPermission::Execute) &&
                !memory_.range_accessible_locked(base, page_size, MemoryPermission::Write))
                prepare_release_store(result.bytes, *release);
        } else if (memory_.find_file_mapping_locked(base)) {
            return {};
        }
        if (memory_.native_write_tracked_pages_.insert(base))
            memory_.refresh_jit_page_locked(base);
        return result;
    }

    bool is_page_current(
        std::uint32_t base, const execution::NativePage& snapshot) const override
    {
        if (!memory_.native_write_tracked_pages_.contains(base))
            return false;
        const auto* page = memory_.find_page_locked(base);
        if (translated_permissions(base, page) != snapshot.permissions)
            return false;
        if (!page || !page->backing)
            return snapshot.storage == 0;
        if (page->instructions)
            return false;
        const auto& backing = *page->backing;
        const auto storage = backing.storage_identity();
        const auto shares_writes = has_writable_aliases(*page);
        return storage == snapshot.storage &&
               (shares_writes ? storage : 0) == snapshot.shared_storage &&
               (!shares_writes || backing.shared_write_tracking_enabled()) &&
               page->write_generation == snapshot.write_generation &&
               backing.shared_write_generation() == snapshot.shared_write_generation &&
               private_write_safe(*page, snapshot.permissions) == snapshot.private_write_safe &&
               private_read_safe(*page, base, snapshot.permissions) == snapshot.private_read_safe;
    }

    std::optional<std::uint64_t> descriptor_write_generation() const noexcept override
    {
        return native_descriptor_write_generation();
    }

    std::optional<std::uint64_t> tracked_write_generation() const noexcept override
    {
        return native_tracked_write_generation();
    }

    std::optional<CanonicalPage> offer_unobserved_canonical_page(std::uint32_t base) override
    {
        auto* page = memory_.find_page_locked(base);
        if (!canonical_enabled() || base < 0x10000U || base != native_page_base(base) ||
            !canonical_eligible_page(base, page))
            return {};
        const auto* file = memory_.find_file_mapping_locked(base);
        if (file && !detached_private_file(*file, *page))
            return {};
        if (!page->backing->native_slot()) {
            auto slot = allocate_canonical_slot();
            if (!slot)
                return {};
            std::ranges::copy(page->backing->bytes(), slot->bytes().begin());
            auto backing = std::make_shared<GuestPageBacking>(std::move(slot));
            memory_.native_write_tracked_pages_.insert(base);
            page->backing = std::move(backing);
            memory_.note_native_page_change_locked(base);
            memory_.refresh_jit_page_locked(base);
        }
        try {
            memory_.native_canonical_tracked_pages_.insert(base);
        } catch (const std::bad_alloc&) {
            // Losing the sparse index only disables the fast validation.
            memory_.native_canonical_epoch_.store(UINT64_MAX, std::memory_order_relaxed);
        }
        const auto& slot = page->backing->native_slot();
        return CanonicalPage { slot, page->backing->storage_identity(),
            slot->descriptor(), static_cast<std::uint32_t>(slot->offset()), base, true,
            file ? memory_.native_file_copy_revision_ : 0 };
    }

    std::optional<CanonicalObserverStamp> canonical_observer_stamp() const noexcept override
    {
        const auto epoch = memory_.native_canonical_epoch_.load(std::memory_order_relaxed);
        const auto file_revision = memory_.native_file_copy_revision_;
        if (!canonical_enabled() || epoch == UINT64_MAX || file_revision == UINT64_MAX)
            return {};
        return CanonicalObserverStamp { epoch, file_revision };
    }

    void validate_unobserved_canonical_pages(std::span<CanonicalPage> pages) const override
    {
        const bool enabled = canonical_enabled();
        const auto file_copy_revision = memory_.native_file_copy_revision_;
        for (auto& mapping : pages)
            mapping.permitted = enabled && validate_canonical_page(mapping, file_copy_revision);
    }

    void refresh_unobserved_canonical_pages(std::span<CanonicalPage> pages,
        std::optional<CanonicalObserverStamp> previous) override
    {
        const auto current = canonical_observer_stamp();
        if (!current) {
            validate_unobserved_canonical_pages(pages);
            return;
        }

        // Take the groups under the exclusive memory gate. Concurrent
        // reservation lookups can set bits while sharing that gate, but no
        // lookup can race this consumption or the actual RUN.
        std::array<std::uint64_t, canonical_dirty_words> changed;
        std::uint64_t any = 0;
        for (std::size_t i = 0; i < changed.size(); ++i) {
            auto& word = memory_.native_canonical_dirty_groups_[i];
            changed[i] = word.load(std::memory_order_relaxed);
            if (changed[i])
                word.store(0, std::memory_order_relaxed);
            any |= changed[i];
        }
        const auto all = memory_.native_canonical_dirty_all_.load(std::memory_order_relaxed);
        if (all)
            memory_.native_canonical_dirty_all_.store(false, std::memory_order_relaxed);
        const auto checked = std::exchange(memory_.native_canonical_checked_epoch_, (*current)[0]);
        if (all || !any || !previous || (*previous)[0] != checked ||
            (*previous)[1] != (*current)[1]) {
            validate_unobserved_canonical_pages(pages);
            return;
        }

        // Colliding addresses cause extra validation; all other groups keep
        // their previous results. The runner only reuses an exact stamp once
        // every denied alias has been unmapped.
        for (auto& mapping : pages) {
            const auto group = canonical_dirty_group(mapping.base);
            if (changed[group / 64U] & (std::uint64_t { 1 } << (group % 64U)))
                mapping.permitted = validate_canonical_page(mapping, (*current)[1]);
        }
    }

    bool commit_dirty_page(std::uint32_t base,
        const execution::NativePageBytes& original,
        const execution::NativePageBytes& incoming) override
    {
        if (base != native_page_base(base) ||
            !memory_.range_accessible_locked(base, page_size, MemoryPermission::Write))
            return false;
        auto* page = memory_.ensure_page_locked(base);
        if (!page || page->instructions)
            return false;

        TaskVmEvents::Scope actor { memory_.task_vm_events() };
        const bool private_page = private_write_safe(*page, translated_permissions(base, page));
        auto& backing = memory_.writable_backing_locked(*page, nullptr, true);
        auto lock = backing.lock_instruction_write(page->shared_writable);
        auto& bytes = backing.writable_bytes();
        if (private_page) {
            std::ranges::copy(incoming, bytes.begin());
        } else {
            // Merge into the live backing under its write lock. Most
            // cache lines were either untouched by the runner or have no
            // competing writes. Only overlapping changes need a byte merge.
            constexpr std::size_t block = 64;
            static_assert(page_size % block == 0);
            for (std::size_t offset = 0; offset < page_size; offset += block) {
                const auto* before = original.data() + offset;
                const auto* after = incoming.data() + offset;
                if (std::memcmp(before, after, block) == 0)
                    continue;
                auto* current = bytes.data() + offset;
                if (std::memcmp(before, current, block) == 0) {
                    std::memcpy(current, after, block);
                    continue;
                }
                for (std::size_t i = 0; i < block; ++i) {
                    if (after[i] != before[i])
                        current[i] = after[i];
                }
            }
        }
        // The write guard identifies a page. A store can write the original
        // value at one address while another store changes a different byte.
        memory_.mark_shared_backing_written_locked(*page, 0, page_size);
        memory_.release_exclusive_write_tracking_locked(base, page_size);
        memory_.refresh_jit_page_locked(base);
        memory_.mark_written_locked(base, page_size);
        return true;
    }

    bool commit_dirty_aliases(std::span<const std::uint32_t> writers,
        const execution::NativePageBytes& original,
        const execution::NativePageBytes& incoming) override
    {
        if (writers.empty())
            return false;
        if (writers.size() == 1)
            return commit_dirty_page(writers.front(), original, incoming);

        constexpr auto rw = unsigned(MemoryPermission::Read | MemoryPermission::Write);
        std::uint64_t storage = 0;
        for (std::size_t i = 0; i < writers.size(); ++i) {
            const auto base = writers[i];
            if (base != native_page_base(base) || (i && base <= writers[i - 1]))
                return false;
            const auto* page = memory_.find_page_locked(base);
            if (!page || !page->backing || page->instructions || !has_writable_aliases(*page) ||
                translated_permissions(base, page) != rw)
                return false;
            const auto current = page->backing->storage_identity();
            if (i == 0)
                storage = current;
            else if (current != storage)
                return false;
        }

        if (!commit_dirty_page(writers.front(), original, incoming))
            return false;

        // Other writing VAs have independent write observations. The physical
        // reservation and shared generation advanced once in commit_dirty_page.
        TaskVmEvents::Scope actor { memory_.task_vm_events() };
        for (const auto base : writers.subspan(1)) {
            memory_.release_exclusive_write_tracking_locked(base, page_size);
            memory_.mark_written_locked(base, page_size);
        }
        return true;
    }

private:
    static void prepare_release_store(execution::NativePageBytes& bytes,
        const NativeReleaseStore& release)
    {
        // Verify the actual page on each fresh mirror. This keeps mapping
        // lazy and rechecks the firmware after a COW or protection change.
        auto routine = std::span { bytes }.subspan(
            release.entry % page_size, release.routine.size);
        if (!release.routine.matches(routine))
            return;
        // On AArch32 under an ARMv8 host, STL r1, [r0] publishes the critical
        // section before another core takes the lock. Only replace the
        // corresponding STR in a read-only copy that cannot be dirtied.
        auto* instruction = routine.data() + release.offset;
        constexpr std::uint32_t str = 0xe5801000U;
        constexpr std::uint32_t stl = 0xe180fc91U;
        if (std::memcmp(instruction, &str, sizeof(str)) == 0)
            std::memcpy(instruction, &stl, sizeof(stl));
    }

    static bool can_track_external_writes(const GuestPageBacking& backing)
    {
        const auto& file = backing.file_writeback_;
        // A resident shared vnode page owns its bytes. FilePageCache
        // publishes descriptor updates on the same physical token as
        // checked guest/alias writes. Prepared reads can populate the bytes
        // only before materialization, and writeback only persists them.
        return !file || (backing.shared_vnode_ && backing.owned_bytes_ &&
            file->object_identity && !file->immutable_snapshot && !file->immutable_file_view);
    }

    // The common eligibility check has already excluded borrowed/cache bytes,
    // file writeback backing and all shared or COW storage. The retained VM
    // interval only describes demand faults of pages that have not detached.
    static bool detached_private_file(const AddressSpace::FileMapping& file,
        const Page& page)
    {
        return file.mode == AddressSpace::PageMappingMode::CopyOnWrite &&
               !file.needs_copy && !file.transform && !page.file_writeback &&
               !page.file_writeback_capable && !page.backing->has_file_source_ &&
               !page.backing->shared_vnode_;
    }

    std::shared_ptr<NativeCanonicalSlot> allocate_canonical_slot()
    {
        for (auto& arena : memory_.native_canonical_arenas_) {
            if (!arena)
                arena = NativeCanonicalArena::create();
            if (!arena)
                break;
            if (auto slot = arena->allocate())
                return slot;
        }
        return {};
    }

    bool canonical_enabled() const noexcept
    {
        return JitBackendCapabilities::runtime_memory_table_links &&
               memory_.jit_page_table_enabled_ && memory_.jit_write_page_table_enabled_ &&
               !memory_.exclusive_write_observer_ &&
               memory_.parallel_access_ && memory_.pages_.use_count() == 1;
    }

    bool validate_canonical_page(CanonicalPage& mapping, std::uint64_t file_copy_revision) const
    {
        const auto* page = memory_.find_page_locked(mapping.base);
        if (!page || !page->backing || !page->backing->native_slot() ||
            page->backing->storage_identity() != mapping.storage ||
            !canonical_eligible_page(mapping.base, page))
            return false;
        // A VM_PROT_COPY split can retain the page identity even after the
        // next private store clears its COW bit, so recheck its file policy.
        if (mapping.file_copy_revision != 0 &&
            (mapping.file_copy_revision != file_copy_revision ||
                file_copy_revision == std::numeric_limits<std::uint64_t>::max())) {
            const auto* file = memory_.find_file_mapping_locked(mapping.base);
            if (!file || !detached_private_file(*file, *page))
                return false;
            mapping.file_copy_revision = file_copy_revision;
        }
        return true;
    }

    bool canonical_eligible_page(std::uint32_t base, const Page* page) const
    {
        constexpr auto rw = unsigned(MemoryPermission::Read | MemoryPermission::Write);
        constexpr auto rwx = rw | unsigned(MemoryPermission::Execute);
        const auto flags = memory_.page_permission_locked(base / page_size);
        if ((flags & rwx) != rw)
            return false;
        const auto translation = static_cast<std::uint8_t>(flags & memory_.vm_translation_locked(base / page_size));
        if (!memory_.allows_direct_write_locked(base, page, flags, translation, false) ||
            !private_write_safe(*page, translation) ||
            page->backing.use_count() != 1 || page->backing->has_immutable_bytes() ||
            page->backing->shared_identity_published_.load(std::memory_order_relaxed))
            return false;
        // Physical reservations can escape through a checked exclusive view.
        // This page must stay on the observed write path in that case.
        return page->backing->reservation_granules_.load(std::memory_order_acquire) == nullptr;
    }

    bool private_read_safe(const Page& page, std::uint32_t base, unsigned permissions) const
    {
        if ((permissions & unsigned(MemoryPermission::Read)) == 0 || !page.backing ||
            page.instructions || has_writable_aliases(page) ||
            page.backing->shared_write_tracking_enabled())
            return false;
        if ((permissions & unsigned(MemoryPermission::Write)) != 0)
            return private_write_safe(page, permissions);
        if (!page.file_cached && !page.copy_on_write_possible && !page.backing->file_backed())
            return true; // Private anonymous storage under NativeAdmission.
        const auto* mapping = memory_.find_file_mapping_locked(base);
        if (!mapping || mapping->mode != PageMappingMode::CopyOnWrite || mapping->needs_copy ||
            mapping->transform || !page.file_cached || page.backing->shared_vnode_)
            return false;
        const auto& origin = page.backing->file_writeback_;
        // Both borrowed and owned cache pages can come from a validated
        // loader snapshot. The file page cache excludes these sources from
        // descriptor write reflection, and shared exports detach file_cached
        // pages before exposing them as writable.
        return origin && (origin->immutable_file_view || origin->immutable_snapshot) &&
               (mapping->backing->immutable_file_view || mapping->backing->immutable_snapshot);
    }

    static bool private_write_safe(const Page& page, unsigned permissions)
    {
        // A detached COW page owns its bytes even though its VM interval
        // retains the file mapping for pages that have not detached.
        constexpr auto read_write = static_cast<unsigned>(
            MemoryPermission::Read | MemoryPermission::Write);
        return permissions == read_write && page.backing && !page.instructions &&
               !page.file_cached && !page.copy_on_write_possible &&
               !has_writable_aliases(page) && !page.backing->file_backed() &&
               !page.backing->shared_write_tracking_enabled();
    }

    static bool has_writable_aliases(const Page& page) noexcept
    {
        return page.shared_writable || page.copy_may_observe_shared;
    }

    unsigned translated_permissions(std::uint32_t base, const Page* page) const
    {
        const auto index = base / page_size;
        auto permissions = static_cast<unsigned>(memory_.page_permission_locked(index) &
                                                memory_.vm_translation_locked(index));
        if (page && page->copy_may_observe_shared)
            permissions &= ~static_cast<unsigned>(MemoryPermission::Write);
        return permissions;
    }

    static execution::MemoryFault execution_fault(
        std::uint32_t address, MemoryPermission permission, unsigned status)
    {
        return { address, status | (permission == MemoryPermission::Write
                                       ? 1U << 11U : 0U) };
    }

    AddressSpace& memory_;
    NativeAdmission admission_;
    std::optional<MemoryFault>& fault_;
};

void AddressSpace::set_native_image_probe_address(std::uint32_t address)
{
    auto lock = write_lock();
    native_image_probe_address_ = address;
    native_layout_staging_exec_ = false;
}

void AddressSpace::set_native_release_store(std::uint32_t entry,
    const FirmwareRoutine& routine, std::uint32_t offset)
{
    if (((entry | offset) & 3U) || routine.size > page_size - entry % page_size ||
        std::uint64_t { offset } + sizeof(std::uint32_t) > routine.size)
        return;
    auto lock = write_lock();
    const auto base = native_page_base(entry);
    if (native_release_store_ ||
        !range_accessible_locked(base, page_size,
            MemoryPermission::Read | MemoryPermission::Execute) ||
        range_accessible_locked(base, page_size, MemoryPermission::Write))
        return;
    native_release_store_ = NativeReleaseStore { entry, offset, routine };
    // An image can be identified after its header has already been mirrored.
    note_native_page_change_locked(base);
    native_write_tracked_pages_.erase_range(base, std::uint64_t { base } + page_size);
}

std::unique_ptr<execution::NativeMemoryLease> AddressSpace::acquire_native_memory(
    std::optional<MemoryFault>& fault)
{
    return std::make_unique<NativeLease>(*this, fault);
}

std::unique_ptr<execution::NativeSoftwareAssistLease>
AddressSpace::acquire_native_software_assist()
{
    return std::make_unique<SoftwareAssistLease>(*this);
}
}
