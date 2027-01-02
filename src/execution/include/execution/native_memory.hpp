/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "execution/memory.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

namespace ilemu::execution {

constexpr std::size_t native_page_size = 4096;
// Leave room for long-lived compositors as applications come and go.
// This is a per-VM ceiling. Storage is allocated one arena at a time.
constexpr std::size_t native_canonical_arena_count = 64;
constexpr std::size_t native_max_canonical_range = 32;

// Process-wide, sampled only at idle/shutdown. Warm pool entries and
// unpublished layout candidates do not count as active guest runners.
struct NativeMemoryCensus {
    std::atomic_size_t active_runners {}, peak_active_runners {};
    std::atomic_size_t live_hibernated {}, hibernated_runners {}, reattached_runners {}, hibernate_reattach_collisions {};
    std::atomic_size_t mirror_owned_baseline_pages {}, fault_repair_entries {};
};
inline NativeMemoryCensus native_memory_census;

enum class NativeAccess { Read = 1, Write = 2, Execute = 4 };
using NativePageBytes = std::array<std::byte, native_page_size>;

struct NativeFastTrapSite {
    std::uint32_t address;
    std::uint8_t kind, svc_offset, tail_offset, reserved;

    bool operator==(const NativeFastTrapSite&) const = default;
};

// Discovery and mirror installation must agree on the entire stub, including
// the instructions reached after a fallback. Zero skips the cerror sequence.
struct NativeFastTrapSignature {
    std::string_view symbol;
    std::uint8_t svc_offset, tail_offset;
    std::array<std::uint32_t, 12> words;

    bool matches(std::span<const std::byte> bytes) const
    {
        for (std::size_t i = 0; i < words.size(); ++i) {
            if (!words[i])
                continue;
            if (bytes.size() < (i + 1) * sizeof(std::uint32_t) ||
                std::memcmp(bytes.data() + i * sizeof(std::uint32_t), &words[i], sizeof(std::uint32_t)))
                return false;
        }
        return true;
    }
};

// Indexed by IlemuA32TrampKind.
inline constexpr NativeFastTrapSignature native_fast_trap_signatures[] {
    { "_mach_absolute_time", 4, 0, { 0xe3e0c002, 0xef000080, 0xe12fff1e } },
    { "___gettimeofday", 8, 0x24, { 0xe1a03000, 0xe3a0c074, 0xef000080, 0x3a000004,
        0, 0, 0, 0, 0, 0xe8830003, 0xe3a00000, 0xe12fff1e } },
    { "___kdebug_trace", 0x10, 0x1c, { 0xe1a0c00d, 0xe92d0030, 0xe89c0030,
        0xe3a0c0b4, 0xef000080, 0xe8bd0030, 0x3a000004 } },
    { "___kdebug_trace", 0x10, 0x1c, { 0xe1a0c00d, 0xe92d0030, 0xe59c4000,
        0xe3a0c0b4, 0xef000080, 0xe8bd0030, 0x3a000004 } },
    { "___gettid", 8, 0x10, { 0xe3a0cc01, 0xe38cc01e, 0xef000080, 0x3a000004 } },
    { "_getuid", 4, 0, { 0xe3a0c018, 0xef000080, 0x3a000004, 0, 0, 0, 0, 0, 0xe12fff1e } },
    { "_geteuid", 4, 0, { 0xe3a0c019, 0xef000080, 0x3a000004, 0, 0, 0, 0, 0, 0xe12fff1e } },
    { "_getgid", 4, 0, { 0xe3a0c02f, 0xef000080, 0x3a000004, 0, 0, 0, 0, 0, 0xe12fff1e } },
    { "_getegid", 4, 0, { 0xe3a0c02b, 0xef000080, 0x3a000004, 0, 0, 0, 0, 0, 0xe12fff1e } },
    { "_issetugid", 8, 0, { 0xe3a0cc01, 0xe38cc047, 0xef000080, 0x3a000004,
        0, 0, 0, 0, 0, 0xe12fff1e } },
    { "_mach_absolute_time", 4, 0, { 0xe3e0c002, 0xef000080, 0xe12fff1e } },
};

// iOS 10 passes tv/tz in r0/r1 and clears the optional mach-time pointer.
// A zero tail selects copyout instead of the legacy register-return STM.
inline constexpr NativeFastTrapSignature native_timeofday_copyout {
    "___gettimeofday", 8, 0, { 0xe3a02000, 0xe3a0c074, 0xef000080, 0x3a000004,
        0xe59fc004, 0xe79fc00c, 0xea000000, 0, 0xe12fff1c, 0xe12fff1e }
};

inline const NativeFastTrapSignature* match_native_fast_trap(
    std::uint8_t kind, std::span<const std::byte> bytes)
{
    const auto& signature = native_fast_trap_signatures[kind];
    if (signature.matches(bytes))
        return &signature;
    if (signature.symbol == native_timeofday_copyout.symbol &&
        native_timeofday_copyout.matches(bytes))
        return &native_timeofday_copyout;
    return nullptr;
}

struct NativePageState {
    unsigned permissions = 0;
    // Multiple addresses with the same nonzero identity share writes.
    std::uint64_t shared_storage = 0;
    std::uint64_t storage = 0;
    std::uint64_t write_generation = 0;
    // Physical generation includes writes through aliases and file descriptors.
    std::uint64_t shared_write_generation = 0;
    // A sparse refresh can check external writes without revisiting the
    // mapping after its local change journal has been drained.
    std::shared_ptr<const std::atomic<std::uint64_t>> external_write_token {};
    std::uint64_t external_write_generation = 0;
    bool private_write_safe = false;
    // The canonical page may be copied into a read-only shadow during a
    // native lease. Shared writers and mutable file aliases are excluded.
    bool private_read_safe = false;
};

struct NativePage : NativePageState {
    NativePageBytes bytes { };
    // Optional pin to the identical, permanently read-only image. A runner
    // may retain this instead of keeping another page-sized allocation.
    std::shared_ptr<const std::byte> immutable_image;
};

struct NativePageResult {
    std::optional<NativePage> page { };
    std::optional<MemoryFault> fault { };
    const char* incompatibility = nullptr;
};

struct NativeHostLoad {
    std::uint32_t base;
    std::uint64_t end;
};

namespace native_a32 { class RunnerSession; }

class NativeMemoryLease;

class NativeMemorySession {
public:
    struct Pool {
        virtual ~Pool() = default;
        virtual void recycle(std::unique_ptr<NativeMemorySession>) = 0;
        virtual void trim_idle() = 0;
    };
    std::weak_ptr<Pool> pool;
    // Hibernation fence. With async retirement, retain through waitpid and
    // the final physical mapping pin, without extending the VM lifetime.
    std::shared_ptr<void> retirement_fence;
    bool reused = false;

