// SPDX-License-Identifier: GPL-3.0-or-later
//
// Cache file-backed guest pages while tracking host-file generations
// and writeback identity.

#pragma once

#include "foundation/surface_publication_gate.hpp"

#include "foundation/shared_memory_identity.hpp"
#include <array>
#include <atomic>
#include <cassert>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "foundation/content_identity.hpp"

namespace ilemu {

inline constexpr std::uint32_t guest_memory_page_size = 4096;
inline constexpr std::uint32_t guest_exclusive_granule_size = 64;
inline constexpr std::size_t guest_file_read_batch_pages = 32;
using GuestPageBytes = std::array<std::byte, guest_memory_page_size>;
class NativeCanonicalSlot;

// Runtime-only identity of the host file object and metadata generation
// observed while its descriptor was opened. ContentIdentity alone is
// insufficient: an atomic replacement can preserve bytes while changing the
// vnode that a shared mapping must write back to. This type must never be
// folded into PortableExecutableIdentity or PortableLayoutIdentity.
struct RuntimeBackingGeneration {
    std::uint64_t device { };
    std::uint64_t inode { };
    std::uint64_t file_size { };
    std::int64_t modified_seconds { };
    std::int64_t modified_nanoseconds { };
    std::int64_t changed_seconds { };
    std::int64_t changed_nanoseconds { };

    friend constexpr bool operator==(const RuntimeBackingGeneration&,
        const RuntimeBackingGeneration&) = default;
    friend constexpr auto operator<=>(const RuntimeBackingGeneration&,
        const RuntimeBackingGeneration&) = default;
};

// Keep the existing public spelling source-compatible while callers migrate
// to the explicit runtime-generation name.
using GuestFileGeneration = RuntimeBackingGeneration;

[[nodiscard]] std::optional<GuestFileGeneration> file_descriptor_generation(int descriptor);

// Cross-process immutable backing for a validated file generation. The
// backing file is content-addressed and opened read-only, then mapped through
// the OS page cache so emulator processes share clean host pages. The lease
// keeps the backing pathname alive until every process using it has released
// its mapping; stale leases are reclaimed after a crashed process exits.
class ImmutableFileView {
public:
    ~ImmutableFileView();

    ImmutableFileView(const ImmutableFileView&) = delete;
    ImmutableFileView& operator=(const ImmutableFileView&) = delete;
    ImmutableFileView(ImmutableFileView&&) = delete;
    ImmutableFileView& operator=(ImmutableFileView&&) = delete;

    [[nodiscard]] static std::shared_ptr<const ImmutableFileView> open(
        const std::filesystem::path& source_path,
        const GuestFileGeneration& generation,
        const ContentIdentity& content_identity, std::uint64_t byte_size);

    // Standalone loader snapshots have no exportable descriptor. Passing
    // an empty span probes the live index without reading the file again.
    [[nodiscard]] static std::shared_ptr<const ImmutableFileView> snapshot(
        const GuestFileGeneration& generation, const ContentIdentity& identity,
        std::span<const std::byte> bytes = {});

    [[nodiscard]] static std::shared_ptr<const ImmutableFileView> publish(
        std::span<const std::byte> bytes);
    // Hold the returned pin until the descriptor has been sent to the runner.
    [[nodiscard]] std::shared_ptr<const int> acquire_read_only_descriptor() const;
    // Legacy borrowers require a stable descriptor for the lifetime of the view.
    [[nodiscard]] int read_only_descriptor() const noexcept;
    [[nodiscard]] std::uint64_t size() const noexcept { return byte_size_; }
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept;
    [[nodiscard]] std::span<const std::byte> range(
        std::uint64_t offset, std::uint64_t size) const noexcept;
    [[nodiscard]] const std::filesystem::path& backing_path() const noexcept
    {
        return backing_path_;
    }
    [[nodiscard]] const GuestFileGeneration& generation() const noexcept
    {
        return generation_;
    }
    [[nodiscard]] const ContentIdentity& content_identity() const noexcept
    {
        return content_identity_;
    }

private:
    static std::shared_ptr<const ImmutableFileView> open_impl(
        const std::filesystem::path& source_path, const GuestFileGeneration& generation,
        const ContentIdentity& identity, std::span<const std::byte> generated);
    ImmutableFileView(std::uint64_t device, std::uint64_t inode, void* mapping,
        std::uint64_t byte_size, std::filesystem::path backing_path,
        std::filesystem::path lease_path, GuestFileGeneration generation,
        ContentIdentity content_identity) noexcept;

