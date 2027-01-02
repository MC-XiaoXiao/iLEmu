// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage guest address mappings, permissions, memory access and
// executable backing identities.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>
#include "foundation/task_vm_events.hpp"
#include "execution/exclusive_memory.hpp"
#include "execution/native_memory.hpp"
#include <tsl/robin_map.h>
#include <tsl/robin_set.h>

#include "foundation/file_page_cache.hpp"
#include "foundation/file_read_ahead.hpp"
#include "foundation/firmware_routine.hpp"
#include "foundation/guest_memory_gate.hpp"
#include "foundation/jit_page_table.hpp"
#include "foundation/memory_permission.hpp"
#include "foundation/native_tracked_pages.hpp"
#include "foundation/vm_map.hpp"
#include "foundation/shared_memory_identity.hpp"
#include "foundation/shared_immutable_code.hpp"

namespace ilemu {
class NativeCanonicalArena;
class NativeColdPageStore;

enum class NativeRunnerState : std::uint8_t { Unattached, Attached, Detaching, Hibernated, Waking };
static_assert(std::atomic<NativeRunnerState>::is_always_lock_free);

enum class NativeTrimStatus : std::uint8_t {
    Detached, MirrorsTrimmed, Compressed, Busy, Cooldown, ProtectedMapping,
    ExclusiveTracking, DirtyPublicationFailed, RunnerFloor, AlreadyDetached
};

struct NativeTrimExclusions {
    std::size_t protection {}, file {}, shared {}, observed {}, leased {}, pinned {};
    std::size_t incompressible {}, changed {};
};

struct NativeTrimOutcome {
    NativeTrimStatus status { NativeTrimStatus::AlreadyDetached };
    bool detached {};
    bool more_pages {};
    std::size_t reclaimed_bytes {}, zero_pages {}, compressed_pages {};
    std::size_t compressed_bytes_saved {}, slots_released {};
    NativeTrimExclusions exclusion_reason {};
};

[[nodiscard]] std::string native_memory_census_summary();

class FilePageTransform;

class HostFilePager;

struct MemoryFault {
    std::uint32_t address { };
    std::size_t size { };
    MemoryPermission access { MemoryPermission::None };
    std::string message;
};

struct ExecutableBackingIdentity {
    PortableExecutableIdentity content;
    PortableLayoutIdentity layout;

    friend constexpr bool operator==(const ExecutableBackingIdentity&,
        const ExecutableBackingIdentity&) = default;
};

enum class ExecutableBackingResidency { Mapped, Resident };

struct AddressSpaceWriteStats {
    std::uint64_t batch_calls { };
    std::uint64_t batch_operations { };
    std::uint64_t batch_failures { };
    std::uint64_t touched_pages { };
    std::uint64_t copy_on_write_detaches { };
};

// A shared-region syscall maps several file ranges from one descriptor. Keep
// the first validated backing as a batch context so subsequent ranges reuse
// its descriptor, generation, and content identity without weakening the
// existing per-mapping validation path used by ordinary callers.
struct FileMappingBatchContext {
    std::shared_ptr<GuestFileBacking> backing;
};

[[nodiscard]] AddressSpaceWriteStats address_space_write_stats() noexcept;

class AddressSpace {
    struct ParallelView;
public:
    class ExecutionMemoryContext;
    using MappingRegion = VmMap::MappingRegion;
    static constexpr std::uint32_t page_size = guest_memory_page_size;
    static constexpr std::size_t page_count =
        (std::uint64_t { 1 } << 32U) / page_size;