    static constexpr std::size_t change_capacity = 256;
    virtual native_a32::RunnerSession* a32_session() noexcept { return nullptr; }
    virtual ~NativeMemorySession() = default;
    virtual void trim_idle() {}
    // Only a stopped helper with all guest writes published can be taken
    // away from a live address space and reset for another task.
    virtual bool can_recycle() const noexcept { return false; }
    enum class TrimBlock { None, Busy, DirtyPublication, ExclusiveTracking, RunnerFloor };
    struct IdleTrim {
        std::size_t bytes {};
        bool detach {};
        TrimBlock blocked {};
    };
    virtual IdleTrim trim_for_idle(NativeMemoryLease&, bool /*may_hibernate*/)
    {
        trim_idle();
        return {};
    }
    virtual void attached() noexcept {}
    virtual void detached() noexcept {}
    virtual std::span<const NativeHostLoad> host_image_loads() const noexcept { return {}; }
    [[nodiscard]] virtual bool supports_anywhere_probe() const noexcept { return false; }
    // Check only a proposed ordinary anywhere allocation. No guest bytes or
    // host mappings are retained by a successful availability check.
    virtual bool permits_anywhere_range(std::uint32_t, std::uint32_t) { return true; }
    [[nodiscard]] virtual bool supports_anywhere_search() const noexcept { return false; }
    virtual std::optional<std::uint32_t>
    find_anywhere_range(std::uint32_t, std::uint32_t, std::uint32_t) { return {}; }
    // Exec can retain the owned host process after revoking its old mappings.
    virtual bool reset_for_exec() noexcept { return false; }

    // VmMap coalesces adjacent mappings. Keep a bounded history of original
    // allocation boundaries, invalidating a whole hint on any overlap.
    virtual void anonymous_allocation(std::uint32_t, std::uint64_t) noexcept {}
    // Return true if the session has queued its own validation of the
    // entire interval and does not need per-page mirror notifications.
    virtual bool mapping_changed(std::uint32_t, std::uint64_t) noexcept { return false; }

    // Notify only while the address space owns the memory gate. Bound the
    // change list so notification after a guest write cannot fail allocation.
    virtual bool has_canonical_page(std::uint32_t) const noexcept { return false; }
    virtual void record_changed_page(std::uint32_t base) noexcept
    {
        if (full_refresh_ || has_canonical_page(base) || (changed_count_ != 0 &&
                changed_pages_[changed_count_ - 1] == base))
            return;
        if (changed_count_ == changed_pages_.size()) {
            invalidate_mirrors();
            return;
        }
        changed_pages_[changed_count_++] = base;
    }

    virtual void invalidate_mirrors() noexcept
    {
        changed_count_ = 0;
        full_refresh_ = true;
    }