    std::uint64_t device_, inode_;
    void* mapping_ { };
    std::uint64_t byte_size_ { };
    std::filesystem::path backing_path_;
    std::filesystem::path lease_path_;
    GuestFileGeneration generation_;
    ContentIdentity content_identity_;
    mutable std::once_flag descriptor_once_;
    mutable std::shared_ptr<const int> borrowed_descriptor_;
};

enum class GuestFileMutationKind : std::uint8_t {
    Observation,
    Write,
    Truncate,
    Rename,
    Unlink,
    SharedWriteback,
    InstallReplace,
    // Structural notifications describe a directory entry namespace change.
    // They are consumed by the executable catalog as subtree boundaries and
    // must not be filtered by the old executable-path index.
    SubtreeCreate,
    SubtreeRemove,
    Metadata,
};

struct GuestFileGenerationSnapshot {
    std::uint64_t revision { };
    std::optional<GuestFileGeneration> generation;
    GuestFileMutationKind last_mutation { GuestFileMutationKind::Observation };
    // The watcher records the stable bytes observed for this namespace path.
    // Guest writes clear this value until a subsequent stable observation; this
    // lets a duplicate inotify event be merged without hiding a same-generation
    // external content change.
    std::optional<ContentIdentity> content_identity;
};

struct GuestFileMutationEvent {
    std::uint64_t sequence { };
    std::filesystem::path path;
    GuestFileMutationKind mutation { GuestFileMutationKind::Observation };
    // The bounded event queue overflowed.  The path is advisory; consumers
    // must rescan their own authoritative root rather than trust individual
    // events that were evicted before this marker was published.
    bool dirty_subtree { };
};

// Socket and vnode subscriptions share one ID space. Zero means untracked.
inline std::uint32_t allocate_io_object_id() noexcept
{
    static std::atomic_uint32_t next { 1 };
    auto id = next.fetch_add(1, std::memory_order_relaxed);
    while (!id)
        id = next.fetch_add(1, std::memory_order_relaxed);
    return id;
}

struct VnodeWatchHandle {
    const std::uint32_t io_object_id { allocate_io_object_id() };
    // Zero explicitly invalidates a snapshot until the next stat.
    std::atomic_uint64_t revision { };
    // Written under the registry lock. Each observer compares its own revision.
    struct Changes {
        std::uint64_t write { }, extend { }, attrib { }, removed { }, renamed { };
    } changes;
};

// One emulator-wide view of pathname generations. A pathname is only a lookup
// key: mappings retain their own GuestFileBacking and therefore keep an old
// vnode/generation alive after replacement or unlink. Mutations advance the
// revision even when coarse host timestamps do not change.
class GuestFileGenerationRegistry {
public:
    void set_watch_notifier(std::function<void(std::uint32_t)> notify);
    [[nodiscard]] std::shared_ptr<const VnodeWatchHandle> acquire_watch(
        const std::string& normalized_path, GuestFileGenerationSnapshot& initial);
    [[nodiscard]] static std::string normalize_watch_path(
        const std::filesystem::path& path);
    [[nodiscard]] GuestFileGenerationSnapshot observe(
        const std::filesystem::path& path);
    [[nodiscard]] GuestFileGenerationSnapshot observe_watch(
        const std::string& normalized_path, const std::filesystem::path& path,
        const VnodeWatchHandle* handle, VnodeWatchHandle::Changes& changes);
    [[nodiscard]] GuestFileGenerationSnapshot publish(
        const std::filesystem::path& path, GuestFileMutationKind mutation);
    [[nodiscard]] GuestFileGenerationSnapshot publish_descriptor(
        const std::filesystem::path& path, int file_descriptor,
        GuestFileMutationKind mutation,
        std::optional<ContentIdentity> content_identity = std::nullopt);
    void publish_rename(const std::filesystem::path& source,
        const std::filesystem::path& destination);
    void publish_subtree_create(const std::filesystem::path& path);
    void publish_subtree_remove(const std::filesystem::path& path);
    void publish_subtree_rename(const std::filesystem::path& source,
        const std::filesystem::path& destination);
    // Mutation notifications are deliberately bounded and coalesced by path.
    // Consumers may drain them from the emulator's serialized control loop;
    // pathname generations remain authoritative even if a non-critical event
    // is evicted under sustained write load.
    [[nodiscard]] std::vector<GuestFileMutationEvent> take_mutations(
        std::size_t maximum_events);
    [[nodiscard]] std::size_t pending_mutation_count() const;
    [[nodiscard]] bool mutations_pending() const noexcept
    {
        return mutations_pending_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::optional<GuestFileGenerationSnapshot> current(
        const std::filesystem::path& path) const;
    [[nodiscard]] std::size_t tracked_path_count() const;
    // Advances for every published mutation, including coalesced catalog
    // events. Readiness consumers can avoid pathname probes while unchanged.
    [[nodiscard]] std::uint64_t mutation_generation() const noexcept
    {
        return mutation_generation_.load(std::memory_order_acquire);
    }

private:
    friend class FilePageCache;

    struct Entry {
        GuestFileGenerationSnapshot snapshot;
        std::list<std::string>::iterator lru_position;
        bool needs_reobserve { };
        std::weak_ptr<VnodeWatchHandle> watch;
    };
    using EntryMap = std::map<std::string, Entry, std::less<>>;
    using VnodeIdentity = std::pair<std::uint64_t, std::uint64_t>;
    struct EntryPathLess {
        bool operator()(EntryMap::iterator left, EntryMap::iterator right) const
        {
            return left->first < right->first;
        }
    };

    [[nodiscard]] static std::string normalize_path(
        const std::filesystem::path& path);
    [[nodiscard]] static std::optional<GuestFileGeneration> read_generation(
        const std::filesystem::path& path);
    [[nodiscard]] GuestFileGenerationSnapshot record(
        const std::filesystem::path& path,
        std::optional<GuestFileGeneration> generation,
        GuestFileMutationKind mutation, bool force_revision,
        std::optional<ContentIdentity> content_identity = std::nullopt);
    [[nodiscard]] GuestFileGenerationSnapshot record_normalized(
        const std::string& normalized_path,
        std::optional<GuestFileGeneration> generation,
        GuestFileMutationKind mutation, bool force_revision,
        std::optional<ContentIdentity> content_identity = std::nullopt);
    [[nodiscard]] GuestFileGenerationSnapshot observe_normalized(
        std::string normalized_path, const GuestFileGeneration& generation);
    [[nodiscard]] GuestFileGenerationSnapshot record_descriptor(
        const std::filesystem::path& path,
        const GuestFileGeneration& generation, GuestFileMutationKind mutation,
        std::optional<ContentIdentity> content_identity = std::nullopt);
    [[nodiscard]] EntryMap::iterator ensure_entry_locked(
        const std::string& normalized_path);
    void touch_entry_locked(EntryMap::iterator iterator);
    void erase_entry_locked(EntryMap::iterator iterator);
    void set_snapshot_locked(EntryMap::iterator iterator,
        GuestFileGenerationSnapshot snapshot);
    void invalidate_watch_locked(Entry& entry);
    void erase_subtree_entries_locked(const std::string& normalized_path,
        GuestFileMutationKind mutation);
    std::function<void(std::uint32_t)> notify_watch_;
    std::atomic_bool mutations_pending_ { };
    void evict_entries_locked();
    void enqueue_mutation_locked(
        const std::string& normalized_path, GuestFileMutationKind mutation);

    mutable std::mutex mutex_;
    std::uint64_t next_revision_ { 1 };
    std::uint64_t next_mutation_sequence_ { 1 };
    std::atomic_uint64_t mutation_generation_ { 1 };
    EntryMap entries_;
    // Borrow stable canonical entries; alias notifications retain path order.
    std::map<VnodeIdentity, std::set<EntryMap::iterator, EntryPathLess>>
        vnode_aliases_;
    std::list<std::string> entry_lru_;
    static constexpr std::size_t maximum_tracked_paths = 32U * 1024U;
    static constexpr std::size_t maximum_pending_mutations = 512;
    std::deque<GuestFileMutationEvent> pending_mutations_;
};

struct GuestFileIoState {
    ~GuestFileIoState();
    [[nodiscard]] bool synchronize();