    AddressSpace();
    ~AddressSpace();
    // Set once before starting execution or compilation.
    void set_immutable_code_cache(std::shared_ptr<SharedImmutableCodeCache> cache);
    [[nodiscard]] const SharedImmutableCodeGuard* immutable_guard() const noexcept
    {
        return immutable_guard_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool immutable_domain_contains(std::uint32_t pc) const noexcept;
    [[nodiscard]] bool verify_canonical_immutable_domain();
    void disable_immutable_execution();
    [[nodiscard]] bool immutable_debug_disabled() const noexcept { return immutable_debug_disabled_.load(); }

    // The native runner checks this fixed image address on session startup.
    void set_native_image_probe_address(std::uint32_t address);
    void set_native_fast_traps(std::vector<execution::NativeFastTrapSite> sites);
    // Strengthen the verified ARMv6 unlock store in the runner's RX copy.
    // The firmware, checked reads and the software CPU keep the original STR.
    void set_native_release_store(std::uint32_t entry,
        const FirmwareRoutine& routine, std::uint32_t offset);
    [[nodiscard]] NativeRunnerState native_runner_state_atomic() const noexcept
    { return native_runner_state_.load(std::memory_order_acquire); }
    [[nodiscard]] bool native_runner_hibernated_atomic() const noexcept
    { return native_runner_state_atomic() == NativeRunnerState::Hibernated; }
    NativeTrimOutcome trim_idle_native_memory_detailed(bool allow_detach,
        bool allow_compress, std::size_t compress_page_budget = 256,
        bool clear_idle_exclusive_tracking = false);
    std::size_t trim_idle_native_memory();
    [[nodiscard]] std::uint64_t native_shared_read_mask() const noexcept
    {
        return native_shared_read_mask_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::uint64_t native_shared_write_mask() const noexcept
    {
        return native_shared_write_mask_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool native_has_writable_aliases() const noexcept { return native_shared_write_mask() != 0; }
    [[nodiscard]] bool native_shared_conflicts_with(const AddressSpace& other) const noexcept
    {
        return (native_shared_write_mask() & (other.native_shared_read_mask() | other.native_shared_write_mask())) ||
            (other.native_shared_write_mask() & native_shared_read_mask());
    }

    // Bind before execution. The task owns history across address-space
    // replacement; current actor scopes may charge a different task.
    void set_task_vm_events(std::shared_ptr<TaskVmEvents> events);
    [[nodiscard]] TaskVmEvents* task_vm_events() const noexcept
    {
        return task_vm_events_.get();
    }

    // VFS and lazy file-backed mappings share one generation registry so a
    // writeback or pathname mutation cannot leave another mapping on a stale
    // file-generation view.
    void set_file_generation_registry(
        std::shared_ptr<GuestFileGenerationRegistry> generation_registry);
    // Configure before guest execution. Spawn shares immutable file pages,
    // while its virtual mappings and all detached private writes stay local.
    void share_file_page_cache(const AddressSpace& source);
    void set_file_pager(std::shared_ptr<HostFilePager> pager)
    { file_pager_ = std::move(pager); }
    // Checked CPU callbacks call this before touching bytes. A false result
    // records a host page-in wait in the current FilePageFaultScope.
    [[nodiscard]] bool prepare_file_access(std::uint32_t address,
        std::size_t size, MemoryPermission access,
        const ExecutionMemoryContext* context = nullptr);

    // Selects the synchronization policy before guest execution starts. The
    // physical single-core device runs all memory access on the scheduler
    // thread; multi-core sessions synchronize memory accesses. Direct JIT
    // access is available only inside a serialized exclusive scope.
    void set_parallel_access(bool enabled);
    // A guest lane running alone in this VM can hold the memory lock once.
    // Nested accesses on that thread reuse the lock. Other address spaces
    // can execute independently; shared writable backings use checked access.
    class ExclusiveAccess {
    public:
        explicit ExclusiveAccess(AddressSpace& memory, bool carrier = false);
        ~ExclusiveAccess();
        ExclusiveAccess(const ExclusiveAccess&) = delete;
        ExclusiveAccess& operator=(const ExclusiveAccess&) = delete;

    private:
        friend class AddressSpace;
        AddressSpace& memory_;
        std::unique_lock<GuestMemoryGate> lock_;
        const ExclusiveAccess* previous_;
    };
    // True while this host thread holds an ExclusiveAccess scope for this
    // address space. Bounded checked operations may rely on stable mappings
    // within that existing scope; this query does not acquire a new lock.
    [[nodiscard]] bool owns_exclusive_access() const noexcept;

    // A bounded native-execution lease. Checked callbacks and compilation
    // suspend it; exclusive instructions leave it before taking monitor locks.
    class ParallelAccess {
    public:
        ParallelAccess(AddressSpace& memory, std::size_t slot, std::size_t owner);
        ~ParallelAccess();
        void activate(GuestMemoryGate::Lease::Interrupt interrupt, void* context);
        ParallelAccess(const ParallelAccess&) = delete;
        ParallelAccess& operator=(const ParallelAccess&) = delete;
    private:
        friend class AddressSpace;
        AddressSpace& memory_;
        std::size_t slot_;
        std::size_t owner_;
        ParallelAccess* previous_;
        ParallelView* view_ { };
        std::optional<GuestMemoryGate::Lease> lease_;
        bool enabled_ { true };
    };
    // Borrowed only for the current JIT run, inside its access scopes. A
    // null context on ordinary accesses always selects the live TLS scopes.
    class ExecutionMemoryContext {
    public:
        explicit ExecutionMemoryContext(AddressSpace& memory) noexcept;
        ExecutionMemoryContext(const ExecutionMemoryContext&) = delete;
        ExecutionMemoryContext& operator=(const ExecutionMemoryContext&) = delete;
        [[nodiscard]] bool file_faults_enabled() const noexcept { return file_faults_; }
    private:
        friend class AddressSpace;
        TaskVmEvents* actor_;
        GuestMemoryGate::Lease* lease_;
        ParallelAccess* parallel_;
        bool exclusive_;
        bool file_faults_;
    };
    void suspend_parallel_access(const ExecutionMemoryContext* context = nullptr);
    void resume_parallel_access(const ExecutionMemoryContext* context = nullptr);
    void leave_parallel_access();

    // Resolve a mapped byte to its stable page owner and byte offset. Lazy
    // pages are materialized; private COW views are detached before publishing
    // the identity. No ownership of bytes escapes or interferes with COW.
    [[nodiscard]] std::optional<SharedMemoryIdentity> shared_memory_identity(
        std::uint32_t address);

    // A shared Dynarmic monitor can conservatively invalidate all reservations
    // whenever this address space performs a checked Guest write. Direct JIT
    // writes are only installed for private pages, so shared/COW writes pass
    // through this boundary before another execution slice begins.
    void set_exclusive_write_observer(std::function<void()> observer);
    // Legacy alias for the direct-write table.
    [[nodiscard]] std::uint8_t** jit_page_table();
    // Read and write tables are separate: immutable/file/COW pages may be read
    // directly, while only private/shared-writable pages bypass write
    // callbacks. Null entries transparently fall back to the checked callbacks.
    // Tables remain valid for this AddressSpace's lifetime. Re-select the
    // tables at each execution entry: parallel lanes use checked tables,
    // while an exclusive serialized scope may expose guarded private accesses.
    // Stable demand-backed table: non-null entries denote installed execute
    // translations. Entries are presence tokens, never executable host bytes.
    [[nodiscard]] std::uint8_t** jit_instruction_page_table();
    [[nodiscard]] bool prepare_instruction_fetch(std::uint32_t address, std::size_t size);
    // Requires this thread's ExclusiveAccess and an already prepared Execute
    // translation. Empty optional is unavailable; empty bytes denote a stable
    // demand-zero page. Bytes include instruction overlays and are borrowed
    // only for this ExclusiveAccess. Lock each distinct backing before reading.
    struct InstructionPageView {
        std::shared_ptr<GuestPageBacking> backing;
        std::span<const std::byte> bytes;
        std::uint64_t write_generation = 0;
    };
    [[nodiscard]] std::optional<InstructionPageView>
    instruction_page_view(std::uint32_t address);
    // A resident RX snapshot whose instruction bytes cannot become writable
    // through another mapping. Mapping/content changes revoke reads.
    struct ImmutableExecutablePage {
        std::shared_ptr<const GuestPageBacking> backing;
        std::shared_ptr<const std::array<std::byte, page_size>> instruction_overlay;
        std::span<const std::byte> bytes;
        std::uint32_t base;
        std::uint64_t generation;
        mutable std::optional<ExecutableBackingIdentity> identity;
        [[nodiscard]] std::optional<std::uint32_t> read32(
            const AddressSpace& memory, std::uint32_t address) const noexcept;
        // The complete page identity is valid only for this pinned RX mapping.
        [[nodiscard]] bool covers_identity(const AddressSpace& memory,
            std::uint32_t address, std::size_t size) const noexcept
        {
            return !instruction_overlay && size && size <= page_size && address >= base &&
                address - base <= page_size - size &&
                memory.executable_content_generation() == generation &&
                !backing->shared_write_tracking_enabled();
        }
        [[nodiscard]] std::optional<ExecutableBackingIdentity> backing_identity(
            const AddressSpace& memory, std::uint32_t address,
            std::size_t size) const noexcept;
    };
    [[nodiscard]] std::optional<ImmutableExecutablePage>
    pin_immutable_executable_page(std::uint32_t address, bool with_identity = false,
        const ExecutionMemoryContext* context = nullptr) const;
    [[nodiscard]] std::uint8_t** jit_read_page_table();
    [[nodiscard]] std::uint8_t** jit_write_page_table();
    // Returns a demand-paged 1-bit-per-page bitmap of private direct-writable
    // pages when this thread holds exclusive ownership of the address space.
    // Returns nullptr whenever parallel lanes, observers, or disabled tables
    // require checked exclusive memory callbacks.
    [[nodiscard]] const std::uint8_t* jit_private_exclusive_bitmap();
    // Debug watchpoints can require every access to pass through callbacks.
    // Existing JITs retain a valid all-null table after this call.
    void disable_jit_page_table();
    // Exact exclusive reservation tracking needs checked writes so each store
    // can advance its backing identity; immutable/read-only direct accesses may
    // continue using the read table.
    void disable_jit_write_page_table();
    // Dynarmic calls this immediately before establishing an LDREX reservation.
    // Keep the touched pages on the checked-write path from that point onward;
    // otherwise a later ordinary store could bypass reservation invalidation
    // through an already compiled direct-write block.
    void track_exclusive_access(std::uint32_t address, std::size_t size,
        const ExecutionMemoryContext* context = nullptr);
    // A serialized processor loses its local reservation at a real Guest
    // thread switch. Restore direct writes for pages that no longer need the
    // checked exclusive-monitor path; every other write restriction remains.
    void clear_exclusive_access_tracking();
    [[nodiscard]] bool has_exclusive_access_tracking() const noexcept
    {
        return exclusive_write_tracking_active_.load(std::memory_order_acquire) ||
            private_reservation_.token.load(std::memory_order_acquire) != 0;
    }
    // A physical page can become write-tracked after another AddressSpace has
    // already cached a direct JIT write pointer to it. The execution boundary
    // calls this safe point before re-entering Dynarmic so those old aliases
    // are redirected through the checked write callbacks.
    void synchronize_shared_write_tracking();

    bool map(std::uint32_t address, std::uint32_t size,
        MemoryPermission permissions, VmMappingAttributes attributes = {});
    enum class AnonymousMappingMode { Exclusive, Replace, Anywhere };
    // Private host reservations are never made visible as guest VM mappings.
    [[nodiscard]] std::optional<std::uint64_t> native_host_load_end(
        std::uint32_t address, std::uint32_t size) const;
    [[nodiscard]] bool supports_native_anywhere_probe() const;
    [[nodiscard]] bool supports_native_anywhere_search() const;
    [[nodiscard]] std::optional<std::uint32_t> map_native_anonymous_anywhere(
        std::uint32_t start, std::uint32_t size, MemoryPermission permissions,
        VmMappingAttributes attributes = {});
    // Publish a fresh zero-fill mapping under one address-space lock. Replace
    // retires old backing/JIT state. Anywhere also checks an existing runner
    // before committing a free address chosen by the guest VM allocator.
    bool map_anonymous(std::uint32_t address, std::uint32_t size,
        MemoryPermission permissions, AnonymousMappingMode mode,
        VmMappingAttributes attributes = {});
    // Replace only pristine, full RX pages from the specified file slice.
    bool install_immutable_patched_pages(std::uint32_t base,
        const ImmutableFileView& source, std::uint64_t offset,
        const std::shared_ptr<GuestFileBacking>& atlas, std::uint32_t page_index,
        std::uint32_t count);
    bool unmap(std::uint32_t address, std::uint32_t size);
    // Discard only whole, private pages. The VM interval remains mapped.
    std::size_t discard_private_pages(std::uint32_t address, std::uint32_t size);
    enum class PurgableResult { Success, InvalidAddress, ProtectionFailure, InvalidArgument };
    PurgableResult purgable_control(std::uint32_t address,
        std::uint32_t command, std::uint32_t& state);
    void purge_volatile_objects();
    enum class FileSyncResult { Success, Unmapped, IoError };
    // Writes shared file pages through their retained backing descriptors.
    // Synchronous requests additionally flush each backing file once. Private
    // and anonymous pages have no persistent writeback obligation.
    [[nodiscard]] FileSyncResult synchronize_file_mappings(
        std::uint32_t address, std::uint32_t size, bool synchronous);
    [[nodiscard]] std::optional<std::shared_ptr<FileWritebackRequest>>
    prepare_file_mappings_sync(std::uint32_t address, std::uint32_t size, bool synchronous);
    void set_shared_file_writer(std::shared_ptr<HostSharedFileWriter> writer)
    {
        shared_file_writer_ = std::move(writer);
    }
    void clear();
    class RetiredMappings;
    // Flush shared data and revoke live pointers/leases before detaching VM
    // ownership. The returned object only releases already-retired storage.
    enum class Retirement { Clear, Exec, Exit };
    [[nodiscard]] std::shared_ptr<RetiredMappings> retire_mappings(
        Retirement reason = Retirement::Clear);
    struct ProtectResult {
        bool succeeded { };
        bool protection_failure { };
        // True when at least one affected mapping changed permissions and
        // either its old or new permissions allowed instruction execution.
        // Callers use this to retire translated code without invalidating
        // data-only changes.
        bool executable_permissions_changed { };
    };
    [[nodiscard]] ProtectResult protect_with_result(std::uint32_t address,
        std::uint32_t size, MemoryPermission permissions,
        bool set_maximum = false, bool copy = false);
    bool protect(std::uint32_t address, std::uint32_t size,
        MemoryPermission permissions);
    // Applies Mach vm_inherit metadata in a page-rounded range, skipping holes.
    // clone() consumes it to select shared, copy-on-write, or absent child
    // mappings.
    bool inherit(std::uint32_t address, std::uint32_t size,
        VmInheritance inheritance);
    struct CopyInOperation {
        std::uint32_t address { };
        std::span<const std::byte> data;
    };
    bool copy_in(std::uint32_t address, std::span<const std::byte> data);
    // Replace one loader-produced page with an interned immutable backing.
    // Private writes still detach through normal COW; shared mappings retain
    // ordinary copy-in semantics. As with copy_in, callers invalidate code.
    bool copy_in_immutable_page(std::uint32_t address,
        std::span<const std::byte> data);
    // Install a large VM copy into untouched anonymous pages. A declined
    // copy leaves the destination unchanged for the ordinary copy-in path.
    bool try_copy_in_private_snapshot(std::uint32_t address,
        std::span<const std::byte> data);
    // Applies a preflighted set of writes under one address-space lock. File
    // backed pages are detached at most once per touched page and executable
    // generation/JIT write bookkeeping is coalesced across the batch.
    bool copy_in_batch(std::span<const CopyInOperation> operations);
    // Replace instruction fetches while retaining the data-visible bytes.
    // Only private read-only executable pages are eligible. Overlays follow
    // the mapping through fork and are dropped when that page is written.
    // As with copy_in_batch, the caller invalidates affected CPU code ranges.
    bool overlay_instructions(std::span<const CopyInOperation> operations);
    // Checked kernel-to-user transfer. Retains the copied prefix on EFAULT;
    // loaders continue to use the permission-bypassing copy_in APIs.
    [[nodiscard]] bool copy_to_user(std::uint32_t address,
        std::span<const std::byte> data, std::size_t* transferred = nullptr);
    // HLE may replay a guest routine if a destination is unsuitable. Reject
    // the entire store before changing bytes, including for overlapping moves.
    [[nodiscard]] bool try_copy_to_private_data(
        std::span<const CopyInOperation> operations);
    // Return data-visible bytes without faulting in a file or reading a
    // shared writable backing. Unmaterialized anonymous pages read as zero.
    [[nodiscard]] std::optional<std::vector<std::byte>> try_read_private_data(
        std::uint32_t address, std::size_t size);
    // Stream between resident private pages eligible for direct JIT access.
    // Preflight the full transfer and the optional single-page preceding
    // store before writing bytes, so the caller can replay unsupported calls.
    [[nodiscard]] bool try_move_private_data(std::uint32_t destination,
        std::uint32_t source, std::uint32_t size,
        const CopyInOperation& preceding_store);
    [[nodiscard]] bool try_fill_private_data(std::uint32_t destination,
        std::byte value, std::uint32_t size,
        const CopyInOperation& preceding_store);
    [[nodiscard]] bool copy_out(
        std::uint32_t address, std::span<std::byte> data) const;
    // Missing and nonresident pages stay on the caller's ordinary checked read path.
    [[nodiscard]] std::optional<std::string> read_resident_c_string(
        std::uint32_t address, std::size_t max_bytes = 4096) const;
    [[nodiscard]] std::optional<std::uint32_t> read_resident_u32(std::uint32_t address) const;
    // Non-faulting lane copyin. Hold each backing's read lock once for
    // the entire page fragment. Discard the scratch buffer on any miss.
    [[nodiscard]] bool try_read_resident(std::uint32_t address, std::span<std::byte> data) const
    {
        if (data.empty() || data.size() - 1U > UINT32_MAX - address)
            return false;
        auto lock = read_lock();
        if (!range_accessible_locked(address, data.size(), MemoryPermission::Read) ||
            range_needs_file_fault_locked(address, data.size()))
            return false;
        const auto start = address;
        const auto size = data.size();
        while (!data.empty()) {
            const auto* page = find_page_locked(address);
            if (!page || !page->backing)
                return false;
            const auto physical = page->backing->try_lock_instruction_read();
            if (!physical)
                return false;
            const auto offset = address & (page_size - 1U);
            const auto count = std::min<std::size_t>(page_size - offset, data.size());
            std::copy_n(page->backing->bytes().data() + offset, count, data.data());
            data = data.subspan(count);
            address += static_cast<std::uint32_t>(count);
        }
        const_cast<AddressSpace*>(this)->account_vm_access_locked(start, size, MemoryPermission::Read);
        return true;
    }
    [[nodiscard]] bool matches_resident_bytes(
        std::uint32_t address, std::span<const std::byte> expected) const;
    [[nodiscard]] bool matches_private_resident_bytes(
        std::uint32_t address, std::span<const std::byte> expected) const;
    // Installs page-aligned immutable file backing. A guest write automatically
    // detaches that page, providing MAP_PRIVATE/shared-region COW semantics.
    bool map_file(std::uint32_t address, std::uint32_t size,
        MemoryPermission permissions, const std::filesystem::path& path,
        std::uint64_t file_offset,
        std::optional<GuestFileGeneration> expected_generation = std::nullopt,
        std::optional<ContentIdentity> expected_content_identity = std::nullopt,
        std::shared_ptr<const std::vector<std::byte>> immutable_snapshot = { },
        std::shared_ptr<const ImmutableFileView> immutable_file_view = { },
        FileMappingBatchContext* batch_context = nullptr,
        VmMappingAttributes attributes = {});
    enum class PageMappingMode {
        CopyOnWrite,
        Shared,
        SharedFile,
        Snapshot, // Frozen private COW pages, with null demand-zero holes.
    };
    // Publishes a validated file range without creating resident pages. Shared
    // ranges fault through the supplied vnode cache and retain writeback mode.
    bool map_file_backing(std::uint32_t address, std::uint32_t size,
        MemoryPermission permissions, std::shared_ptr<GuestFileBacking> backing,
        std::shared_ptr<FilePageCache> cache, PageMappingMode mode,
        VmMappingAttributes attributes = {}, std::shared_ptr<VmPurgableObject> purgable = {});
    // Named-entry slots retain the sparse object's identity and byte offset
    // even when a child entry maps only an interior slice.
    static std::vector<std::shared_ptr<GuestPageBacking>> named_memory_pages(
        std::uint32_t size, const std::shared_ptr<VmPurgableObject>& purgable = {});
    // Install a loader recipe on a private file interval before its first
    // page fault. No untransformed resident page may already be visible.
    bool transform_file_mapping(std::uint32_t address,
        std::shared_ptr<const FilePageTransform> transform);
    // Exposes an existing page-aligned range as a Mach named-memory object.
    // Existing fork/file-cache COW backings are detached first; subsequent
    // mappings of the returned pages observe shared writes like XNU vm_map.
    [[nodiscard]] std::optional<std::vector<std::shared_ptr<GuestPageBacking>>>
    share_pages(std::uint32_t address, std::uint32_t size);
    // Installs backings owned by a Mach named-memory object. CopyOnWrite keeps
    // vm_map(copy=TRUE) private while Shared preserves cross-mapping writes.
    bool map_page_backings(std::uint32_t address, std::uint32_t size,
        MemoryPermission permissions,
        std::span<const std::shared_ptr<GuestPageBacking>> backings,
        PageMappingMode mode, std::uint64_t* mapping_lease_token = nullptr,
        VmMappingAttributes attributes = {});
    // Page backings and clipped, relative mapping intervals are captured under
    // the same address-space lock. Aggregate protections are intersections;
    // each interval retains its own current and maximum permissions.
    struct SharedMapping {
        std::vector<std::shared_ptr<GuestPageBacking>> pages;
        std::vector<MappingRegion> regions;
        MemoryPermission permissions { MemoryPermission::Read |
            MemoryPermission::Write | MemoryPermission::Execute };
        MemoryPermission maximum_permissions { permissions };
    };
    [[nodiscard]] std::optional<SharedMapping> share_mapping(
        std::uint32_t address, std::uint32_t size);
    [[nodiscard]] std::optional<SharedMapping> snapshot_mapping(
        std::uint32_t address, std::uint32_t size);
    bool map_shared_mapping(std::uint32_t address, const SharedMapping& mapping,
        PageMappingMode mode, VmInheritance inheritance);

    // Install and initialize private read/write memory under a mapping lease.
    [[nodiscard]] std::uint64_t map_anonymous_with_lease(
        std::uint32_t address, std::uint32_t size,
        std::span<const std::byte> initial_data);
    // Guest unmaps touching the range invalidate the lease. Copy data out
    // only while the lease still owns the range, then remove the mapping.
    [[nodiscard]] bool read_mapping_lease(std::uint64_t token,
        std::uint32_t offset, std::span<std::byte> data);
    bool unmap_mapping_lease(std::uint64_t mapping_lease_token,
        std::span<std::byte> data = { });
    // Observe the same range invalidation protocol without owning an unmap.
    // A handle never retains an AddressSpace or calls it from its destructor.
    class MappingObservation {
    public:
        [[nodiscard]] bool valid() const
        {
            return live_ && live_->load(std::memory_order_acquire);
        }

    private:
        friend class AddressSpace;
        std::shared_ptr<std::atomic_bool> live_;
        std::uint64_t token_ { };
    };
    [[nodiscard]] MappingObservation observe_mapping(
        std::uint32_t address, std::size_t size);
    // Clear a guest fast-path flag in the observed mapping when any of its
    // source pages is remapped or protected. Publish under ExclusiveAccess.
    void guard_readable_pages(const MappingObservation& mapping,
        std::uint32_t flag, std::span<const std::uint32_t> page_bases);
    // Claim a free RX page or append to the same observed mapping. The
    // ownership check and privileged write share the address-space lock.
    bool write_code_page(std::uint32_t address, std::span<const std::byte> code,
        MappingObservation& owner);
    [[nodiscard]] std::optional<std::vector<std::byte>> read_bytes(
        std::uint32_t address, std::size_t size) const;
    [[nodiscard]] std::optional<std::string> read_c_string(
        std::uint32_t address, std::size_t maximum_size = 4096) const;

    [[nodiscard]] std::optional<std::uint8_t> read8(std::uint32_t address,
        MemoryPermission access = MemoryPermission::Read,
        const ExecutionMemoryContext* context = nullptr) const;
    [[nodiscard]] std::optional<std::uint16_t> read16(std::uint32_t address,
        MemoryPermission access = MemoryPermission::Read,
        const ExecutionMemoryContext* context = nullptr) const;
    [[nodiscard]] std::optional<std::uint32_t> read32(std::uint32_t address,
        MemoryPermission access = MemoryPermission::Read,
        const ExecutionMemoryContext* context = nullptr) const;
    [[nodiscard]] std::optional<std::uint64_t> read64(std::uint32_t address,
        MemoryPermission access = MemoryPermission::Read,
        const ExecutionMemoryContext* context = nullptr) const;

    bool write8(std::uint32_t address, std::uint8_t value,
        const ExecutionMemoryContext* context = nullptr);
    bool write16(std::uint32_t address, std::uint16_t value,
        const ExecutionMemoryContext* context = nullptr);
    bool write32(std::uint32_t address, std::uint32_t value,
        const ExecutionMemoryContext* context = nullptr);
    bool write64(std::uint32_t address, std::uint64_t value,
        const ExecutionMemoryContext* context = nullptr);

    // Fast kernel entries must defer before any synchronous file page-in.
    [[nodiscard]] bool needs_file_fault(std::uint32_t address, std::size_t size) const;
    [[nodiscard]] bool accessible(
        std::uint32_t address, std::size_t size, MemoryPermission access) const;
    // Conservative on overflow; callers use this to reject inline VM changes
    // that could invalidate live JIT translations.
    [[nodiscard]] bool has_executable_pages(
        std::uint32_t address, std::uint32_t size) const;
    // Returns true only for executable, non-writable file-backed pages whose
    // resident backing has not entered shared-write or copy-on-write state.
    // Anonymous and dynamically shared code remains conservative and mutable.
    [[nodiscard]] bool is_read_only_executable(
        std::uint32_t address, std::size_t size) const;
    // Returns portable content and mapping-layout identities for an immutable
    // file-backed executable range. The layout identity includes Guest/file
    // offsets, so the same bytes mapped at a different slide cannot reuse a
    // layout-sensitive artifact accidentally. Host path, vnode generation and
    // registry revision are runtime backing state and are intentionally absent.
    [[nodiscard]] std::optional<ExecutableBackingIdentity>
    executable_backing_identity(std::uint32_t address, std::size_t size,
        ExecutableBackingResidency residency = ExecutableBackingResidency::Mapped) const;
    struct ImmutableFileDataRange {
        std::uint32_t offset;
        std::uint32_t size;
    };
    // Validate sorted, disjoint data ranges against one immutable private RX
    // file source. Fetch overlays do not change data. On privately changed
    // pages compare only the requested bytes, allowing unrelated HLE patches.
    // This neither faults cold pages nor hashes their mapping layout. Reuse a
    // successful result only while executable_content_generation is unchanged.
    [[nodiscard]] bool matches_immutable_file_data(std::uint32_t base,
        std::span<const ImmutableFileDataRange> ranges,
        const ImmutableFileView& source) const;
    // Monotonic, lock-free content/mapping stamp for cheap JIT probe validity.
    // It changes on mapping mutations and writes to executable ranges; it is a
    // validity token only, never an artifact identity or a hash filter.
    [[nodiscard]] std::uint64_t executable_content_generation() const noexcept
    {
        return executable_content_generation_.load(std::memory_order_acquire);
    }
    // Monotonic stamp for changes that can invalidate executable translations.
    // Unlike executable_content_generation(), ordinary mapping bookkeeping does
    // not advance this value.
    [[nodiscard]] std::uint64_t executable_code_generation() const noexcept;
    // Monotonic notification stamp for executable ranges that have become
    // eligible for persistent translation-profile reuse. Unlike the broader
    // executable content generation, this advances only when a newly stable
    // range is published, so deferred profile work is not retried for ordinary
    // writes, protection changes, or invalidations.
    [[nodiscard]] std::uint64_t
    translation_profile_mapping_generation() const noexcept;
    // Resolves an exclusive-access address to the physical GuestPageBacking
    // identity when resident. Shared aliases therefore reserve the same
    // monitor granule, while unmapped/lazy pages conservatively retain a
    // virtual-address key until their backing is materialized.
    [[nodiscard]] std::uint64_t exclusive_reservation_key(
        std::uint32_t address) const noexcept;
    // Persistent translation hints may only retain code whose guest address is
    // invariant across process launches. Fixed Mach-O mappings opt into this
    // range separately from ordinary executable permission; slid bundles,
    // arbitrary mmap code, and generated trampolines remain session-local.
    void mark_translation_profile_stable(
        std::uint32_t address, std::uint32_t size);
    [[nodiscard]] bool translation_profile_stable(
        std::uint32_t address, std::size_t size) const;
    // Naturally aligned 1/2/4/8-byte transactions. Loading materializes the
    // page and samples value + physical stamp under the shared backing lock.
    // Store returns null on access failure, false on a revoked/mismatched
    // reservation, true on commit. Neither operation partially writes bytes.
    [[nodiscard]] std::optional<execution::ExclusiveReservation>
    load_exclusive(std::uint32_t address, unsigned size);
    [[nodiscard]] std::optional<bool> store_exclusive(std::uint32_t address,
        unsigned size, std::uint64_t value,
        const execution::ExclusiveReservation& reservation);
    void retire_exclusive(std::uint32_t address,
        const execution::ExclusiveReservation& reservation);

    bool compare_exchange8(
        std::uint32_t address, std::uint8_t expected, std::uint8_t value,
        const ExecutionMemoryContext* context = nullptr);
    bool compare_exchange16(
        std::uint32_t address, std::uint16_t expected, std::uint16_t value,
        const ExecutionMemoryContext* context = nullptr);
    bool compare_exchange32(
        std::uint32_t address, std::uint32_t expected, std::uint32_t value,
        const ExecutionMemoryContext* context = nullptr);
    bool compare_exchange64(
        std::uint32_t address, std::uint64_t expected, std::uint64_t value,
        const ExecutionMemoryContext* context = nullptr);
    [[nodiscard]] std::optional<std::uint8_t> exchange8(
        std::uint32_t address, std::uint8_t value,
        const ExecutionMemoryContext* context = nullptr);
    [[nodiscard]] std::optional<std::uint32_t> exchange32(
        std::uint32_t address, std::uint32_t value,
        const ExecutionMemoryContext* context = nullptr);

    [[nodiscard]] bool mapped(
        std::uint32_t address, std::size_t size = 1) const;
    // Write generations are only needed by memory consumers that poll a
    // specific range (for example, a legacy scanout buffer). Registering that
    // range keeps ordinary Guest stores out of the dirty-generation path.
    bool track_write_generation(std::uint32_t address, std::size_t size);
    // Returns the newest write generation among pages intersecting the range.
    // Graphics scanout uses this to avoid copying an unchanged framebuffer.
    [[nodiscard]] std::optional<std::uint64_t> range_write_generation(
        std::uint32_t address, std::size_t size) const;
    // Publishes direct Guest writes at a firmware-provided synchronization
    // boundary. Every resident page in the range receives one local and shared
    // generation update, independent of per-store write tracking.
    bool publish_write_generation(std::uint32_t address, std::size_t size);
    struct WrittenRange {
        std::uint32_t address { };
        std::uint32_t size { };
    };
    struct WriteGenerationChanges {
        std::uint64_t generation { };
        std::vector<WrittenRange> ranges;
    };
    struct SharedWriteGenerationChanges {
        std::vector<std::uint64_t> page_generations;
        std::vector<WrittenRange> ranges;
    };
    // Returns page-granular ranges written after a consumer's last generation,
    // clipped to the requested byte range. Tracking remains opt-in so unrelated
    // Guest stores keep the direct JIT write path.
    [[nodiscard]] std::optional<WriteGenerationChanges>
    write_generation_changes(std::uint32_t address, std::size_t size,
        std::uint64_t after_generation) const;
    // Shared page generations are attached to physical backings rather than a
    // process-local vm_map, so writes through another task remain visible.
    [[nodiscard]] std::optional<SharedWriteGenerationChanges>
    shared_write_generation_changes(std::uint32_t address, std::size_t size,
        std::span<const std::uint64_t> after_page_generations = { }) const;
    [[nodiscard]] std::size_t mapped_page_count() const;
    // Demand-zero mappings do not become resident until their first write.
    [[nodiscard]] std::size_t resident_page_count() const;
    // For synchronous kernel entries under the task's execution lease.
    [[nodiscard]] bool private_anonymous_range(std::uint32_t address, std::uint32_t size) const;
    [[nodiscard]] bool writable_private_data_range(std::uint32_t address, std::uint32_t size) const;
    // A private file mapping can retain its VM interval after a COW store
    // has already detached the page. Accept only fully private data here.
    [[nodiscard]] bool writable_detached_data_range(std::uint32_t address, std::uint32_t size) const
    {
        if (!size || size - 1U > UINT32_MAX - address)
            return false;
        auto lock = metadata_lock();
        const auto end = std::uint64_t { address } + size;
        for (std::uint64_t base = address & ~(page_size - 1U); base < end; base += page_size) {
            constexpr auto required = mapped_page_flag | static_cast<unsigned>(MemoryPermission::Write);
            constexpr auto mask = required | static_cast<unsigned>(MemoryPermission::Execute);
            if ((page_permission_locked(base / page_size) & mask) != required)
                return false;
            const auto* page = find_page_locked(static_cast<std::uint32_t>(base));
            if (!page || !page->backing || page->file_writeback_capable || page->file_writeback ||
                page->needs_private_copy() ||
                page->externally_mutable_backing() || page->backing->file_backed() ||
                page->backing->shared_write_tracking_enabled())
                return false;
        }
        return true;
    }
    struct ResidentPageStatistics {
        std::size_t current { };
        std::size_t maximum { };
    };
    [[nodiscard]] ResidentPageStatistics resident_page_statistics() const;
    // Resident backings shared by fork clones or the immutable file cache.
    [[nodiscard]] std::size_t shared_page_count() const;
    [[nodiscard]] std::size_t cached_file_mapping_count() const;
    [[nodiscard]] std::size_t cached_file_page_count() const;
    [[nodiscard]] FilePageCacheStats file_page_cache_stats() const;
    [[nodiscard]] std::shared_ptr<FilePageCache> file_page_cache() const
    {
        return file_page_cache_;
    }
    [[nodiscard]] std::size_t mapping_region_count() const;
    [[nodiscard]] std::optional<MappingRegion> mapping_region_at_or_after(
        std::uint32_t address) const;
    [[nodiscard]] std::unique_ptr<AddressSpace> clone() const;

private:
    friend class ExecutionMemory;
    class NativeLease;
    class WakePlan;
    void set_runner_state_locked(NativeRunnerState state) noexcept;
    void attach_native_session_locked(std::unique_ptr<execution::NativeMemorySession>) noexcept;
    void compress_native_pages(NativeTrimOutcome&, std::size_t budget);
    std::size_t trim_file_mirrors_locked();
    static void retire_native_session(std::unique_ptr<execution::NativeMemorySession> session);
    void reclaim_canonical_storage(std::size_t min_run);
    void with_native_memory(std::optional<MemoryFault>&, void*, execution::NativeMemory::LeaseCallback);
    [[nodiscard]] std::unique_ptr<execution::NativeMemoryLease>
    acquire_native_memory(std::optional<MemoryFault>& fault);
    [[nodiscard]] std::unique_ptr<execution::NativeSoftwareAssistLease>
    acquire_native_software_assist();
    bool copy_in_batch_locked(std::span<const CopyInOperation> operations,
        bool guest_write);
    [[nodiscard]] bool matches_resident_bytes_impl(std::uint32_t address,
        std::span<const std::byte> expected, bool require_private) const;
    void copy_resident_bytes_locked(
        std::uint32_t address, std::span<std::byte> data) const;
    struct ParallelView {
        void clear();
        JitPageTableStorage reads;
        JitPageTableStorage writes;
        std::unordered_set<std::uint32_t> touched;
        std::optional<std::size_t> owner;
    };
    struct ParallelState {
        std::map<std::size_t, std::unique_ptr<ParallelView>> views;
    };
    std::unique_ptr<ParallelState> parallel_state_;
    static thread_local ParallelAccess* parallel_scope_;
    [[nodiscard]] ParallelAccess* parallel_scope() const noexcept;
    void grant_parallel_page_locked(std::uint32_t address, bool writing,
        const ExecutionMemoryContext* context);
    void invalidate_parallel_page_locked(std::uint32_t address);
    void clear_parallel_views_locked();
    [[nodiscard]] std::uint8_t** parallel_table_locked(const ParallelAccess* scope, bool writing);

    struct Page {
        std::shared_ptr<GuestPageBacking> backing;
        std::uint64_t write_generation { };
        bool file_cached { };
        bool cold {};
        bool shared_writable { };
        bool file_writeback_capable { };
        // Writable file-backed MAP_SHARED mappings use coarse release-time
        // writeback so ordinary guest stores retain the direct JIT path.
        bool file_writeback { };
        // Only fork, file and private-object sharing can require a detach.
        mutable bool copy_on_write_possible { };
        // Imported COW views can observe writes through an existing shared
        // mapping until the first private store detaches their backing.
        bool copy_may_observe_shared { };
        std::shared_ptr<const std::array<std::byte, page_size>> instructions;

        bool writable_alias() const noexcept
        {
            return shared_writable || copy_may_observe_shared;
        }

        [[nodiscard]] bool externally_mutable_backing() const noexcept
        {
            return writable_alias() || (backing && backing->reflects_file_writes());
        }

        [[nodiscard]] bool needs_private_copy() const noexcept
        {
            return file_cached || (copy_on_write_possible && !shared_writable &&
                (copy_may_observe_shared || backing->copy_on_write_shared()));
        }
    };
    struct FileMapping {
        std::uint64_t end { };
        std::uint64_t file_offset { };
        std::shared_ptr<GuestFileBacking> backing;
        std::shared_ptr<FilePageCache> cache;
        PageMappingMode mode { PageMappingMode::CopyOnWrite };
        // Retain the original object/cache when VM_PROT_COPY shadows a file.
        bool needs_copy { };
        std::shared_ptr<const FilePageTransform> transform { };
        mutable FileReadAhead read_ahead { };

        [[nodiscard]] bool needs_pager() const noexcept
        {
            return !backing->immutable_file_view && !backing->immutable_snapshot &&
                !backing->shared_anonymous_pages;
        }
    };
    std::shared_ptr<SharedImmutableCodeCache> immutable_cache_;
    std::unique_ptr<SharedImmutableCodeGuard> guard_storage_;
    std::atomic<SharedImmutableCodeGuard*> immutable_guard_{};
    std::atomic<bool> immutable_debug_disabled_{};
    void observe_immutable_mapping_locked(std::uint32_t address, const FileMapping& mapping,
        MemoryPermission permissions, const std::shared_ptr<const DyldSharedCache>& generation);
    void immutable_change_locked(std::uint32_t first, std::uint64_t end, bool exclude = false);
    struct TrackedWriteRange {
        std::uint32_t begin { };
        std::uint64_t end { };
    };
    struct MappingLease {
        std::uint32_t begin { };
        std::uint64_t end { };
        bool observation_only { };
        std::weak_ptr<std::atomic_bool> observation { };
        std::uint32_t read_flag {};
        std::vector<std::uint32_t> read_pages {};
    };
    static constexpr std::size_t page_permission_chunk_size = 4096;
    static constexpr std::size_t page_permission_chunk_count =
        page_count / page_permission_chunk_size;
    // Stable slots for sparse 1 MiB regions. The bitmap includes pages
    // without a backing and allows range walks in guest address order.
    static constexpr std::size_t pages_per_chunk = 256;
    struct PageChunk {
        std::array<std::uint64_t, pages_per_chunk / 64> occupied {};
        std::array<std::unique_ptr<Page>, pages_per_chunk> pages;
    };
    struct SharedPageMap {
        // Stickily published. A relaxed reference count cannot establish
        // that a departing peer has finished reading the map.
        std::atomic<bool> shared { false };
        std::array<std::unique_ptr<PageChunk>, page_count / pages_per_chunk> chunks;

        Page* insert(std::uint32_t base, std::unique_ptr<Page> page);
        void erase(std::uint32_t base);
    };
    AddressSpace(std::shared_ptr<SharedPageMap> pages, std::shared_ptr<FilePageCache> cache);
    using PagePermissionChunk =
        std::array<std::uint8_t, page_permission_chunk_size>;
    using ReadLock = std::unique_lock<GuestMemoryGate>;
    using WriteLock = std::unique_lock<GuestMemoryGate>;

    template <typename T>
    [[nodiscard]] std::optional<T> read_integer(
        std::uint32_t address, MemoryPermission access,
        const ExecutionMemoryContext* context) const;
    template <typename T> bool write_integer(std::uint32_t address, T value,
        const ExecutionMemoryContext* context);
    struct ExclusiveAttempt {
        std::uint64_t key;
        bool accessible = false;
    };
    template <typename T, bool Reserved = false>
    bool compare_exchange_integer(std::uint32_t address, T expected, T value,
        ExclusiveAttempt* attempt = nullptr, const ExecutionMemoryContext* context = nullptr);
    template <typename T>
    [[nodiscard]] std::optional<T> exchange_integer(
        std::uint32_t address, T value, const ExecutionMemoryContext* context);

    template <typename T>
    [[nodiscard]] std::optional<T> exchange_split_integer_locked(std::uint32_t address,
        const T* expected, T value, const ExecutionMemoryContext* context);

    [[nodiscard]] bool private_anonymous_range_locked(std::uint32_t first, std::uint64_t end) const;
    [[nodiscard]] bool private_data_range_locked(std::uint32_t address,
        std::size_t size, MemoryPermission access) const;
    [[nodiscard]] bool direct_private_data_range_locked(std::uint32_t address,
        std::size_t size, MemoryPermission access) const;
    [[nodiscard]] bool try_write_leased_locked(
        std::uint32_t address, std::span<const std::byte> bytes);
    [[nodiscard]] bool try_direct_preceding_store_locked(
        const CopyInOperation& store);
    [[nodiscard]] bool range_accessible_locked(
        std::uint32_t address, std::size_t size, MemoryPermission access) const;
    static constexpr std::uint8_t mapped_page_flag = 0x80U;
    [[nodiscard]] bool page_accessible_locked(std::size_t index, MemoryPermission access) const
    {
        const auto required = mapped_page_flag | static_cast<std::uint8_t>(access);
        return (page_permission_locked(index) & required) == required;
    }
    static constexpr bool has_read_only_execute_permission(std::uint8_t flags)
    {
        constexpr auto executable = mapped_page_flag | static_cast<unsigned>(MemoryPermission::Execute);
        constexpr auto mask = executable | static_cast<unsigned>(MemoryPermission::Write);
        return (flags & mask) == executable;
    }
    [[nodiscard]] std::uint64_t resolved_reservation_key_locked(
        const GuestPageBacking& backing, std::uint32_t address) const noexcept;
    [[nodiscard]] const Page* find_page_locked(std::uint32_t address) const
    {
        const auto index = address / page_size;
        const auto& chunk = pages_->chunks[index / pages_per_chunk];
        return chunk ? chunk->pages[index % pages_per_chunk].get() : nullptr;
    }
    [[nodiscard]] Page* find_page_locked(std::uint32_t address)
    {
        return const_cast<Page*>(static_cast<const AddressSpace&>(*this).find_page_locked(address));
    }
    // Raw lookups are nonfaulting (including gate conflict predicates).
    // Only checked byte accesses can allocate and restore a cold backing.
    void restore_cold_page_locked(std::uint32_t base, Page& page);
    void restore_cold_range_locked(std::uint32_t first, std::uint64_t end);
    [[nodiscard]] const Page* resolve_page_locked(std::uint32_t address) const
    {
        const auto* page = find_page_locked(address);
        if (page && page->cold)
            const_cast<AddressSpace*>(this)->restore_cold_page_locked(
                address & ~(page_size - 1U), *const_cast<Page*>(page));
        return page;
    }
    // Snapshot each word before visiting its slots so the callback may
    // erase the current page, including the last page in a chunk.
    template <typename Predicate>
    bool all_resident_pages_locked(std::uint32_t first, std::uint64_t end, Predicate check) const
    {
        auto index = static_cast<std::size_t>(first / page_size);
        const auto limit = static_cast<std::size_t>((end + page_size - 1U) / page_size);
        while (index < limit) {
            const auto c = index / pages_per_chunk;
            const auto& chunk = pages_->chunks[c];
            const auto stop = std::min(limit, (c + 1) * pages_per_chunk);
            while (chunk && index < stop) {
                const auto word = index / 64;
                const auto next = std::min(stop, (word + 1) * 64);
                auto bits = chunk->occupied[word % chunk->occupied.size()] &
                    (~std::uint64_t { 0 } << (index % 64)) &
                    (~std::uint64_t { 0 } >> ((word + 1) * 64 - next));
                for (; bits; bits &= bits - 1) {
                    const auto page = word * 64 + static_cast<unsigned>(std::countr_zero(bits));
                    if (!check(static_cast<std::uint32_t>(page * page_size),
                            *chunk->pages[page % pages_per_chunk]))
                        return false;
                }
                index = next;
            }
            index = stop;
        }
        return true;
    }
    template <typename Visitor>
    void visit_pages_locked(std::uint32_t first, std::uint64_t end, Visitor visit) const
    {
        all_resident_pages_locked(first, end, [&](std::uint32_t base, Page& page) {
            visit(base, page);
            return true;
        });
    }
    [[nodiscard]] bool has_pages_locked(std::uint32_t first, std::uint64_t end) const
    {
        return !all_resident_pages_locked(first, end, [](std::uint32_t, const Page&) { return false; });
    }
    using FileMappingMap = std::map<std::uint32_t, FileMapping>;
    [[nodiscard]] FileMappingMap::const_iterator update_file_mapping_hint_locked(
        std::uint32_t address) const;
    [[nodiscard]] FileMappingMap::const_iterator file_mapping_at_or_after_locked(
        std::uint32_t address) const
    {
        const auto hint = file_mapping_hint_;
        if (hint != file_mappings_.end() && address >= file_hint_begin_ && address < hint->second.end)
            return hint;
        return update_file_mapping_hint_locked(address);
    }
    [[nodiscard]] const FileMapping* find_file_mapping_locked(
        std::uint32_t address) const;
    [[nodiscard]] Page* ensure_page_locked(std::uint32_t address)
    {
        ensure_unique_page_map_locked();
        auto* page = find_page_locked(address);
        if (page && page->backing)
            return page;
        return initialize_page_locked(address & ~(page_size - 1U), page);
    }
    [[nodiscard]] Page* insert_page_locked(std::uint32_t base)
    {
        return pages_->insert(base, std::make_unique<Page>());
    }
    [[nodiscard]] Page* initialize_page_locked(std::uint32_t base, Page* page);
    [[nodiscard]] bool prepare_file_page_in(std::uint32_t address,
        std::size_t size, MemoryPermission access, const ExecutionMemoryContext* context);
    [[nodiscard]] bool range_needs_file_fault_locked(
        std::uint32_t address, std::size_t size) const;
    [[nodiscard]] bool fault_file_pages(
        std::uint32_t address, std::size_t size);
    // Caller has validated the range and drained conflicting leases.
    [[nodiscard]] bool fault_file_pages_locked(std::uint32_t address, std::size_t size);
    [[nodiscard]] bool install_file_pages_locked(std::uint32_t address, std::size_t size);
    void unmap_file_mappings_locked(std::uint32_t address, std::uint64_t end);
    std::shared_ptr<FileWritebackRequest> flush_shared_file_pages_locked(
        std::uint32_t address, std::uint64_t end, bool synchronous = false);
    [[nodiscard]] std::optional<std::uint64_t> native_host_load_end_locked(
        std::uint32_t first, std::uint64_t end) const;
    bool admit_native_mapping_locked(std::uint32_t first, std::uint64_t end);
    void map_range_locked(std::uint32_t address, std::uint64_t end,
        MemoryPermission permissions, VmMappingAttributes attributes);
    std::size_t discard_private_pages_locked(std::uint32_t first, std::uint64_t end);
    void unmap_anonymous_extents_locked(std::uint32_t first, std::uint64_t end);
    void unmap_range_locked(std::uint32_t address, std::uint64_t end,
        bool flush_shared_files = true);
    [[nodiscard]] MappingObservation observe_mapping_locked(
        std::uint32_t address, std::size_t size);
    void invalidate_mapping_leases_locked(
        std::uint32_t address, std::uint64_t end);
    void invalidate_read_guards_locked(std::uint32_t address, std::uint64_t end);
    [[nodiscard]] std::uint64_t create_mapping_lease_locked(
        std::uint32_t address, std::uint64_t end);
    void privatize_range_locked(std::uint32_t address, std::uint64_t end);
    bool map_page_ranges(std::uint32_t address, std::uint32_t size,
        std::span<const std::shared_ptr<GuestPageBacking>> backings,
        std::span<const MappingRegion> regions, PageMappingMode mode,
        VmInheritance inheritance, std::uint64_t* mapping_lease_token);
    bool share_pages_locked(std::uint32_t address, std::uint64_t end,
        std::vector<std::shared_ptr<GuestPageBacking>>* output);
    bool fault_file_page_locked(std::uint32_t address, Page& page,
        const FileMapping& mapping, std::uint64_t file_offset,
        std::uint32_t byte_count, std::shared_ptr<GuestPageBacking> backing = {});
    void detach_page_map_locked();
    void ensure_unique_page_map_locked()
    {
        if (pages_->shared.load(std::memory_order_acquire))
            detach_page_map_locked();
    }
    void ensure_jit_page_tables_locked();
    enum class JitPageRefresh { All, Write, RevokeWrite };
    [[nodiscard]] bool allows_direct_write_locked(std::uint32_t base,
        const Page* page, std::uint8_t permissions, std::uint8_t translation,
        bool observes_native_mirror) const;
    void refresh_jit_page_locked(std::uint32_t address,
        JitPageRefresh refresh = JitPageRefresh::All, const Page* page = nullptr)
    {
        if (!parallel_state_ && exclusive_write_tracked_pages_.empty() &&
            !jit_instruction_page_table_ && !jit_read_page_table_ && !jit_write_page_table_)
            return;
        refresh_jit_page_tables_locked(address, refresh, page);
    }
    void refresh_jit_page_tables_locked(std::uint32_t address, JitPageRefresh refresh,
        const Page* page);
    void refresh_resident_jit_pages_locked(std::uint32_t first, std::uint64_t end);
    void refresh_jit_page_range_locked(
        std::uint32_t address, std::uint64_t end);
    void finish_shared_write_tracking_locked(std::uint64_t initial_epoch,
        std::size_t local_transitions, bool backing_may_have_aliases);
    void invalidate_shared_write_jit_pages_locked();
    void clear_jit_page_table_locked();
    [[nodiscard]] static std::byte read_byte_locked(
        const Page* page, std::uint32_t offset);
    [[nodiscard]] GuestPageBacking& writable_backing_locked(
        std::uint32_t address, Page& page, bool* jit_eligibility_changed = nullptr,
        bool guest_write = false, const ExecutionMemoryContext* context = nullptr,
        bool backing_locked = false);
    [[nodiscard]] bool reservation_invalidation_required_locked(
        const Page& page) const noexcept;
    void track_exclusive_backing_locked(const GuestPageBacking* backing);
    void clear_exclusive_write_backings_locked() noexcept;
    void guard_exclusive_jit_page_locked(std::uint32_t address, bool remove_shared_entry);
    void release_exclusive_write_tracking_locked(
        std::uint32_t address, std::size_t size);
    void mark_shared_backing_written_locked(
        Page& page, std::uint32_t offset, std::size_t size);
    [[nodiscard]] bool tracks_write_locked(
        std::uint32_t address, std::size_t size) const;
    void mark_scalar_written_locked(
        std::uint32_t address, std::size_t size, Page& page);
    void mark_written_locked(std::uint32_t address, std::size_t size);
    void mark_written_batch_locked(std::span<const WrittenRange> ranges);
    void note_canonical_page_change_locked(std::uint32_t base) const noexcept;
    void note_canonical_range_change_locked(std::uint32_t first, std::uint64_t end) const noexcept;
    void invalidate_canonical_validation_locked() const noexcept;
    void advance_canonical_epoch_locked() const noexcept;
    void mark_canonical_dirty_locked(std::uint32_t base) const noexcept;
    void note_native_page_change_locked(std::uint32_t base) noexcept;
    void note_native_range_change_locked(std::uint32_t first, std::uint64_t end) noexcept;
    void invalidate_native_mirrors_locked() const noexcept;
    void bump_executable_content_generation_locked() noexcept;
    void bump_executable_code_generation_locked() noexcept;
    void stamp_instruction_pages_locked(std::uint32_t, std::uint64_t end);
    void add_page_permissions_locked(
        std::uint32_t address, std::uint64_t end, MemoryPermission permissions);
    void set_page_permissions_locked(
        std::uint32_t address, std::uint64_t end, MemoryPermission permissions);
    void clear_page_permissions_locked(
        std::uint32_t address, std::uint64_t end);
    [[nodiscard]] std::uint8_t page_permission_locked(std::size_t index) const
    {
        const auto& chunk = page_permissions_[index / page_permission_chunk_size];
        return chunk ? (*chunk)[index % page_permission_chunk_size] : 0U;
    }
    [[nodiscard]] PagePermissionChunk& writable_page_permission_chunk_locked(
        std::size_t page_index);
    [[nodiscard]] ReadLock read_lock() const;
    [[nodiscard]] WriteLock write_lock();
    // Does not grant access to backing bytes or permission to revoke pointers.
    [[nodiscard]] WriteLock metadata_lock(const ExecutionMemoryContext* context = nullptr) const;
    [[nodiscard]] WriteLock scalar_access_lock(
        std::uint32_t address, std::size_t size, bool writing,
        const ExecutionMemoryContext* context) const;
    static thread_local const ExclusiveAccess* exclusive_access_;

    // Checked accesses and mapping changes take exclusive ownership. Native
    // slices use revocable read leases to keep direct pointers valid.
    mutable GuestMemoryGate mutex_;
    bool parallel_access_ { true };
    VmMap vm_map_;
    // VmMap coalesces adjacent ranges with identical rights. Keep anonymous
    // allocation boundaries separately so purging never crosses objects.
    struct PurgableState {
        std::uint32_t value {};
        bool debug_empty {};
    };
    struct AnonymousExtent {
        std::uint64_t end;
        std::shared_ptr<PurgableState> state {};
    };
    std::map<std::uint32_t, AnonymousExtent> anonymous_extents_;
    VmMap translation_profile_map_;
    // Guarded by the memory gate; count mapped backings, including aliases.
    // COW replacement does not change residency. Never update per load/store.
    std::atomic<std::size_t> mapped_page_count_ {}, resident_current_ {}, resident_maximum_ {};
    void record_resident_page_locked();
    [[nodiscard]] static TaskVmEvents* access_actor(const ExecutionMemoryContext* context) noexcept
    {
        return context ? context->actor_ : TaskVmEvents::current();
    }
    void account_vm_access_locked(std::uint32_t address, std::size_t size,
        MemoryPermission access, bool execution = false,
        TaskVmEvents* actor = TaskVmEvents::current(), bool failed_exclusive = false);
    bool fault_vm_page_locked(std::size_t index, std::uint8_t required,
        TaskVmEvents* actor, bool withhold_write);
    bool prepare_page_access_locked(std::size_t index, MemoryPermission access, TaskVmEvents* actor);
    bool prepare_scalar_access_locked(std::uint32_t address, std::size_t size,
        MemoryPermission access, TaskVmEvents* actor);
    std::shared_ptr<TaskVmEvents> task_vm_events_;
    // The emulated pmap is local to this address space. Fork shares VM
    // permission chunks and physical bytes, never installed translations.
    std::array<std::unique_ptr<PagePermissionChunk>,
        page_permission_chunk_count> vm_translations_ { };
    [[nodiscard]] std::uint8_t vm_translation_locked(std::size_t index) const
    {
        const auto& chunk = vm_translations_[index / page_permission_chunk_size];
        return chunk ? (*chunk)[index % page_permission_chunk_size] : 0U;
    }
    void set_vm_translation_locked(std::size_t index, std::uint8_t permissions);
    void trim_vm_translations_locked(std::uint32_t address, std::uint64_t end,
        std::uint8_t permissions);
    std::shared_ptr<SharedPageMap> pages_;
    // File-backed vm_map entries remain range metadata until a guest access
    // faults an individual page into pages_. This mirrors XNU's vnode pager and
    // avoids constructing thousands of page objects during mmap.
    struct AtlasPageOverride {
        std::shared_ptr<const ImmutableFileView> view;
        std::uint32_t page_index;
    };
    std::map<std::uint32_t, AtlasPageOverride> atlas_pages_;
    FileMappingMap file_mappings_;
    // All insertions, splits and removals invalidate the hint under the gate.
    mutable std::uint32_t file_hint_begin_ {};
    mutable FileMappingMap::const_iterator file_mapping_hint_ { file_mappings_.end() };
    // The interval map remains the source of truth for VM operations. A sparse
    // chunked byte index keeps callback permission checks O(1) while fork
    // clones share untouched chunks and detach only metadata ranges they
    // modify.
    std::array<std::shared_ptr<PagePermissionChunk>,
        page_permission_chunk_count>
        page_permissions_ { };
    // A fork or a uniform mapping publishes an immutable chunk. The first
    // partial edit detaches even if the other VM has since dropped its copy.
    std::bitset<page_permission_chunk_count> shared_permission_chunks_;
    std::unique_ptr<JitPageTableStorage> jit_instruction_page_table_;
    std::unique_ptr<JitPageTableStorage> jit_read_page_table_;
    std::unique_ptr<JitPageTableStorage> jit_write_page_table_;
    std::unique_ptr<JitPageBitmapStorage> jit_private_exclusive_bitmap_;
    // Only pages with a live direct-write entry can need invalidation when a
    // physical backing becomes write-tracked in another address space.  Keep a
    // sparse index instead of rescanning every resident guest page at each
    // CoreSurface/Mach shared-memory publication.
    // Reservations revoke and restore these entries frequently. Reuse flat
    // buckets instead of allocating a node on every restored write pointer.
    struct PageAddressHash {
        [[nodiscard]] std::size_t operator()(std::uint32_t address) const noexcept;
    };
    tsl::robin_pg_set<std::uint32_t, PageAddressHash> direct_jit_write_pages_;
    // Reservation aliases can only be shared-writable direct entries.
    tsl::robin_pg_set<std::uint32_t, PageAddressHash> direct_shared_jit_write_pages_;
    bool jit_page_table_enabled_ { };
    bool jit_write_page_table_enabled_ { true };
    // Each page carries a mask of live physical reservation granules. Keep
    // writes guarded until every marked granule is invalidated or the serial
    // processor switches Guest threads. Unmapping drops its markers too.
    // Flat storage reuses buckets across LDREX/STREX node churn. Prime bucket
    // counts avoid clustering the naturally page-aligned address keys.
    tsl::robin_pg_map<std::uint32_t, std::uint64_t>
        exclusive_write_tracked_pages_;
    // Physical keys are granule aligned. Odd tokens identify a single
    // serial monitor, including replacements on the very same granule.
    struct PrivateReservation {
        // A serial dispatch can test for outstanding VM work without taking
        // the gate. The payload is still only accessed under the gate.
        std::atomic<std::uint64_t> token { };
        std::uint64_t physical { };
        std::uint32_t address { };
        PrivateReservation& operator=(const PrivateReservation& other) noexcept
        {
            physical = other.physical;
            address = other.address;
            token.store(other.token.load(std::memory_order_relaxed), std::memory_order_release);
            return *this;
        }
    } private_reservation_;
    std::uint64_t private_sequence_ { };
    // Latest independent guard stamp per private granule. Retiring a stale
    // monitor must not remove a newer monitor's guard. Bounded by live slots.
    tsl::robin_pg_map<std::uint32_t, std::uint64_t> exclusive_guard_stamps_;
    // Conservative membership for guarded shared-writable backings. Private
    // writes resolve their virtual page marker directly, without this index.
    // Stale entries are harmless; shared stores use it to reject unrelated
    // reservations without scanning all virtual page markers.
    struct BackingPointerHash {
        std::size_t operator()(const GuestPageBacking* backing) const noexcept;
    };
    tsl::robin_pg_set<const GuestPageBacking*, BackingPointerHash>
        exclusive_write_backings_;
    // Dense occupied-key list makes reset independent of retained bucket count.
    std::vector<const GuestPageBacking*> exclusive_write_backing_keys_;
    std::atomic<bool> exclusive_write_tracking_active_ { };
    std::atomic<std::uint64_t> observed_shared_write_tracking_epoch_ { };
    std::vector<TrackedWriteRange> tracked_write_ranges_;
    std::unordered_set<std::uint32_t> write_tracked_pages_;
    std::uint64_t write_generation_ { };
    std::atomic<std::uint64_t> executable_content_generation_ { 1U };
    std::atomic<std::uint64_t> executable_code_generation_ { 1U };
    std::atomic<std::uint64_t> translation_profile_mapping_generation_ { 1U };
    std::map<std::uint64_t, MappingLease> mapping_leases_;
    std::uint64_t next_mapping_lease_token_ { 1 };
    std::shared_ptr<FilePageCache> file_page_cache_;
    std::shared_ptr<HostFilePager> file_pager_;
    // Publish both inclusive bounds together. Page alignment leaves last == 0
    // for the empty span, even when the first page is mapped at address zero.
    struct PagerSpan {
        std::uint32_t first { UINT32_MAX };
        std::uint32_t last {};
    };
    std::atomic<PagerSpan> pager_span_ { PagerSpan {} };
    std::shared_ptr<HostSharedFileWriter> shared_file_writer_;
    std::function<void()> exclusive_write_observer_;
    NativeTrackedPages<page_size> native_write_tracked_pages_;
    NativeTrackedPages<page_size> native_canonical_tracked_pages_;
    // Physical reservation lookup can publish under a shared memory lock.
    mutable std::atomic<std::uint64_t> native_canonical_epoch_ { 1 };
    mutable std::array<std::uint32_t, 128> native_canonical_changes_ {};
    mutable std::atomic<unsigned> native_canonical_change_count_ {};
    mutable std::atomic<bool> native_canonical_dirty_all_ { true };
    std::uint64_t native_canonical_checked_epoch_ {};
    std::optional<std::uint32_t> native_image_probe_address_;
    struct NativeReleaseStore {
        std::uint32_t entry;
        std::uint32_t offset;
        FirmwareRoutine routine;
    };
    std::optional<NativeReleaseStore> native_release_store_;
    std::vector<execution::NativeFastTrapSite> native_fast_traps_;
    std::atomic<NativeRunnerState> native_runner_state_ { NativeRunnerState::Unattached };
    std::uint64_t native_image_epoch_ {}, native_layout_generation_ {}, native_residency_epoch_ {};
    std::uint32_t native_compress_cursor_ {};
    std::weak_ptr<void> native_retirement_fence_;
    std::unique_ptr<NativeColdPageStore> native_cold_pages_;
    std::chrono::steady_clock::time_point native_hibernate_after_ {};
    bool native_exec_after_worker_ = false;
    bool native_layout_staging_exec_ = false;
    bool writable_page_locked(std::uint32_t address) const;
    void split_shared_files_locked(std::uint32_t address, std::uint64_t end, bool all);
    void update_shared_permissions_locked(std::uint32_t address, std::uint64_t end, bool writable);
    static unsigned shared_bucket(const GuestFileBacking* file) noexcept;
    static unsigned shared_bucket(const Page& page) noexcept;
    void adjust_shared_locked(unsigned bucket, int readers, int writers) noexcept;
    std::array<std::uint32_t, 64> native_shared_read_counts_ {}, native_shared_write_counts_ {};
    std::atomic<std::uint64_t> native_shared_read_mask_ {}, native_shared_write_mask_ {};
    std::size_t native_active_lanes_ {};
    std::uint64_t active_reads_ {}, active_writes_ {};
    // Foreign canonical slots need not belong to a local arena or session.
    bool imported_native_slots_ { };
    std::unique_ptr<execution::NativeMemorySession> native_memory_session_;
    std::array<std::shared_ptr<NativeCanonicalArena>,
        execution::native_canonical_arena_count> native_canonical_arenas_;
    // Only in-place changes of FileMapping::needs_copy can change a file
    // interval's canonical eligibility without replacing its resident page.
    std::uint64_t native_file_copy_revision_ = 1;
};

} // namespace ilemu