    void validate_mirrors() noexcept
    {
        changed_count_ = 0;
        full_refresh_ = false;
    }

    void acknowledge_page(std::uint32_t base) noexcept
    {
        for (std::size_t index = 0; index < changed_count_;) {
            if (changed_pages_[index] == base)
                changed_pages_[index] = changed_pages_[--changed_count_];
            else
                ++index;
        }
    }

    [[nodiscard]] std::span<const std::uint32_t> changed_pages() const noexcept
    {
        return { changed_pages_.data(), changed_count_ };
    }

    [[nodiscard]] bool needs_full_refresh() const noexcept { return full_refresh_; }

    // The PID belongs to this session's owned runner, when one exists.
    [[nodiscard]] virtual std::optional<std::uint32_t> host_process_id() const noexcept
    {
        return {};
    }

private:
    // Cover one MiB of consecutive 4 KiB pages without scanning the
    // entire mirror set when a temporary mapping is released.
    std::array<std::uint32_t, change_capacity> changed_pages_ {};
    std::size_t changed_count_ = 0;
    bool full_refresh_ = true;
};

// A single-use snapshot of a hibernated VM. The dispatch keeps its VM
// alive, but holds no memory lease during helper launch or layout probes.
class NativeWakePlan {
public:
    virtual ~NativeWakePlan() = default;
    virtual std::optional<std::uint32_t> image_probe_address() const noexcept = 0;
    virtual std::optional<std::uint32_t> overlap(NativeMemorySession&) = 0;
    virtual bool attach(std::unique_ptr<NativeMemorySession>&) = 0;
};

// A runner holds a lease until it has stopped and published its writes.
// Guest mappings remain stable and copyout cannot race that publication.
class NativeMemoryLease {
public:
    using CanonicalObserverStamp = std::array<std::uint64_t, 2>;

    struct CanonicalPage {
        std::shared_ptr<void> pin;
        std::uint64_t storage;
        int descriptor;
        std::uint32_t offset;
        std::uint32_t base;
        bool permitted = false;
        // Zero for anonymous mappings. A detached file page must recheck the
        // file interval if the address space has since applied VM_PROT_COPY.
        std::uint64_t file_copy_revision = 0;
    };

    virtual ~NativeMemoryLease() = default;
    virtual std::span<const NativeFastTrapSite> fast_trap_sites() const noexcept { return {}; }
    // Release only metadata ownership. The native admission and VM pins
    // survive until the reply journal has been consumed under metadata.
    virtual void begin_carrier(void (*)(void*) noexcept, void*) {}
    virtual void end_carrier() {}
    virtual bool has_running_peer() const noexcept { return false; }
    virtual std::unique_ptr<NativeMemorySession>& session() noexcept = 0;
    virtual std::unique_ptr<NativeWakePlan> begin_wake() { return {}; }
    virtual void reset_session() noexcept { session().reset(); }
    virtual bool hibernated() const noexcept { return false; }
    virtual void attach_session(std::unique_ptr<NativeMemorySession> candidate) noexcept
    {
        session() = std::move(candidate);
        session()->attached();
    }
    // Preflight the executable image's fixed address without faulting it in.
    virtual std::optional<std::uint32_t> image_probe_address() const noexcept
    {
        return {};
    }
    // A fresh task may replace an unpublished worker only at a validated
    // main-image page. An exec with a previously published worker cannot.
    virtual bool allows_initial_image_retry() const noexcept { return false; }
    virtual std::optional<std::uint32_t> host_image_overlap(
        std::span<const NativeHostLoad>) const { return {}; }
    // A pristine wake candidate has no guest mappings yet. Implementations
    // can additionally check reservations outside the reported image.
    virtual std::optional<std::uint32_t> wake_layout_overlap(NativeMemorySession& candidate) const
    {
        return host_image_overlap(candidate.host_image_loads());
    }
    // An executed access can install a VM translation, materialize file bytes,
    // and charge the task. A result may instead identify a fault or a native
    // mapping incompatibility.
    virtual NativePageResult snapshot_page(
        std::uint32_t address, NativeAccess access) = 0;
    // Refresh a cached mapping without preparing a speculative access.
    // Empty tells the runner to discard the mapping.
    // The descriptor is pinned by descriptor_pin or by the transformed bytes.
    struct ImmutableExtent {
        std::shared_ptr<const std::byte> bytes;
        int descriptor;
        std::uint32_t base, size, permissions, offset_pages;
        std::shared_ptr<const int> descriptor_pin {};
    };
    virtual bool match_preserved_immutable(std::uint32_t base, std::uint32_t size,
        std::uint8_t permissions, const std::byte* bytes) = 0;
    virtual std::optional<ImmutableExtent> immutable_extent(
        std::uint32_t, NativeAccess, std::uint32_t) { return {}; }