    mutable std::mutex mutex;
    int file_descriptor { -1 };
    // Shared by every generation of a live vnode. Descriptor writes retain
    // this owner while asynchronous host I/O races VM mapping writeback.
    mutable std::atomic<std::uint64_t> writeback_revision { 0 };
    // The vnode's logical bytes remain visible to lazy faults while immutable
    // writeback snapshots are queued. Independent of descriptor I/O.
    mutable std::mutex writeback_mutex;
    mutable std::map<std::uint64_t, std::shared_ptr<const GuestPageBytes>> pending_writeback_pages;
};

class SharedAnonymousPages;

struct GuestFileBacking {
    GuestFileBacking(std::filesystem::path file_path,
        std::uint64_t mapping_start, std::uint64_t mapping_end)
        : path(std::move(file_path))
        , io_state { std::make_shared<GuestFileIoState>() }
        , first_offset(mapping_start)
        , end_offset(mapping_end)
    {
    }

    std::filesystem::path path;
    std::string cache_path;
    std::uintmax_t file_size { };
    std::filesystem::file_time_type modified;
    GuestFileGeneration generation;
    std::uint64_t generation_revision { };
    ContentIdentity content_identity;
    // Executable loaders that already captured a validated file generation can
    // retain that immutable image for byte-lazy faults. Ordinary mmap keeps the
    // descriptor-backed path and its normal live-file semantics.
    std::shared_ptr<const std::vector<std::byte>> immutable_snapshot;
    std::shared_ptr<const ImmutableFileView> immutable_file_view;
    std::weak_ptr<GuestFileGenerationRegistry> generation_registry;
    // The descriptor is opened when the mapping is created and shared by range
    // splits. This preserves the old vnode/file object across atomic rename.
    std::shared_ptr<GuestFileIoState> io_state;
    // Canonical live vnode owner, independent of path/content generations and
    // page-cache residency. Its retained descriptor prevents inode reuse.
    std::shared_ptr<const GuestFileIoState> object_identity;
    std::shared_ptr<SharedAnonymousPages> shared_anonymous_pages;
    std::uint64_t first_offset { };
    std::uint64_t end_offset { };
    // Keep data-only immutable views separate from pages carrying code proofs.
    bool immutable_data_only { };
};

class FilePageCache;
class SharedFileWriteback;
class HostSharedFileWriter;
class FileWritebackRequest;
class PreparedFilePages;

// A pinned file range awaiting identity verification. A pending preparation
// does not expose a backing; completion publishes only a fully validated one.
class FileMappingPreparation {
public:
    // A shared vnode may grow after mmap. Its reserved range is independent
    // of the bytes available to the pager at the time of the call.
    enum class Extent { Fixed, LiveVnode };
    enum class Identity { Generation, Content };
    [[nodiscard]] static std::shared_ptr<FileMappingPreparation> begin(
        std::shared_ptr<FilePageCache> cache, const std::filesystem::path& path,
        std::uint64_t file_offset, std::uint64_t size, int source_descriptor = -1,
        bool defer_completion = false,
        std::uint64_t eof_alignment = guest_memory_page_size,
        Extent extent = Extent::Fixed, Identity identity = Identity::Content);
    [[nodiscard]] bool ready() const noexcept;
    // Worker-selection hint for HostFileMappingPreparer. Both lanes run complete().
    [[nodiscard]] bool requires_identity() const noexcept
    {
        return use_identity_lane_;
    }
    [[nodiscard]] std::optional<std::shared_ptr<GuestFileBacking>> result() const;
    void complete();
    // Serial kernel boundary releases the retained admission ticket.
    void commit();
    void retain_admission(std::shared_ptr<void> admission)
    {
        admission_ = std::move(admission);
    }

private:
    friend class FilePageCache;
    std::shared_ptr<FilePageCache> cache_;
    std::function<std::shared_ptr<GuestFileBacking>()> completion_;
    std::shared_ptr<GuestFileBacking> result_;
    std::shared_ptr<void> admission_;
    bool use_identity_lane_ { };
    std::atomic_flag started_ { };
    std::atomic<bool> ready_ { false };
};

// An aggregate version for anonymous physical pages owned by one IOSurface.
// Writes remain protected by the existing backing locks. The counter allows
// a reader reusing an already retained snapshot to detect in-flight writes.
class GuestSurfaceWriteTracker {
public:
    explicit GuestSurfaceWriteTracker(std::uint64_t publication) noexcept
        : publication_ { publication }
    {
    }

    class Write {
    public:
        explicit Write(GuestSurfaceWriteTracker* tracker) noexcept
            : tracker_ { tracker }
        {
            if (tracker_)
                tracker_->begin();
        }
        ~Write()
        {
            if (tracker_)
                tracker_->finish();
        }
        Write(const Write&) = delete;
        Write& operator=(const Write&) = delete;
        Write(Write&& other) noexcept : tracker_ { other.tracker_ }
        {
            other.tracker_ = nullptr;
        }
    private:
        GuestSurfaceWriteTracker* tracker_;
    };

    [[nodiscard]] std::optional<std::uint64_t> generation() const noexcept;
    [[nodiscard]] bool usable() const noexcept;
    [[nodiscard]] std::uint64_t publication() const noexcept { return publication_; }
    [[nodiscard]] SurfacePublicationGate& publication_gate() noexcept { return publication_gate_; }
    void disable() noexcept;

private:
    void begin() noexcept;
    void finish() noexcept;

    static constexpr std::uint64_t writer = std::uint64_t { 1 } << 48;
    static constexpr std::uint64_t version_mask = writer - 1;
    static constexpr std::uint64_t disabled = std::uint64_t { 1 } << 63;
    const std::uint64_t publication_;
    std::atomic<std::uint64_t> state_ { };
    SurfacePublicationGate publication_gate_;
};

struct GuestPageBacking {
    // The first export or import fixes the stripe for every future alias.
    std::atomic<std::uint64_t> shared_group_id {};

private:
    using ByteView = std::span<const std::byte, guest_memory_page_size>;
    // Preserve vector and cache-line alignment for owned storage.
    struct alignas(64) OwnedBytes {
        GuestPageBytes bytes;
    };
    struct BorrowedBytes {
        ByteView bytes;
        std::shared_ptr<GuestFileBacking> file;
        std::uint64_t file_offset;
    };

public:
    GuestPageBacking();
    enum class InitialTracking { SharedWrites };
    explicit GuestPageBacking(InitialTracking);
    explicit GuestPageBacking(std::shared_ptr<NativeCanonicalSlot>);
    explicit GuestPageBacking(BorrowedBytes source);
    ~GuestPageBacking();
    GuestPageBacking(const GuestPageBacking& other);
    GuestPageBacking& operator=(const GuestPageBacking&) = delete;

    // Includes unmapped cache entries and other sessions, so this is an
    // upper bound on the resident backing count of any single session.
    [[nodiscard]] static std::size_t live_count() noexcept;
    // Count physical slots until the last pin goes away, including pins
    // held by a stopped helper awaiting reap.
    inline static std::atomic_size_t owned_backing_pages {}, borrowed_backing_pages {}, canonical_slot_pages {};
    // ARM64's direct page tables use one pointer type for read and write
    // entries. File-cached pages are installed read-only and detached before
    // a store. Other consumers use bytes() for a const view.
    class PageBytes {
    public:
        explicit PageBytes(GuestPageBacking& page) : page_ { page } { }
        [[nodiscard]] ByteView operator()() const noexcept
        {
            return ByteView { page_.bytes_, guest_memory_page_size };
        }
        [[nodiscard]] const std::byte* data() const noexcept { return page_.bytes_; }
        [[nodiscard]] std::byte* data() noexcept
        {
            return const_cast<std::byte*>(page_.bytes_);
        }
        auto begin() { return page_.writable_bytes().begin(); }
        auto end() { return page_.writable_bytes().end(); }
        auto begin() const { return operator()().begin(); }
        auto end() const { return operator()().end(); }
        auto size() const noexcept { return guest_memory_page_size; }
        void fill(std::byte value) { page_.writable_bytes().fill(value); }
        std::byte& operator[](std::size_t i) { return page_.writable_bytes()[i]; }
        const std::byte& operator[](std::size_t i) const { return page_.bytes_[i]; }

    private:
        GuestPageBacking& page_;
    };
    PageBytes bytes { *this };
    [[nodiscard]] GuestPageBytes copy_bytes() const;
    [[nodiscard]] const std::shared_ptr<NativeCanonicalSlot>& native_slot() const noexcept
    {
        return native_slot_;
    }

    // The initial reservation seed uniquely names this physical storage and
    // stays fixed when individual exclusive granules are invalidated. Reading
    // it neither allocates reservation metadata nor retains the page.
    [[nodiscard]] std::uint64_t storage_identity() const noexcept
    {
        return reservation_identity_.load(std::memory_order_relaxed);
    }

    // Instruction views share this physical lock across address-space aliases.
    // Checked shared writers hold the write lock through generation publication.
    // Private writes are excluded by their AddressSpace lease or detach via COW.
    [[nodiscard]] std::shared_lock<std::shared_mutex> lock_instruction_read() const
    {
        return std::shared_lock { cold().instruction_mutex };
    }
    [[nodiscard]] std::shared_lock<std::shared_mutex> lock_instruction_read(bool acquire) const
    {
        if (!acquire)
            return {};
        return lock_instruction_read();
    }
    [[nodiscard]] std::shared_lock<std::shared_mutex> try_lock_instruction_read() const
    {
        return std::shared_lock { cold().instruction_mutex, std::try_to_lock };
    }
    [[nodiscard]] std::unique_lock<std::shared_mutex> lock_instruction_write(
        bool shared = true) const
    {
        if (!shared)
            return {};
        return std::unique_lock { cold().instruction_mutex };
    }