    virtual std::optional<NativePage> refresh_page(std::uint32_t base) = 0;
    virtual std::optional<NativePageState> refresh_page_state(std::uint32_t base)
    {
        return refresh_page(base);
    }
    // Offer a clean neighbor from resident storage. A lease may install a
    // read or RX translation, but must never page in a file or charge a guest fault.
    virtual std::optional<NativePage> read_ahead_page(
        std::uint32_t, std::uint32_t, unsigned, bool) { return {}; }
    // Migrate a proven private data page to canonical physical storage.
    // The runner retains its own pin through UNMAP or reap.
    virtual std::optional<CanonicalPage> offer_unobserved_canonical_page(std::uint32_t)
    {
        return {};
    }
    // The first page faulted on a store. Prefault eligible zero-fill neighbors
    // under the same lease and return an independent RW/NX pin for each page.
    virtual std::size_t offer_anonymous_range(std::uint32_t, std::span<CanonicalPage>) { return 0; }
    // Opt in when an equal stamp certifies previously validated aliases.
    // An unknown stamp requires exact validation under the current lease.
    virtual std::optional<CanonicalObserverStamp> canonical_observer_stamp() const noexcept
    {
        return {};
    }
    // Check every retained unguarded alias before RUN under the same lease.
    // A false result requires dropping the alias and refreshing canonical
    // bytes into the ordinary mirror before allowing guest execution.
    virtual void validate_unobserved_canonical_pages(std::span<CanonicalPage> pages) const
    {
        for (auto& page : pages)
            page.permitted = false;
    }
    // Under the exclusive lease, return the exact addresses invalidated since
    // the previous scan. A missing journal requires a complete validation.
    virtual std::optional<std::span<const std::uint32_t>> canonical_changes(
        std::optional<CanonicalObserverStamp>) { return {}; }
    virtual void reclaim_canonical_storage() {}
    virtual bool is_page_current(std::uint32_t, const NativePageState&) const
    {
        return false;
    }
    // Opt in to sparse local invalidation via the session. Descriptor writes
    // can change private file-backed bytes before COW without a local change.
    virtual std::optional<std::uint64_t> descriptor_write_generation() const noexcept
    {
        return {};
    }
    // An unchanged sample certifies that no external write token advanced.
    // Pages without a token still need individual validation on every entry.
    virtual std::optional<std::uint64_t> tracked_write_generation() const noexcept
    {
        return {};
    }
    struct RefreshStamps {
        std::optional<CanonicalObserverStamp> canonical;
        std::optional<std::uint64_t> descriptor, tracked;
    };
    virtual RefreshStamps refresh_stamps() const noexcept
    {
        return { canonical_observer_stamp(), descriptor_write_generation(), tracked_write_generation() };
    }
    // When available, report one NativePage::storage identity per token
    // publication in (from, to]. An incomplete history requires a full scan.
    virtual bool tracked_writes(std::uint64_t, std::uint64_t,
        std::span<std::uint64_t>) const noexcept { return false; }
    // A private_write_safe mirror needs no merge baseline. Revalidate
    // exclusivity before accepting a full-page replacement.
    virtual bool commit_private_page(std::uint32_t, const NativePageBytes&) { return false; }
    // Apply bytes changed by a child write, using the snapshot as its baseline.
    // Call this only for a page the child actually dirtied.
    virtual bool commit_dirty_page(std::uint32_t base,
        const NativePageBytes& original, const NativePageBytes& incoming,
        std::optional<std::uint64_t> expected_shared_write_generation = {},
        std::optional<std::uint64_t>* incoming_generation = nullptr) = 0;
    // Publish the bytes of one shared physical page, recording the writes of
    // each distinct, sorted guest VA that actually hit its write guard.
    virtual bool commit_dirty_aliases(std::span<const std::uint32_t> writers,
        const NativePageBytes& original, const NativePageBytes& incoming)
    {
        return writers.size() == 1 && commit_dirty_page(writers.front(), original, incoming);
    }
};

// Serializes a software step with native alias access without retaining or
// accessing the native process session.
class NativeSoftwareAssistLease {
public:
    virtual ~NativeSoftwareAssistLease() = default;
};

class NativeMemory {
public:
    using LeaseCallback = void (*)(void*, NativeMemoryLease&);
    virtual void with_native_memory(void* context, LeaseCallback callback)
    {
        if (auto lease = acquire_native_memory())
            callback(context, *lease);
    }
    virtual ~NativeMemory() = default;
    virtual std::unique_ptr<NativeMemoryLease> acquire_native_memory() = 0;
    virtual std::unique_ptr<NativeSoftwareAssistLease> acquire_native_software_assist()
    {
        return {};
    }
};

}