    // Shared aliases use the same physical granule identity. Only writes to
    // that granule revoke it; copy-on-write starts a fresh set of identities.
    [[nodiscard]] std::uint64_t reservation_identity(
        std::uint32_t offset = 0) const noexcept;
    void invalidate_reservation_identity(std::uint32_t offset = 0,
        std::size_t size = guest_memory_page_size) noexcept;

    void mark_verified_code(std::uint32_t start, std::uint32_t end) noexcept;
    [[nodiscard]] bool verified_code(std::uint32_t start, std::size_t size) const noexcept;
    void invalidate_verified_code() noexcept;

    // File-backed mappings are materialized on first guest access. Anonymous
    // and IPC-backed pages have no source and remain ordinary byte arrays.
    // True when this access populated a previously unmaterialized file page.
    bool materialize() const;
    [[nodiscard]] bool needs_file_read() const;
    // A consumer of a shared mapping can opt its physical page into a common
    // write generation. Later aliases then retain cross-address-space dirty
    // visibility without observing or copying each individual store.
    [[nodiscard]] bool enable_shared_write_tracking();
    [[nodiscard]] bool shared_write_tracking_enabled() const noexcept
    {
        return shared_write_tracking_.load(std::memory_order_acquire);
    }
    [[nodiscard]] static std::uint64_t shared_write_tracking_epoch();
    [[nodiscard]] std::uint64_t shared_write_generation() const;
    void enable_shared_execution_tracking();
    [[nodiscard]] static std::uint64_t shared_execution_generation() noexcept;
    [[nodiscard]] std::shared_ptr<const std::atomic<std::uint64_t>>
    pin_shared_write_generation();
    void mark_shared_write();
    // A firmware synchronization boundary can publish a completed range of
    // direct Guest writes once, without keeping every individual store on the
    // checked callback path.
    void publish_shared_write() noexcept;
    [[nodiscard]] bool file_backed() const;
    // Once published to a fork peer, the original bytes stay read-only
    // even after the other address space drops its last reference.
    void mark_copy_on_write_shared() noexcept
    {
        copy_on_write_shared_.store(true, std::memory_order_release);
    }
    [[nodiscard]] bool copy_on_write_shared() const noexcept
    {
        return copy_on_write_shared_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool reflects_file_writes() const noexcept
    {
        return reflects_file_writes_;
    }
    // Installed once while the backing is still owned by its creator. The
    // page retains the tracker for all later aliases and maps.
    [[nodiscard]] bool bind_surface_tracker(
        const std::shared_ptr<GuestSurfaceWriteTracker>& tracker);
    [[nodiscard]] GuestSurfaceWriteTracker* surface_tracker() const noexcept
    {
        return surface_tracker_.load(std::memory_order_acquire);
    }
    [[nodiscard]] SurfacePublicationGate* surface_publication_gate() const noexcept
    {
        auto* tracker = surface_tracker();
        return tracker ? &tracker->publication_gate() : nullptr;
    }
    [[nodiscard]] bool shared_file_vnode() const { return shared_vnode_; }
    [[nodiscard]] std::optional<SharedMemoryIdentity> shared_file_identity(
        std::uint32_t offset) const;
    [[nodiscard]] std::shared_ptr<GuestFileIoState> writeback_io_state() const;

private:
    friend class AddressSpace;
    friend class FilePageCache;
    friend class FileMappingPreparation;
    friend class SharedFileWriteback;
    friend class FilePageRead;
    friend class PreparedFilePages;

    [[nodiscard]] bool has_immutable_bytes() const noexcept
    {
        return !owned_bytes_ && !native_slot_;
    }
    [[nodiscard]] GuestPageBytes& writable_bytes() const noexcept
    {
        assert(!has_immutable_bytes());
        if (owned_bytes_)
            return owned_bytes_->bytes;
        return *native_bytes_;
    }

    std::unique_ptr<OwnedBytes> owned_bytes_;
    std::shared_ptr<NativeCanonicalSlot> native_slot_;
    GuestPageBytes* native_bytes_ = nullptr;
    // Direct JIT reads use a stable address. file_writeback_ pins any mapped
    // bytes for the backing's lifetime.
    const std::byte* const bytes_;
    mutable std::mutex mutex_;
    // File origin and the reservation seed stay inline: immutable views
    // pin their source, and storage_identity() must remain allocation-free.
    struct ColdState {
        std::shared_mutex instruction_mutex;
        std::shared_ptr<const GuestPageBytes> flushed;
        std::shared_ptr<FileWritebackRequest> request;
        std::shared_ptr<std::atomic<std::uint64_t>> token;
    };
    ColdState& cold() const
    {
        std::call_once(cold_once_, [this] { cold_ = std::make_unique<ColdState>(); });
        return *cold_;
    }
    mutable std::unique_ptr<ColdState> cold_;
    mutable std::shared_ptr<GuestFileBacking> file_backing_;
    std::shared_ptr<GuestFileBacking> file_writeback_;
    std::uint64_t file_offset_ { };
    std::uint32_t file_byte_count_ { };
    std::atomic<std::uint64_t> reservation_identity_ { };
    std::atomic<std::uint32_t> verified_code_range_ { };
    using ReservationGranules = std::array<std::atomic<std::uint64_t>,
        guest_memory_page_size / guest_exclusive_granule_size>;
    // Most pages never participate in exclusives. Publish this lazily and
    // retain it until the physical backing dies so readers need no page lock.
    mutable std::atomic<ReservationGranules*> reservation_granules_ { };
    // Set before this page is published and never changed afterwards. This
    // avoids taking the page lock for anonymous and already-private pages.
    mutable std::once_flag cold_once_;
    bool has_file_source_ { };
    bool reflects_file_writes_ { };
    bool shared_vnode_ { };
    // A published weak owner token must survive the next private write.
    std::atomic<bool> shared_identity_published_ { };
    std::atomic<bool> copy_on_write_shared_ { };
    std::atomic<bool> shared_write_tracking_ { };
    std::atomic<bool> shared_execution_tracking_ { };
    // Only lazy descriptor pages start pending. The transition to ready
    // publishes fully initialized bytes, including asynchronous page-ins.
    mutable std::atomic<bool> file_read_pending_ {};
    void finish_file_read_locked() const noexcept
    {
        file_backing_.reset();
        file_read_pending_.store(false, std::memory_order_release);
    }
    std::atomic<std::uint64_t> shared_write_generation_ { };
    // The observer owns only the token; it cannot make a COW backing look
    // shared. The backing owns its token for the whole publication lifetime.
    std::atomic<std::atomic<std::uint64_t>*> shared_write_token_ptr_ { };
    std::shared_ptr<GuestSurfaceWriteTracker> surface_tracker_owner_;
    std::atomic<GuestSurfaceWriteTracker*> surface_tracker_ { };
};

// A volatile VM object owns physical 4 KiB pages for its lifetime, including
// intervals between mappings. Both guest ABIs fault these pages by offset.
class SharedAnonymousPages {
public:
    [[nodiscard]] std::shared_ptr<GuestPageBacking> at(std::uint64_t offset);

private:
    std::mutex mutex_;
    std::map<std::uint64_t, std::shared_ptr<GuestPageBacking>> pages_;
};

// Process-family cache for immutable firmware file pages. AddressSpace keeps a
// strong reference to the cache across fork, while a private write detaches the
// corresponding GuestPageBacking through its normal copy-on-write path.
struct FilePageCacheLimits {
    // Zero means unbounded. Eviction only drops the cache's reference; an
    // AddressSpace that still maps a page keeps the backing alive.
#if defined(__ANDROID__)
    std::size_t maximum_pages { 8192U };
#else
    std::size_t maximum_pages { 32U * 1024U };
#endif
    // The identity index is metadata-only. A mapping retains its immutable
    // generation and content identity independently after this entry is
    // evicted.
    std::size_t maximum_identity_entries { 32U * 1024U };
};

struct FilePageCacheStats {
    std::uint64_t identity_queries { };
    std::uint64_t sha_computations { };
    std::uint64_t sha_bytes { };
    std::uint64_t identity_hits { };
    std::uint64_t generation_invalidations { };
};

struct SharedFileIdentityResult {
    std::optional<ContentIdentity> content_identity;
    bool computed { };
};

// Process-wide content identity lookup shared by the file page cache,
// catalog, Mach-O parser, and host watcher. Hashing is single-flight per
// canonical path/generation and never runs while the global cache mutex is
// held. A missing revision means the caller has an independently stable file
// generation and the published identity is revision-agnostic.
[[nodiscard]] SharedFileIdentityResult shared_file_identity(
    const std::filesystem::path& path, int descriptor,
    const GuestFileGeneration& generation,
    std::optional<std::uint64_t> generation_revision = std::nullopt,
    bool force_recompute = false);
[[nodiscard]] SharedFileIdentityResult shared_file_identity(
    const std::filesystem::path& path,
    std::optional<std::uint64_t> generation_revision = std::nullopt);
// Probe without reading the file. Parsers already have a cold-path read
// and can hash those bytes directly on a miss.
[[nodiscard]] std::optional<ContentIdentity> cached_file_identity(
    const std::filesystem::path& path, const GuestFileGeneration& generation);
void seed_shared_file_identity(const std::filesystem::path& path,
    const GuestFileGeneration& generation,
    const ContentIdentity& content_identity,
    std::optional<std::uint64_t> generation_revision = std::nullopt);

// Small immutable metadata artifacts use the same owner-only shared-cache
// directory as immutable file views.  The named path is deterministic across
// emulator processes; publishing is atomic and readers accept only regular,
// read-only files.  Large guest-file bytes continue to use ImmutableFileView
// and its lease/reclamation policy.
[[nodiscard]] std::filesystem::path shared_immutable_artifact_root();
[[nodiscard]] std::filesystem::path shared_immutable_artifact_named_path(
    std::string_view name);

// Read-only, lease-backed mmap for cross-process immutable metadata.  The
// mapping keeps the artifact generation alive until every typed view releases
// it; callers must not copy the returned bytes into process-local metadata
// containers.
class ImmutableArtifactView {
public:
    [[nodiscard]] static std::shared_ptr<const ImmutableArtifactView> open(
        const std::filesystem::path& path,
        std::size_t maximum_size = 256U * 1024U * 1024U);
    ~ImmutableArtifactView();

    ImmutableArtifactView(const ImmutableArtifactView&) = delete;
    ImmutableArtifactView& operator=(const ImmutableArtifactView&) = delete;

    [[nodiscard]] std::span<const std::byte> bytes() const noexcept;

private:
    ImmutableArtifactView(int descriptor, void* mapping, std::size_t byte_size,
        std::filesystem::path lease_path) noexcept;

    int descriptor_ { -1 };
    void* mapping_ { };
    std::size_t byte_size_ { };
    std::filesystem::path lease_path_;
};

[[nodiscard]] bool publish_shared_immutable_artifact(
    const std::filesystem::path& path, std::span<const std::byte> bytes);
[[nodiscard]] std::optional<std::vector<std::byte>>
read_shared_immutable_artifact(const std::filesystem::path& path,
    std::size_t maximum_size = 256U * 1024U * 1024U);

// Interns immutable Mach-O byte snapshots by content identity, host file
// generation, and parser layout tag. The bounded LRU only drops its own
// reference: mappings and page-cache entries retain the old generation until
// their shared_ptr references are gone, so a replacement can never retarget
// an existing mapping to newer bytes.
enum class ImmutableSnapshotKind : std::uint8_t {
    RuntimeHot,
    CatalogScan,
};

[[nodiscard]] std::shared_ptr<const std::vector<std::byte>>
share_immutable_snapshot(const GuestFileGeneration& generation,
    const ContentIdentity& identity,
    std::shared_ptr<const std::vector<std::byte>> snapshot,
    std::uint64_t layout_tag = 0,
    ImmutableSnapshotKind kind = ImmutableSnapshotKind::RuntimeHot);

// Returns an already-published immutable snapshot without taking ownership
// from a caller. Runtime parsers use this before allocating a second buffer
// for another view of the same file generation.
[[nodiscard]] std::shared_ptr<const std::vector<std::byte>>
find_immutable_snapshot(const GuestFileGeneration& generation,
    const ContentIdentity& identity, std::uint64_t byte_size,
    std::uint64_t layout_tag = 0,
    ImmutableSnapshotKind kind = ImmutableSnapshotKind::RuntimeHot);

struct ImmutableSnapshotStats {
    std::uint64_t entries { };
    std::uint64_t bytes { };
    std::uint64_t runtime_hot_entries { };
    std::uint64_t runtime_hot_bytes { };
    std::uint64_t catalog_scan_entries { };
    std::uint64_t catalog_scan_bytes { };
    std::uint64_t budget_bytes { };
    std::uint64_t catalog_scan_budget_bytes { };
    std::uint64_t hits { };
    std::uint64_t evictions { };
};

[[nodiscard]] ImmutableSnapshotStats immutable_snapshot_stats();

class FilePageCache {
public:
    explicit FilePageCache(FilePageCacheLimits limits = { },
        std::shared_ptr<GuestFileGenerationRegistry> generation_registry = { });

    void trim_idle();
    bool release_idle_page(const std::shared_ptr<GuestPageBacking>& page);
    void set_generation_registry(
        std::shared_ptr<GuestFileGenerationRegistry> generation_registry);

    // Validates a file-backed range and records the immutable identity used by
    // later page faults. No per-page objects or file contents are created here.
    [[nodiscard]] std::optional<std::shared_ptr<GuestFileBacking>> open_mapping(
        const std::filesystem::path& path, std::uint64_t file_offset,
        std::uint64_t size,
        std::optional<GuestFileGeneration> expected_generation = std::nullopt,
        std::optional<ContentIdentity> expected_content_identity = std::nullopt,
        std::shared_ptr<const std::vector<std::byte>> immutable_snapshot = { },
        std::shared_ptr<const ImmutableFileView> immutable_file_view = { },
        std::shared_ptr<const GuestFileBacking> reusable_mapping = { });

    // Content-addressed loader output shares the existing bounded page LRU.
    // Consumers must map these anonymous backings copy-on-write.
    [[nodiscard]] std::shared_ptr<GuestPageBacking> intern_immutable_page(
        std::span<const std::byte> bytes);

    // Creates or reuses one page for an already validated mapping. The page
    // remains byte-lazy; GuestPageBacking::materialize reads only that page.
    [[nodiscard]] std::shared_ptr<GuestPageBacking> load_page(
        const std::shared_ptr<GuestFileBacking>& mapping,
        std::uint64_t file_offset, std::uint32_t byte_count,
        bool shared_vnode = false);

    // Pin an already materialized private cache entry without waiting for
    // the cache or a page-in. A miss never allocates or reads file data.
    [[nodiscard]] std::shared_ptr<GuestPageBacking> try_resident_private_page(
        const GuestFileBacking& mapping, std::uint64_t file_offset, std::uint32_t byte_count);

    // Probe a cold range without allocating placeholder pages on a guest lane.
    [[nodiscard]] bool needs_file_read(
        const std::shared_ptr<GuestFileBacking>& mapping,
        std::uint64_t file_offset, std::uint32_t byte_count, bool shared_vnode);

    [[nodiscard]] std::optional<std::vector<std::shared_ptr<GuestPageBacking>>>
    load_pages(const std::filesystem::path& path, std::uint64_t file_offset,
        std::uint32_t size);

    // For read-side admission while the shared writer is busy elsewhere.
    [[nodiscard]] bool pending_writeback(int descriptor) const;
    [[nodiscard]] std::shared_ptr<const GuestFileIoState> retain_file_object(int descriptor);
    // Host descriptor writes bypass GuestPageBacking. Reflect their completed
    // byte range into every live MAP_SHARED page for the same file object.
    [[nodiscard]] std::size_t reflect_descriptor_write(int file_descriptor,
        std::uint64_t file_offset, std::span<const std::byte> bytes);
    [[nodiscard]] std::shared_ptr<SharedFileWriteback> capture_shared_vnode(int descriptor);
    [[nodiscard]] bool flush_shared_vnode(int file_descriptor,
        std::uint64_t begin = 0, std::uint64_t end = UINT64_MAX, bool synchronous = false);
    void reflect_shared_vnode_truncate(int file_descriptor, std::uint64_t size);

    // At the serialized VM boundary, invalidate detached reads and discard
    // resident bytes beyond the new EOF before the vnode can grow again.
    void reflect_truncate(const GuestFileGeneration& generation);

    [[nodiscard]] std::size_t page_count() const;
    [[nodiscard]] FilePageCacheStats stats() const;

private:
    friend class AddressSpace;
    friend class FileMappingPreparation;
    friend class PreparedFilePages;
    // Full aligned private pages only. A failed eligibility check leaves
    // the output untouched for the ordinary lazy and zero-tail paths.
    bool load_immutable_pages(const std::shared_ptr<GuestFileBacking>& mapping,
        std::uint64_t file_offset, std::span<std::shared_ptr<GuestPageBacking>> pages);
    [[nodiscard]] std::vector<std::shared_ptr<GuestPageBacking>>
        shared_vnode_pages(int file_descriptor, std::uint64_t first_offset);
    static void resize_shared_page_locked(GuestPageBacking& page,
        std::uint64_t size, int growth_descriptor = -1);
    void publish_pages(PreparedFilePages& prepared, bool shared_vnode);
    [[nodiscard]] std::shared_ptr<FileMappingPreparation> prepare_mapping(
        const std::filesystem::path& path, std::uint64_t file_offset,
        std::uint64_t size, std::optional<GuestFileGeneration> expected_generation,
        std::optional<ContentIdentity> expected_content_identity,
        std::shared_ptr<const std::vector<std::byte>> immutable_snapshot,
        std::shared_ptr<const ImmutableFileView> immutable_file_view,
        std::shared_ptr<const GuestFileBacking> reusable_mapping,
        int source_descriptor = -1, bool defer_completion = false,
        std::uint64_t eof_alignment = guest_memory_page_size,
        FileMappingPreparation::Extent extent = FileMappingPreparation::Extent::Fixed,
        FileMappingPreparation::Identity identity = FileMappingPreparation::Identity::Content);

    struct Identity {
        GuestFileGeneration generation;
        std::uint64_t generation_revision { };
        ContentIdentity content_identity;
        std::list<std::string>::iterator lru_position;
    };

    struct Key {
        // Probes borrow the mapping path. Published keys borrow the stable
        // owning string in pages_by_path_ until their index entry is erased.
        std::string_view path;
        GuestFileGeneration generation;
        std::uint64_t generation_revision { };
        ContentIdentity content_identity;
        std::uint64_t file_offset { };
        std::uint32_t byte_count { };
        bool immutable_snapshot { };
        bool shared_vnode { };
        bool derived_immutable { };
        bool immutable_data_only { };

        friend bool operator==(const Key&, const Key&) = default;
    };

    // Indices survive both vector growth and probe-chain relocation. Keep
    // probes compact and the two recency lists in the records themselves.
    using PageId = std::uint32_t;
    static constexpr PageId no_page = UINT32_MAX;
    struct PageBucket {
        std::uint32_t hash {};
        PageId id = no_page;
    };
    struct PageRecord {
        Key key;
        std::shared_ptr<GuestPageBacking> page;
        std::weak_ptr<GuestPageBacking> backing;
        std::uint32_t hash;
        PageId path_index;
        PageId older = no_page;
        PageId newer = no_page;
    };
    struct PageList {
        PageId first = no_page;
        PageId last = no_page;
        std::size_t size {};
    };
    [[nodiscard]] static std::uint32_t page_hash(const Key& key) noexcept;
    [[nodiscard]] PageId page_id_locked(const Key& key) const noexcept;
    void index_page_locked(PageBucket bucket) noexcept;
    void erase_slot_locked(PageId id) noexcept;
    void unlink_page_locked(PageList& list, PageId id) noexcept;
    void append_page_locked(PageList& list, PageId id) noexcept;

    struct MutablePageKey {
        std::uint64_t device { };
        std::uint64_t inode { };
        std::uint64_t file_offset { };

        friend constexpr auto operator<=>(
            const MutablePageKey&, const MutablePageKey&) = default;
    };

    [[nodiscard]] static Key file_page_key(const GuestFileBacking& mapping,
        std::uint64_t file_offset, std::uint32_t byte_count, bool shared_vnode);
    void insert_page_locked(Key key, const std::shared_ptr<GuestPageBacking>& page);
    void maintain_pages_locked();
    void erase_path_locked(const std::string& path);
    void touch_identity_locked(
        std::map<std::string, Identity>::iterator iterator);
    void store_identity_locked(const std::string& path, Identity identity);
    void erase_identity_locked(
        std::map<std::string, Identity>::iterator iterator);
    void evict_identity_locked();
    void evict_locked(std::size_t limit);
    [[nodiscard]] std::shared_ptr<GuestPageBacking> find_page_locked(
        const Key& key);
    void prune_mutable_pages_locked();
    void maintain_file_objects_locked();

    mutable std::shared_mutex mutex_;
    FilePageCacheLimits limits_;
    std::shared_ptr<GuestFileGenerationRegistry> generation_registry_;
    std::map<std::string, Identity> identities_;
    std::list<std::string> identity_lru_;
    void erase_indexed_page_locked(PageId id);
    struct PathHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view path) const noexcept
        {
            return std::hash<std::string_view> {}(path);
        }
    };
    std::unordered_map<std::string, std::vector<PageId>,
        PathHash, std::equal_to<>> pages_by_path_;
    std::vector<PageBucket> page_index_ { 16U };
    std::vector<PageRecord> pages_;
    PageId free_page_ = no_page;
    PageList lru_;
    // Eviction drops only our strong reference. A live mapping can still
    // supply the original physical page for this exact generation.
    PageList evicted_;
    std::multimap<MutablePageKey, std::weak_ptr<GuestPageBacking>>
        mutable_pages_;
    std::size_t mutable_page_insertions_since_prune_ { };
    std::size_t mutable_page_prune_interval_ { 1024U };
    std::map<std::pair<std::uint64_t, std::uint64_t>,
        std::weak_ptr<const GuestFileIoState>> file_objects_;
    // Unlike file_objects_, these descriptors were opened for pager I/O
    // (never an arbitrary O_APPEND or write-only guest descriptor).
    std::map<std::pair<std::uint64_t, std::uint64_t>,
        std::weak_ptr<GuestFileIoState>> data_pagers_;
    std::size_t file_object_insertions_since_prune_ { };
    FilePageCacheStats stats_;
};

} // namespace ilemu
