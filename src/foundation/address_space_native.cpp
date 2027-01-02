/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "execution/native_memory.hpp"
#include "execution/native_dispatch.hpp"
#include "foundation/address_space.hpp"
#include "foundation/file_page_transform.hpp"
#include "foundation/host_resource_controller.hpp"
#include "foundation/native_host_load_guard.hpp"
#include "foundation/native_canonical_storage.hpp"
#include "foundation/native_cold_pages.hpp"
#include "jit_backend_capabilities.hpp"
#include "native_file_visibility.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <new>
#include <shared_mutex>
#include <stdexcept>
#include <sstream>
#include <string>
#include <utility>

#if defined(__ANDROID__)
#include <android/log.h>
#include <pthread.h>
#include <system_error>
#endif

namespace ilemu {
namespace {
// Guest teardown can free every page before process shutdown. Keep the most
// recent post-trim sample alongside the live gauges for cold-page planning.
struct NativeCensusSummary {
    std::atomic_size_t owned {}, slots {}, borrowed {}, mirrors {};

    std::atomic_size_t protection {}, file {}, shared {}, observed {}, leased {}, pinned {};
    std::atomic_size_t incompressible {}, changed {}, cold_slots_released {};
    std::array<std::atomic_size_t, 10> statuses {};
    std::atomic<std::int64_t> next_log {};
    std::atomic_bool logged_compression {};

    bool sample(const NativeTrimOutcome& outcome) noexcept
    {
        constexpr auto order = std::memory_order_relaxed;
        owned.store(GuestPageBacking::owned_backing_pages.load(order), order);
        slots.store(GuestPageBacking::canonical_slot_pages.load(order), order);
        borrowed.store(GuestPageBacking::borrowed_backing_pages.load(order), order);
        mirrors.store(execution::native_memory_census.mirror_owned_baseline_pages.load(order), order);
        const auto& excluded = outcome.exclusion_reason;
        protection.fetch_add(excluded.protection, order);
        file.fetch_add(excluded.file, order);
        shared.fetch_add(excluded.shared, order);
        observed.fetch_add(excluded.observed, order);
        leased.fetch_add(excluded.leased, order);
        pinned.fetch_add(excluded.pinned, order);
        incompressible.fetch_add(excluded.incompressible, order);
        changed.fetch_add(excluded.changed, order);
        cold_slots_released.fetch_add(outcome.slots_released, order);
        statuses[static_cast<unsigned>(outcome.status)].fetch_add(1, order);
        const auto now = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        auto next = next_log.load(order);
        return (outcome.compressed_bytes_saved && !logged_compression.exchange(true, order)) ||
            (now >= next && next_log.compare_exchange_strong(next, now + 5, order));
    }

    void log() const noexcept
    {
        try {
            const auto line = native_memory_census_summary();
#if defined(__ANDROID__)
            __android_log_print(ANDROID_LOG_INFO, "ilemu-mem", "%s", line.c_str());
#else
            std::fprintf(stderr, "%s\n", line.c_str());
#endif
        } catch (...) {
            // Diagnostics must remain optional under memory pressure.
        }
    }

    ~NativeCensusSummary() { log(); }
};

NativeCensusSummary& native_census_summary()
{
    static NativeCensusSummary summary;
    return summary;
}

// The runner reaper drops this object after waitpid and its final slot
// pins. Weak arena references do not delay VM or memfd destruction.
struct NativeRetirementFence {
    std::array<std::weak_ptr<NativeCanonicalArena>, execution::native_canonical_arena_count> arenas;
    ~NativeRetirementFence()
    {
        for (const auto& weak : arenas)
            if (auto arena = weak.lock())
                arena->reclaim(1);
    }
};

// A pthread rwlock must be released on its acquiring thread. The first
// and last lane can differ, so reserve all stripes as one mask transaction.
struct NativeStripes {
    std::mutex mutex;
    std::condition_variable changed;
    std::array<unsigned, 64> readers {};
    std::uint64_t writers {}, occupied {};
    void acquire(std::uint64_t reads, std::uint64_t writes)
    {
        if (!(reads | writes))
            return;
        std::unique_lock lock(mutex);
        changed.wait(lock, [&] { return !(writers & (reads | writes)) && !(occupied & writes); });
        writers |= writes;
        occupied |= reads;
        for (; reads; reads &= reads - 1)
            ++readers[static_cast<std::size_t>(std::countr_zero(reads))];
    }
    void release(std::uint64_t reads, std::uint64_t writes)
    {
        if (!(reads | writes))
            return;
        std::lock_guard lock(mutex);
        writers &= ~writes;
        for (; reads; reads &= reads - 1)
            if (!--readers[static_cast<std::size_t>(std::countr_zero(reads))])
                occupied &= ~(reads & -reads);
        changed.notify_all();
    }
} native_execution_admission;

class SoftwareAssistLease final : public execution::NativeSoftwareAssistLease {
public:
    explicit SoftwareAssistLease(AddressSpace& memory)
        : access_(memory), reads_(memory.native_shared_read_mask()), writes_(memory.native_shared_write_mask())
    {
        native_execution_admission.acquire(reads_, writes_);
    }
    ~SoftwareAssistLease() override { native_execution_admission.release(reads_, writes_); }
private:
    AddressSpace::ExclusiveAccess access_;
    std::uint64_t reads_, writes_;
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

std::string native_memory_census_summary()
{
    constexpr auto order = std::memory_order_relaxed;
    const auto& summary = native_census_summary();
    const auto& runners = execution::native_memory_census;
    const auto& cold = NativeColdPageStore::census;
    const auto zero = cold.zero.load(order), word = cold.words.load(order), lz4 = cold.lz4.load(order);
    std::ostringstream out;
    out << "native-a32 memory census"
        << " attached_runners=" << runners.active_runners.load(order)
        << " hibernated_runners=" << runners.live_hibernated.load(order)
        << " detachments=" << runners.hibernated_runners.load(order)
        << " reattached_runners=" << runners.reattached_runners.load(order)
        << " hibernate_reattach_collisions=" << runners.hibernate_reattach_collisions.load(order)
        << " peak_active_runners=" << runners.peak_active_runners.load(order)
        << " fault_repair_entries=" << runners.fault_repair_entries.load(order)
        << " owned_backing_pages=" << GuestPageBacking::owned_backing_pages.load(order)
        << " canonical_slot_pages=" << GuestPageBacking::canonical_slot_pages.load(order)
        << " borrowed_backing_pages=" << GuestPageBacking::borrowed_backing_pages.load(order)
        << " mirror_owned_baseline_pages=" << runners.mirror_owned_baseline_pages.load(order)
        << " cold_zero_pages=" << zero << " cold_word_pages=" << word << " cold_lz4_pages=" << lz4
        << " cold_uncompressed_bytes=" << (zero + word + lz4) * guest_memory_page_size
        << " cold_compressed_bytes=" << cold.payload.load(order)
        << " cold_slab_bytes=" << cold.slabs.load(order) * NativeColdPageStore::slab_bytes
        << " cold_slots_released=" << summary.cold_slots_released.load(order)
        << " canonical_slots_released=" << NativeCanonicalArena::released_slots.load(order)
        << " canonical_punched_bytes=" << NativeCanonicalArena::punched_bytes.load(order)
        << " incompressible_skipped=" << summary.incompressible.load(order)
        << " excluded_protection=" << summary.protection.load(order)
        << " excluded_file=" << summary.file.load(order)
        << " excluded_shared=" << summary.shared.load(order)
        << " excluded_observed=" << summary.observed.load(order)
        << " excluded_leased=" << summary.leased.load(order)
        << " excluded_pinned=" << summary.pinned.load(order)
        << " excluded_changed=" << summary.changed.load(order)
        << " last_trim_owned=" << summary.owned.load(order)
        << " last_trim_canonical=" << summary.slots.load(order)
        << " last_trim_borrowed=" << summary.borrowed.load(order)
        << " last_trim_baselines=" << summary.mirrors.load(order);
    constexpr std::array names { "detached", "mirrors", "compressed", "busy", "cooldown",
        "protected", "exclusive", "dirty_failed", "floor", "already_detached" };
    for (std::size_t i = 0; i < names.size(); ++i)
        out << " trim_" << names[i] << '=' << summary.statuses[i].load(order);
    return out.str();
}

void AddressSpace::set_runner_state_locked(NativeRunnerState state) noexcept
{
    const auto previous = native_runner_state_atomic();
    if (state == previous)
        return;
    ++native_residency_epoch_;
    auto& live = execution::native_memory_census.live_hibernated;
    if (previous == NativeRunnerState::Hibernated)
        live.fetch_sub(1, std::memory_order_relaxed);
    if (state == NativeRunnerState::Hibernated)
        live.fetch_add(1, std::memory_order_relaxed);
    native_runner_state_.store(state, std::memory_order_release);
}

void AddressSpace::attach_native_session_locked(
    std::unique_ptr<execution::NativeMemorySession> candidate) noexcept
{
    native_memory_session_ = std::move(candidate);
    native_memory_session_->attached();
    native_census_summary();
    if (native_runner_state_atomic() == NativeRunnerState::Waking) {
        native_hibernate_after_ = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        execution::native_memory_census.reattached_runners.fetch_add(1, std::memory_order_relaxed);
    }
    set_runner_state_locked(NativeRunnerState::Attached);
}

class AddressSpace::WakePlan final : public execution::NativeWakePlan {
public:
    explicit WakePlan(AddressSpace& memory)
        : memory_(memory), layout_(memory.vm_map_), image_(memory.native_image_probe_address_),
          image_epoch_(memory.native_image_epoch_), generation_(memory.native_layout_generation_),
          ticket_(memory.native_residency_epoch_ + 1) {}

    ~WakePlan() override
    {
        if (attached_)
            return;
        auto lock = memory_.write_lock();
        if (current())
            memory_.set_runner_state_locked(NativeRunnerState::Hibernated);
    }

    std::optional<std::uint32_t> image_probe_address() const noexcept override { return image_; }

    std::optional<std::uint32_t> overlap(execution::NativeMemorySession& candidate) override
    {
        verified_ = nullptr;
        loads_.clear();
        if (candidate.reused)
            throw std::logic_error("wake requires a pristine helper");
        if (auto conflict = probe(candidate))
            return conflict;
        verified_ = &candidate;
        return {};
    }

    bool attach(std::unique_ptr<execution::NativeMemorySession>& candidate) override
    {
        auto lock = memory_.write_lock();
        // The generation also certifies the ranges probed on procfs-denied
        // devices. Never repeat a procfs read or send a probe under this gate.
        if (!current() || !candidate || candidate.get() != verified_ || candidate->reused ||
            memory_.native_active_lanes_ || memory_.native_memory_session_ ||
            memory_.native_image_epoch_ != image_epoch_ || memory_.native_image_probe_address_ != image_ ||
            memory_.native_layout_generation_ != generation_ ||
            native_load_conflict(memory_.vm_map_, candidate->host_image_loads()) ||
            native_load_conflict(memory_.vm_map_, loads_))
            return false;
        memory_.attach_native_session_locked(std::move(candidate));
        attached_ = true;
        return true;
    }

private:
    bool current() const noexcept
    {
        return memory_.native_runner_state_atomic() == NativeRunnerState::Waking &&
            memory_.native_residency_epoch_ == ticket_;
    }

    std::optional<std::uint32_t> probe(
        execution::NativeMemorySession& candidate)
    {
        if (const auto hit = native_load_conflict(layout_, candidate.host_image_loads()))
            return hit;
#if defined(__linux__)
        // The protocol reports PT_LOAD, exchange, staging and trampolines.
        // Also cover the loader, runtime libraries, stacks and guard VMAs.
        // Only pristine helpers are eligible for this check.
        const auto pid = candidate.host_process_id();
        if (!pid)
            throw std::runtime_error("native-a32 wake has no live helper");
        std::ifstream maps("/proc/" + std::to_string(*pid) + "/maps");
        std::string line;
        bool found = false;
        while (std::getline(maps, line)) {
            const auto* end = line.data() + line.size();
            std::uint64_t first, after;
            const auto lo = std::from_chars(line.data(), end, first, 16);
            if (lo.ec != std::errc {} || lo.ptr == end || *lo.ptr != '-')
                break;
            const auto hi = std::from_chars(lo.ptr + 1, end, after, 16);
            if (hi.ec != std::errc {} || first >= after)
                break;
            found = true;
            if (first <= UINT32_MAX) {
                const execution::NativeHostLoad load { static_cast<std::uint32_t>(first), after };
                loads_.push_back(load);
                if (const auto hit = native_load_conflict(layout_, { &load, 1 }))
                    return hit;
            }
        }
        if (found && maps.eof() && !maps.bad())
            return {};

        // Some Android builds restrict procfs. Probe coalesced guest runs
        // without changing guest residency or installing any translations.
        if (!candidate.supports_anywhere_probe())
            throw std::runtime_error("native-a32 cannot verify wake layout");
        auto region = layout_.cached_region_at_or_after(0);
        while (region) {
            const auto first = region->address;
            std::uint64_t after;
            do {
                after = region->end;
                if (after > UINT32_MAX)
                    return first; // Probe wire format cannot certify a wrapping end.
                region = layout_.cached_region_at_or_after(static_cast<std::uint32_t>(after));
            } while (region && region->address == after);
            if (!candidate.permits_anywhere_range(first, static_cast<std::uint32_t>(after - first)))
                return first;
        }
#endif
        return {};
    }

    AddressSpace& memory_;
    VmMap layout_;
    std::optional<std::uint32_t> image_;
    std::uint64_t image_epoch_, generation_, ticket_;
    std::vector<execution::NativeHostLoad> loads_;
    execution::NativeMemorySession* verified_ {};
    bool attached_ {};
};

class AddressSpace::NativeLease final : public execution::NativeMemoryLease {
public:
    NativeLease(AddressSpace& memory, std::optional<MemoryFault>& fault, bool carrier = false)
        : memory_ { memory }
        , access_ { memory, carrier }
        , fault_ { fault }
    {
        // Metadata ownership serializes cohort joins, departures and mask
        // changes. Mapping transactions drain the cohort before adding aliases.
        const auto reads = memory.native_shared_read_mask();
        const auto writes = memory.native_shared_write_mask();
        if (!memory.native_active_lanes_) {
            native_execution_admission.acquire(reads, writes);
            memory.active_reads_ = reads;
            memory.active_writes_ = writes;
        } else if ((reads & ~(memory.active_reads_ | memory.active_writes_)) ||
                   (writes & ~memory.active_writes_)) {
            throw std::logic_error("native alias changed during admission");
        }
        ++memory.native_active_lanes_;
    }

    ~NativeLease() override
    {
        if (!--memory_.native_active_lanes_)
            native_execution_admission.release(memory_.active_reads_, memory_.active_writes_);
    }

    bool has_running_peer() const noexcept override { return memory_.native_active_lanes_ > 1; }

    void begin_carrier(void (*interrupt)(void*) noexcept, void* context) override
    {
        if (!access_.lock_.owns_lock())
            return;
        carrier_.emplace(memory_.mutex_, interrupt, context, nullptr);
        exclusive_access_ = access_.previous_;
        access_.lock_.unlock();
        carrier_->resume();
    }

    void end_carrier() override
    {
        if (!carrier_)
            return;
        carrier_->suspend();
        memory_.mutex_.lock_carrier(true);
        access_.lock_ = std::unique_lock { memory_.mutex_, std::adopt_lock };
        exclusive_access_ = &access_;
        carrier_.reset();
    }

    std::unique_ptr<execution::NativeMemorySession>& session() noexcept override
    {
        return memory_.native_memory_session_;
    }

    bool hibernated() const noexcept override
    {
        const auto state = memory_.native_runner_state_atomic();
        return state == NativeRunnerState::Hibernated || state == NativeRunnerState::Waking;
    }

    std::unique_ptr<execution::NativeWakePlan> begin_wake() override
    {
        // Serialized by the VM gate. A losing sibling yields its turn.
        if (!memory_.native_runner_hibernated_atomic() || session() || has_running_peer())
            return {};
        auto plan = std::make_unique<WakePlan>(memory_);
        memory_.set_runner_state_locked(NativeRunnerState::Waking);
        return plan;
    }

    void reset_session() noexcept override
    {
        session().reset();
        memory_.set_runner_state_locked(NativeRunnerState::Unattached);
    }

    void attach_session(std::unique_ptr<execution::NativeMemorySession> candidate) noexcept override
    {
        if (!session() && memory_.native_runner_state_atomic() == NativeRunnerState::Unattached)
            memory_.attach_native_session_locked(std::move(candidate));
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
        execution::NativePageResult result;
        const auto permission = native_permission(access);
        const auto base = native_page_base(address);
        const auto index = base / page_size;
        const auto* page = memory_.resolve_page_locked(base);
        const bool resident = page && page->backing;
        TaskVmEvents::Scope actor { memory_.task_vm_events() };
        // A resident scalar access cannot suspend for a file read. The lease
        // holds its mapping stable until the actual fault or COW below.
        if (!resident && !memory_.prepare_file_access(address, 1, permission)) {
            result.fault = execution_fault(address, permission, 5U);
            return result;
        }

        const auto required = unsigned(permission);
        if ((memory_.vm_translation_locked(index) & required) != required)
            memory_.account_vm_access_locked(address, 1, permission, true);
        const auto flags = memory_.page_permission_locked(index);
        if ((flags & (mapped_page_flag | required)) != (mapped_page_flag | required)) {
            const bool mapped = (flags & mapped_page_flag) != 0;
            fault_ = MemoryFault { address, 1, permission,
                "unmapped address or protection failure" };
            result.fault = execution_fault(address, permission, mapped ? 13U : 5U);
            return result;
        }

        if (!resident && memory_.find_file_mapping_locked(base)) {
            if (!memory_.fault_file_pages_locked(address, 1)) {
                fault_ = MemoryFault { address, 1, permission, "file page fault failed" };
                result.fault = execution_fault(address, permission, 5U);
                return result;
            }
            page = memory_.find_page_locked(base);
        }

        bool fresh_zero = false;
        if (permission == MemoryPermission::Write) {
            constexpr auto rw = unsigned(MemoryPermission::Read | MemoryPermission::Write);
            const bool demand_zero = (!page || (!page->backing && !page->instructions)) &&
                translated_permissions(base, page) == rw;
            // Resolve private COW on the actual store fault so the retry can
            // use a guarded write and publish in the same RUN. Only the dirty
            // journal commits the guest bytes. A mutable file must still see
            // descriptor writes up to the normal three-way merge.
            const bool private_cow = page && page->backing && !page->instructions &&
                (page->file_cached || page->copy_on_write_possible) &&
                !page->shared_writable && !page->file_writeback_capable &&
                !page->backing->shared_write_tracking_enabled() &&
                translated_permissions(base, page) == rw &&
                !mutable_file_source(*page->backing);
            if (demand_zero || private_cow || (page && page->copy_may_observe_shared)) {
                auto* target = memory_.ensure_page_locked(base);
                fresh_zero = demand_zero && !target->backing;
                static_cast<void>(memory_.writable_backing_locked(base, *target, nullptr, true));
                memory_.refresh_jit_page_locked(base);
                page = target;
            }
        }
        // Fill the caller's result in place, including on the fault/retry path.
        fill_mirror(result.page, base, page, false, {}, fresh_zero);
        if (!result.page)
            result.incompatibility = "the guest page has a separate instruction overlay";
        return result;
    }

    std::span<const execution::NativeFastTrapSite> fast_trap_sites() const noexcept override
    {
        return memory_.native_fast_traps_;
    }

    // Equal adjacent bytes prove the whole nonempty interval has the
    // demand page's flags. Cross-chunk or mixed flags need the exact walk.
    bool uniform_page_flags(std::uint32_t first, std::uint32_t end) const
    {
        const auto lo = first / page_size;
        const auto hi = end / page_size;
        const auto& chunk = memory_.page_permissions_[lo / page_permission_chunk_size];
        if (!chunk || lo / page_permission_chunk_size != (hi - 1U) / page_permission_chunk_size)
            return false;
        const auto* flags = chunk->data() + lo % page_permission_chunk_size;
        return std::memcmp(flags, flags + 1, hi - lo - 1U) == 0;
    }

    bool match_preserved_immutable(std::uint32_t base, std::uint32_t size,
        std::uint8_t permissions, const std::byte* bytes) override
    {
        const auto end = std::uint64_t { base } + size;
        if (!size || (base | size) % page_size != 0 || end > UINT32_MAX ||
            (permissions & unsigned(execution::NativeAccess::Write)))
            return false;
        const auto it = memory_.file_mapping_at_or_after_locked(base);
        if (it == memory_.file_mappings_.end() || it->first > base)
            return false;
        const auto& [start, file] = *it;
        if (end > file.end || file.mode != PageMappingMode::CopyOnWrite || file.needs_copy ||
            !file.backing || file.backing->immutable_snapshot)
            return false;
        const auto& view = file.backing->immutable_file_view;
        if (!view || file.file_offset > view->size() ||
            end - start > view->size() - file.file_offset)
            return false;
        const auto offset = file.file_offset + (base - start);
        if (offset + size > file.backing->end_offset)
            return false;
        if (file.transform) {
            // Slide v2 checks the exact source view and interns each window
            // per transform (including slide and metadata). The old extent
            // pins its mapping, so a different window cannot reuse its VA.
            if (permissions != unsigned(MemoryPermission::Read))
                return false;
            const auto window = file.transform->read_window(*view, offset);
            if (!window.bytes || window.descriptor < 0 || window.offset > offset ||
                size > window.size || offset - window.offset > window.size - size ||
                window.bytes.get() + (offset - window.offset) != bytes)
                return false;
        } else if (view->bytes().data() + offset != bytes) {
            return false;
        }
        if (memory_.native_release_store_) {
            const auto release = native_page_base(memory_.native_release_store_->entry);
            if (release >= base && release < end)
                return false;
        }
        for (const auto& site : fast_trap_sites())
            if (site.address >= base && site.address < end)
                return false;
        const auto atlas = memory_.atlas_pages_.lower_bound(base);
        if (atlas != memory_.atlas_pages_.end() && atlas->first < end)
            return false;
        const auto guest = memory_.page_permission_locked(base / page_size) & 7U;
        if (guest != permissions && !(guest == 3U && permissions == 1U))
            return false;
        if (!uniform_page_flags(base, static_cast<std::uint32_t>(end))) {
            for (auto va = base + page_size; va < end; va += page_size)
                if ((memory_.page_permission_locked(va / page_size) & 7U) != guest)
                    return false;
        }
        if (!memory_.all_resident_pages_locked(base, end, [&](std::uint32_t va, const Page& page) {
                return page.file_cached && page.backing && !page.instructions &&
                    !has_writable_aliases(page) && !page.write_generation &&
                    (page.backing->bytes().data() == bytes + (va - base) ||
                        (file.transform && !std::memcmp(page.backing->bytes().data(),
                            bytes + (va - base), page_size)));
            }))
            return false;
        memory_.native_write_tracked_pages_.insert_range(base, end);
        return true;
    }

    std::optional<ImmutableExtent> immutable_extent(std::uint32_t base,
        execution::NativeAccess access, std::uint32_t limit) override
    {
        if (access == execution::NativeAccess::Write || base < 0x10000 ||
            base % page_size || !limit || limit % page_size ||
            (memory_.file_mappings_.empty() && memory_.atlas_pages_.empty()))
            return {};
        // A resident private/COW override cannot be offered by either an
        // atlas or the file view. Reject it before opening a transform window.
        const auto* demand = memory_.find_page_locked(base);
        if (demand && (!demand->file_cached || !demand->backing ||
                demand->instructions || has_writable_aliases(*demand)))
            return {};
        const auto flags = memory_.page_permission_locked(base / page_size);
        const auto guest = flags & 7U;
        if (!(guest & unsigned(access)) ||
            (guest != 1U && guest != 3U && guest != 5U))
            return {};
        // Expand only clean R/RX file mappings. Writable COW data retains
        // the original window and still faults on every first store.
        constexpr std::uint32_t cow_window = 1U << 20;
        if (guest & unsigned(MemoryPermission::Write))
            limit = std::min(limit, cow_window);
        // Only full pages inside the aligned offer window can participate.
        // Keep the exclusive end representable even in the last AArch32 window.
        const auto window = std::has_single_bit(limit) ? base & ~(limit - 1U) : base - base % limit;
        auto min_va = std::max(window, 0x10000U);
        auto max_va = native_page_base(static_cast<std::uint32_t>(
            std::min<std::uint64_t>(std::uint64_t { window } + limit, UINT32_MAX)));
        if (base >= max_va)
            return {};
        const auto exclude = [&](std::uint32_t address) {
            const auto page = native_page_base(address);
            if (page < base)
                min_va = std::max(min_va, page + page_size);
            else
                max_va = std::min(max_va, page);
        };
        if (memory_.native_release_store_)
            exclude(memory_.native_release_store_->entry);
        for (const auto& site : fast_trap_sites())
            exclude(site.address);
        if (base >= max_va)
            return {};

        auto first = base;
        auto end = base + page_size;
        // Both raw and transformed COW data must fault on the first store.
        // Keep the original flags for clipping the run at guest protection changes.
        const auto permissions = guest & ~unsigned(MemoryPermission::Write);
        const auto& overrides = memory_.atlas_pages_;
        const bool has_atlas = !overrides.empty() && overrides.begin()->first < max_va &&
            overrides.rbegin()->first >= min_va;
        const auto found = has_atlas ? overrides.lower_bound(base) : overrides.end();
        if (found != overrides.end() && found->first == base) {
            const auto& atlas = found->second;
            auto left = found;
            auto right = found;
            const auto* data = atlas.view->bytes().data();
            const auto eligible = [&](std::uint32_t va) {
                const auto* page = va == base ? demand : memory_.find_page_locked(va);
                if (!page || !page->file_cached || !page->backing || page->instructions ||
                    has_writable_aliases(*page) ||
                    (memory_.page_permission_locked(va / page_size) & 7U) != 5U)
                    return false;
                auto it = found;
                if (va < base) {
                    if (left == overrides.begin())
                        return false;
                    it = --left;
                } else if (va > base) {
                    it = ++right;
                }
                return it != overrides.end() && it->first == va &&
                    it->second.view == atlas.view &&
                    std::uint64_t { it->second.page_index } + base / page_size ==
                        std::uint64_t { atlas.page_index } + va / page_size &&
                    page->backing->bytes().data() == data +
                        std::uint64_t { it->second.page_index } * page_size;
            };
            if (!eligible(base))
                return {};
            while (first > min_va && eligible(first - page_size))
                first -= page_size;
            while (end < max_va && eligible(end))
                end += page_size;
            auto pin = atlas.view->acquire_read_only_descriptor();
            if (!pin)
                return {};
            memory_.native_write_tracked_pages_.insert_range(first, end);
            const auto index = atlas.page_index - (base - first) / page_size;
            return ImmutableExtent { { atlas.view, data + std::uint64_t { index } * page_size },
                *pin, first, end - first, 5U, index, std::move(pin) };
        }

        // The nearest atlas overrides on either side bound the COW run.
        // No per-page atlas lookup is needed, even for a partially patched VM.
        if (has_atlas) {
            if (found != overrides.begin())
                min_va = std::max(min_va, std::prev(found)->first + page_size);
            if (found != overrides.end())
                max_va = std::min(max_va, found->first);
        }
        if (demand && demand->write_generation)
            return {};
        const auto mapping = memory_.file_mapping_at_or_after_locked(base);
        if (mapping == memory_.file_mappings_.end() || mapping->first > base)
            return {};
        const auto& [start, file] = *mapping;
        if (base >= file.end || file.mode != PageMappingMode::CopyOnWrite ||
            file.needs_copy || !file.backing || file.backing->immutable_snapshot)
            return {};
        const auto& view = file.backing->immutable_file_view;
        if (!view || view->backing_path().empty() || file.file_offset % page_size)
            return {};

        // The descriptor page index must fit in 32 bits. Clip in file space
        // before translating to guest addresses, including partial file tails.
        constexpr auto descriptor_end = (std::uint64_t { UINT32_MAX } + 1) * page_size;
        auto offset_end = std::min({ descriptor_end, file.backing->end_offset, view->size() });
        if (file.file_offset >= offset_end)
            return {};
        const auto base_offset = file.file_offset + (base - start);
        if (base_offset + page_size > offset_end)
            return {};
        min_va = std::max(min_va, start);
        FilePageTransform::Window transformed;
        if (file.transform) {
            if (permissions != unsigned(MemoryPermission::Read))
                return {};
            transformed = file.transform->read_window(*view, base_offset);
            if (!transformed.bytes || transformed.descriptor < 0 ||
                transformed.offset % page_size || transformed.offset > base_offset ||
                transformed.size < page_size || base_offset - transformed.offset > transformed.size - page_size)
                return {};
            if (transformed.offset > file.file_offset) {
                const auto preceding = static_cast<std::uint32_t>(base_offset - transformed.offset);
                min_va = std::max(min_va, base - native_page_base(preceding));
            }
            offset_end = std::min(offset_end, transformed.offset + transformed.size);
        }
        max_va = native_page_base(static_cast<std::uint32_t>(std::min<std::uint64_t>(
            { max_va, file.end, start + (offset_end - file.file_offset) })));
        if (base >= max_va)
            return {};
        if (uniform_page_flags(min_va, max_va)) {
            first = min_va;
            end = max_va;
        } else {
            while (first > min_va && memory_.page_permission_locked(first / page_size - 1U) == flags)
                first -= page_size;
            while (end < max_va && memory_.page_permission_locked(end / page_size) == flags)
                end += page_size;
        }
        // Holes still name the file view. Only resident overrides can split
        // the offer. Keep the nearest mismatch on either side of the demand.
        const auto* data = transformed.bytes ? transformed.bytes.get() : view->bytes().data();
        const auto matches = [&](std::uint32_t va, const Page& page) {
            if (page.instructions || !page.file_cached || !page.backing ||
                has_writable_aliases(page) || page.write_generation)
                return false;
            const auto offset = file.file_offset + (va - start);
            const auto* bytes = page.backing->bytes().data();
            const auto* expected = data + (transformed.bytes ? offset - transformed.offset : offset);
            return bytes == expected ||
                (transformed.bytes && std::memcmp(bytes, expected, page_size) == 0);
        };
        memory_.all_resident_pages_locked(first, end, [&](std::uint32_t va, const Page& page) {
            if (matches(va, page))
                return true;
            if (va >= base) {
                end = va;
                return false;
            }
            first = va + page_size;
            return true;
        });
        if (end == base)
            return {};
        const auto offset = file.file_offset + (first - start);
        if (transformed.bytes) {
            memory_.native_write_tracked_pages_.insert_range(first, end);
            const auto relative = offset - transformed.offset;
            return ImmutableExtent { { std::move(transformed.bytes), data + relative },
                transformed.descriptor, first, end - first, permissions,
                static_cast<std::uint32_t>(relative / page_size) };
        }
        auto pin = view->acquire_read_only_descriptor();
        if (!pin)
            return {};
        memory_.native_write_tracked_pages_.insert_range(first, end);
        return ImmutableExtent { { view, data + offset },
            *pin, first, end - first, permissions,
            static_cast<std::uint32_t>(offset / page_size), std::move(pin) };
    }

    std::optional<execution::NativePage> refresh_page(std::uint32_t base) override
    {
        const auto* page = memory_.find_page_locked(base);
        if (page && page->cold)
            return {};
        return mirror_page(base, page, false);
    }

    std::optional<execution::NativePageState> refresh_page_state(std::uint32_t base) override
    {
        const auto* page = memory_.find_page_locked(base);
        if (!page || !page->backing || page->instructions)
            return {};
        execution::NativePageState result;
        result.permissions = translated_permissions(base, page);
        auto& backing = *page->backing;
        std::shared_lock<std::shared_mutex> lock;
        if (has_writable_aliases(*page)) {
            lock = backing.lock_instruction_read();
            if (!can_track_external_writes(backing) || !backing.shared_write_tracking_enabled())
                return {};
            result.shared_storage = backing.storage_identity();
            result.external_write_token = backing.pin_shared_write_generation();
            result.external_write_generation = result.external_write_token->load(std::memory_order_acquire);
        } else if (!result.permissions) {
            // A loader can populate private storage before its first guest
            // translation. Report residency without certifying any access.
            result.storage = backing.storage_identity();
            return result;
        } else if (!private_write_safe(*page, result.permissions)) {
            return {};
        }
        result.storage = backing.storage_identity();
        result.write_generation = page->write_generation;
        result.shared_write_generation = backing.shared_write_generation();
        result.private_write_safe = !result.shared_storage;
        result.private_read_safe = result.private_write_safe;
        return result;
    }

    std::optional<execution::NativePage> mirror_page(std::uint32_t base, const Page* page, bool speculative,
        std::shared_ptr<GuestPageBacking> cached = {})
    {
        std::optional<execution::NativePage> mirror;
        if (base == native_page_base(base) &&
            memory_.range_accessible_locked(base, 1, MemoryPermission::None))
            fill_mirror(mirror, base, page, speculative, std::move(cached), false);
        return mirror;
    }

    void fill_mirror(std::optional<execution::NativePage>& mirror,
        std::uint32_t base, const Page* page, bool speculative, std::shared_ptr<GuestPageBacking> cached,
        bool fresh_zero)
    {
        // Both callers have validated this page under the lease.
        // Take the physical read lock before publishing a speculative
        // translation. A concurrent descriptor writer can decline the offer.
        const bool cache_hit = static_cast<bool>(cached);
        std::shared_lock<std::shared_mutex> lock;
        if (cached) {
            if (!cached->has_immutable_bytes()) {
                lock = cached->try_lock_instruction_read();
                if (!lock)
                    return;
            }
            // read_ahead_page verified an absent slot in a private map.
            auto* resident = memory_.insert_page_locked(base);
            page = resident;
            resident->backing = std::move(cached);
            resident->file_cached = true;
            resident->copy_on_write_possible = true;
            memory_.record_resident_page_locked();
            // As on a demand read, retain execute only if the mapping
            // grants it and leave COW stores unarmed. No guest fault charge.
            memory_.account_vm_access_locked(base, page_size, MemoryPermission::Read, true, nullptr);
        }
        if (page && page->instructions)
            return;

        const auto permissions = translated_permissions(base, page);
        if (permissions == 0)
            return;

        if (page && page->backing) {
            auto& backing = *page->backing;
            const auto shares_writes = has_writable_aliases(*page);
            if (shares_writes && !backing.shared_write_tracking_enabled()) {
                const auto epoch = GuestPageBacking::shared_write_tracking_epoch();
                const auto changed = backing.enable_shared_write_tracking();
                memory_.finish_shared_write_tracking_locked(epoch, changed ? 1U : 0U, true);
            }
            // Private anonymous bytes are already exclusive under NativeAdmission.
            // Writable aliases and live file sources still need the physical lock.
            const bool immutable = backing.has_immutable_bytes();
            const bool private_bytes = !immutable && !shares_writes && !page->file_cached &&
                !page->copy_on_write_possible && !backing.file_backed() &&
                !backing.shared_write_tracking_enabled();
            if (immutable) {
                if (speculative && !cache_hit)
                    return;
            } else if (!lock && !private_bytes) {
                lock = speculative ? backing.try_lock_instruction_read() : backing.lock_instruction_read();
                if (!lock)
                    return;
            }
            // Sample reflected writes before copying the page.
            const bool track = shares_writes ? can_track_external_writes(backing)
                                             : (!private_bytes && mutable_file_source(backing));
            auto token = track ? backing.pin_shared_write_generation() : nullptr;
            const auto generation = token ? token->load(std::memory_order_acquire) : 0;
            if (fresh_zero) {
                // A first anonymous store just allocated zeroed backing.
                mirror.emplace();
            } else {
                // Construct the aggregate directly in the optional. The
                // returned array initializes bytes without first clearing
                // them or moving a page-sized temporary into the result.
                struct Image {
                    const GuestPageBacking& source;
                    operator execution::NativePage() const
                    {
                        return { {}, source.copy_bytes(), {} };
                    }
                };
                mirror.emplace(Image { backing });
            }
            auto& result = *mirror;
            result.external_write_token = std::move(token);
            result.external_write_generation = generation;
            result.storage = backing.storage_identity();
            result.write_generation = page->write_generation;
            result.shared_write_generation = backing.shared_write_generation();
            constexpr auto rw = unsigned(MemoryPermission::Read | MemoryPermission::Write);
            result.private_write_safe = private_bytes && permissions == rw;
            result.private_read_safe = (permissions & unsigned(MemoryPermission::Write))
                ? result.private_write_safe : private_read_safe(*page, base, permissions);
            if (shares_writes)
                result.shared_storage = result.storage;
            const auto& release = memory_.native_release_store_;
            if (release && native_page_base(release->entry) == base &&
                !shares_writes && permissions == unsigned(
                    MemoryPermission::Read | MemoryPermission::Execute) &&
                !memory_.range_accessible_locked(base, page_size, MemoryPermission::Write))
                prepare_release_store(result.bytes, *release);
            // Interned transformed pages own their storage, but file_cached
            // forces every writer to detach before mutation. Never pin a
            // descriptor-reflected or shared writable backing.
            else if (!shares_writes && !(permissions & unsigned(MemoryPermission::Write)) &&
                (immutable ||
                    (page->file_cached && !backing.file_backed() &&
                     !backing.shared_write_tracking_enabled())))
                result.immutable_image = { page->backing, backing.bytes().data() };
        } else {
            if (memory_.find_file_mapping_locked(base))
                return;
            mirror.emplace(); // Anonymous demand-zero page.
        }
        mirror->permissions = permissions;
        // Publishing a mirror only revokes direct stores. A newly faulted
        // backing already refreshed all translations during VM accounting.
        if (memory_.native_write_tracked_pages_.insert(base) && memory_.jit_write_page_table_ &&
            memory_.jit_write_page_table_->entries()[base / page_size])
            memory_.refresh_jit_page_locked(base, JitPageRefresh::Write);
    }

    std::optional<execution::NativePage> read_ahead_page(std::uint32_t first,
        std::uint32_t base, unsigned permissions, bool sequential) override
    {
        if (base <= first || base != native_page_base(base))
            return {};
        constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
        const auto* demand = memory_.find_page_locked(first);
        if (!demand)
            return {};
        if (sequential && has_writable_aliases(*demand)) {
            // A client can scan a compositor surface through a read-only
            // import, including a COW view. Only install read translations
            // for resident neighbors with the same access and backing mode.
            const auto region = memory_.vm_map_.region_summary_at(first);
            if (!region ||
                (region->permissions != MemoryPermission::Read && region->permissions != rw) ||
                std::uint64_t { base } + page_size > region->end)
                return {};
            const auto* page = memory_.find_page_locked(base);
            if (!page || !page->backing || page->instructions ||
                page->shared_writable != demand->shared_writable ||
                page->copy_may_observe_shared != demand->copy_may_observe_shared ||
                page->backing == demand->backing || page->file_writeback_capable ||
                page->backing->file_backed() || page->backing->has_immutable_bytes() ||
                memory_.find_file_mapping_locked(base))
                return {};
            const auto access = page->copy_may_observe_shared
                ? MemoryPermission::Read : region->permissions;
            if (unsigned(access) != permissions)
                return {};
            memory_.account_vm_access_locked(base, page_size, MemoryPermission::Read,
                true, nullptr);
            return mirror_page(base, page, true);
        }
        if (!demand->file_cached) {
            // A detached COW page can still sit in a file interval. Only
            // follow resident private bytes, never the underlying pager.
            if (permissions != unsigned(MemoryPermission::Read) && permissions != unsigned(rw))
                return {};
            const auto* page = memory_.find_page_locked(base);
            if (!page || page->file_cached || page->file_writeback_capable ||
                demand->file_writeback_capable || translated_permissions(first, demand) != permissions ||
                !private_read_safe(*demand, first, permissions) ||
                !private_read_safe(*page, base, permissions))
                return {};
            const auto region = memory_.vm_map_.region_summary_at(first);
            if (!region || unsigned(region->permissions) != permissions ||
                std::uint64_t { base } + page_size > region->end)
                return {};
            memory_.account_vm_access_locked(base, page_size, MemoryPermission::Read, true, nullptr);
            if (translated_permissions(base, page) != permissions)
                return {};
            return mirror_page(base, page, true);
        }
        constexpr auto rx = MemoryPermission::Read | MemoryPermission::Execute;
        const bool executable = permissions == unsigned(rx);
        if (!executable && permissions != unsigned(MemoryPermission::Read))
            return {};
        const auto it = memory_.file_mapping_at_or_after_locked(first);
        if (it == memory_.file_mappings_.end() || it->first > first)
            return {};
        const auto& [start, file] = *it;
        const auto* mapping = &file;
        if (mapping->mode != PageMappingMode::CopyOnWrite || mapping->needs_copy || base >= mapping->end)
            return {};
        if (!sequential && mapping->end - start > 16 * page_size)
            return {};
        const auto region = memory_.vm_map_.region_summary_at(first);
        if (!region || std::uint64_t { base } + page_size > region->end ||
            (executable && region->permissions != rx) ||
            !memory_.range_accessible_locked(base, page_size, executable ? rx : MemoryPermission::Read))
            return {};
        const auto eligible = [&](std::uint32_t address, const Page* page, bool speculative) {
            return page->backing && page->file_cached && !page->instructions &&
                   (!speculative || !page->backing->has_immutable_bytes()) &&
                   !has_writable_aliases(*page) && !page->backing->shared_write_tracking_enabled() &&
                   translated_permissions(address, page) == permissions;
        };
        if (!eligible(first, demand, false))
            return {};
        if (const auto* page = memory_.find_page_locked(base))
            return eligible(base, page, true) ? mirror_page(base, page, true) : std::nullopt;
        // Never clone a fork-shared page map for a speculative read.
        if (memory_.pages_->shared.load(std::memory_order_acquire) ||
            memory_.vm_translation_locked(base / page_size))
            return {};
        const auto offset = mapping->file_offset + (base - start);
        if (offset >= mapping->backing->end_offset)
            return {};
        const auto count = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(page_size, mapping->backing->end_offset - offset));
        std::shared_ptr<GuestPageBacking> cached;
        if (mapping->transform) {
            // A raw cache hit is not a valid substitute for relocated bytes.
            const auto& view = mapping->backing->immutable_file_view;
            if (!view || count != page_size)
                return {};
            cached = mapping->transform->try_resident_page(*view, offset);
            if (cached && cached->has_immutable_bytes())
                return {};
        } else {
            cached = mapping->cache->try_resident_private_page(*mapping->backing, offset, count);
        }
        if (!cached || cached->shared_write_tracking_enabled())
            return {};
        return mirror_page(base, nullptr, true, std::move(cached));
    }

    bool is_page_current(
        std::uint32_t base, const execution::NativePageState& snapshot) const override
    {
        if (!memory_.native_write_tracked_pages_.contains(base))
            return false;
        const auto* page = memory_.find_page_locked(base);
        if ((page && page->cold) || translated_permissions(base, page) != snapshot.permissions)
            return false;
        if (!page || !page->backing)
            return snapshot.storage == 0;
        if (page->instructions)
            return false;
        const auto& backing = *page->backing;
        const auto storage = backing.storage_identity();
        const auto shares_writes = has_writable_aliases(*page);
        if (storage != snapshot.storage || (shares_writes ? storage : 0) != snapshot.shared_storage ||
            (shares_writes && !backing.shared_write_tracking_enabled()) ||
            page->write_generation != snapshot.write_generation ||
            backing.shared_write_generation() != snapshot.shared_write_generation)
            return false;
        // Mirror creation uses the same safety decision for both directions
        // on writable pages. Avoid a second traversal of the backing flags.
        if (snapshot.permissions & unsigned(MemoryPermission::Write))
            return snapshot.private_read_safe == snapshot.private_write_safe &&
                private_write_safe(*page, snapshot.permissions) == snapshot.private_write_safe;
        return !snapshot.private_write_safe &&
            private_read_safe(*page, base, snapshot.permissions) == snapshot.private_read_safe;
    }

    std::optional<std::uint64_t> descriptor_write_generation() const noexcept override
    {
        // No unindexed descriptor writes. Private mutable pages carry a
        // backing token, and untracked shared pages are always validated.
        return 0;
    }

    std::optional<std::uint64_t> tracked_write_generation() const noexcept override
    {
        return native_tracked_write_generation();
    }

    RefreshStamps refresh_stamps() const noexcept override
    {
        return { canonical_observer_stamp(), 0, native_tracked_write_generation() };
    }

    bool tracked_writes(std::uint64_t from, std::uint64_t to,
        std::span<std::uint64_t> storage) const noexcept override
    {
        return native_tracked_writes(from, to, storage);
    }

    static void initialize_slot(const GuestPageBacking& backing, NativeCanonicalSlot& slot)
    {
        // Fresh and recycled slots both read as zero. Preserve sparse zero
        // pages even when the VM has already materialized a guest backing.
        static constexpr GuestPageBytes zero {};
        const auto bytes = backing.bytes();
        if (std::memcmp(bytes.data(), zero.data(), page_size))
            std::memcpy(slot.bytes().data(), bytes.data(), page_size);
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
            std::shared_ptr<NativeCanonicalSlot> slot;
            if (!allocate_slots({ &slot, 1 }))
                return {};
            initialize_slot(*page->backing, *slot);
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

    std::size_t offer_anonymous_range(std::uint32_t base, std::span<CanonicalPage> result) override
    {
        constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
        auto* first = memory_.find_page_locked(base);
        if (result.size() < 2 || !canonical_enabled() || base < 0x10000U ||
            base != native_page_base(base) || !canonical_eligible_page(base, first) ||
            first->backing->native_slot() || memory_.find_file_mapping_locked(base))
            return 0;
        const auto region = memory_.vm_map_.cached_region_at_or_after(base);
        if (!region || region->address > base || region->permissions != rw ||
            region->inheritance != VmInheritance::Copy)
            return 0;

        std::array<std::shared_ptr<NativeCanonicalSlot>, execution::native_max_canonical_range> slots;
        std::size_t count = 1;
        while (count < std::min(result.size(), slots.size())) {
            const auto address = std::uint64_t { base } + count * page_size;
            if (address + page_size > region->end || address + page_size > UINT32_MAX)
                break;
            const auto next = static_cast<std::uint32_t>(address);
            if (memory_.find_file_mapping_locked(next))
                break;
            // Certify resident bytes before replacing their physical identity.
            // A hole must still be virgin, with no write or exclusive observer.
            if (const auto* page = memory_.find_page_locked(next)) {
                if (!memory_.vm_translation_locked(next / page_size) &&
                    private_write_safe(*page, unsigned(rw)))
                    memory_.account_vm_access_locked(next, page_size, MemoryPermission::Read, true, nullptr);
                if (!canonical_eligible_page(next, page) || page->backing->native_slot())
                    break;
            } else if (memory_.vm_translation_locked(next / page_size) ||
                       memory_.write_tracked_pages_.contains(next) ||
                       memory_.exclusive_write_tracked_pages_.contains(next)) {
                break;
            }
            ++count;
        }
        if (count < 2)
            return 0;
        count = allocate_slots(std::span(slots).first(count), 2);
        if (count < 2)
            return 0;
        // Charge translations and residency now, even if the guest never
        // touches the end of this cluster. No guest runs until every pin is
        // certified under the same memory gate as the faulting store.
        TaskVmEvents::Scope actor { memory_.task_vm_events() };
        memory_.account_vm_access_locked(base + page_size, (count - 1) * page_size,
            MemoryPermission::Write, true);
        for (std::size_t i = 0; i < count; ++i) {
            const auto address = static_cast<std::uint32_t>(base + i * page_size);
            auto* page = i ? memory_.find_page_locked(address) : first;
            if (page) {
                initialize_slot(*page->backing, *slots[i]);
            } else {
                page = memory_.insert_page_locked(address);
                memory_.record_resident_page_locked();
            }
            page->backing = std::make_shared<GuestPageBacking>(std::move(slots[i]));
            memory_.native_write_tracked_pages_.insert(address);
            memory_.note_native_page_change_locked(address);
            memory_.refresh_jit_page_locked(address);
            result[i] = offer_unobserved_canonical_page(address).value();
        }
        return count;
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

    std::optional<std::span<const std::uint32_t>> canonical_changes(
        std::optional<CanonicalObserverStamp> previous) override
    {
        const auto current = canonical_observer_stamp();
        if (!current)
            return {};
        const auto count = memory_.native_canonical_change_count_.exchange(0, std::memory_order_relaxed);
        const auto all = memory_.native_canonical_dirty_all_.exchange(false, std::memory_order_relaxed);
        const auto checked = std::exchange(memory_.native_canonical_checked_epoch_, (*current)[0]);
        if (all || !count || count > memory_.native_canonical_changes_.size() ||
            !previous || (*previous)[0] != checked || (*previous)[1] != (*current)[1])
            return {};
        auto changes = std::span(memory_.native_canonical_changes_).first(count);
        std::ranges::sort(changes);
        return changes.first(static_cast<std::size_t>(std::ranges::unique(changes).begin() - changes.begin()));
    }

    void reclaim_canonical_storage() override
    {
        memory_.reclaim_canonical_storage(16);
    }

    bool commit_private_page(std::uint32_t base,
        const execution::NativePageBytes& incoming) override
    {
        if (base != native_page_base(base))
            return false;
        auto* page = memory_.find_page_locked(base);
        if (!page || !private_write_safe(*page, translated_permissions(base, page)))
            return false;
        TaskVmEvents::Scope actor { memory_.task_vm_events() };
        auto& backing = *page->backing;
        auto lock = backing.lock_instruction_write(false);
        std::memcpy(backing.writable_bytes().data(), incoming.data(), page_size);
        memory_.mark_shared_backing_written_locked(*page, 0, page_size);
        memory_.release_exclusive_write_tracking_locked(base, page_size);
        if (memory_.jit_read_page_table_ || memory_.jit_write_page_table_ ||
            memory_.jit_instruction_page_table_)
            memory_.refresh_jit_page_locked(base);
        if (memory_.guard_storage_)
            memory_.immutable_change_locked(base, std::uint64_t { base } + page_size, true);
        // The committing session already owns these bytes. Keep independent
        // write observers current without queuing a refresh of our own page.
        page->write_generation = ++memory_.write_generation_;
        return true;
    }

    bool commit_dirty_page(std::uint32_t base,
        const execution::NativePageBytes& original,
        const execution::NativePageBytes& incoming,
        std::optional<std::uint64_t> expected_shared_write_generation = {},
        std::optional<std::uint64_t>* incoming_generation = nullptr) override
    {
        if (base != native_page_base(base) ||
            !memory_.range_accessible_locked(base, page_size, MemoryPermission::Write))
            return false;
        auto* page = memory_.ensure_page_locked(base);
        if (!page || page->instructions)
            return false;

        TaskVmEvents::Scope actor { memory_.task_vm_events() };
        const bool private_page = private_write_safe(*page, translated_permissions(base, page));
        const auto original_storage = page->backing ? page->backing->storage_identity() : 0;
        auto& backing = memory_.writable_backing_locked(base, *page, nullptr, true);
        auto lock = backing.lock_instruction_write(page->shared_writable);
        auto& bytes = backing.writable_bytes();
        // A detached copy can start at generation zero even when the file
        // changed after the runner took its snapshot. Merge in that case.
        const bool direct = private_page || (expected_shared_write_generation &&
            original_storage == backing.storage_identity() &&
            (!backing.file_backed() || can_track_external_writes(backing)) &&
            backing.shared_write_generation() == *expected_shared_write_generation);
        if (direct) {
            std::memcpy(bytes.data(), incoming.data(), page_size);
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
        if (incoming_generation)
            *incoming_generation = direct ? std::optional { backing.shared_write_generation() } : std::nullopt;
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

    static bool mutable_file_source(const GuestPageBacking& backing)
    {
        const auto& file = backing.file_writeback_;
        return file && !file->immutable_file_view && !file->immutable_snapshot;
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
    // interval and its slide transform apply only to future file faults.
    // A detached private copy already contains the transformed bytes.
    static bool detached_private_file(const AddressSpace::FileMapping& file,
        const Page& page)
    {
        return file.mode == AddressSpace::PageMappingMode::CopyOnWrite &&
               !file.needs_copy && !page.file_writeback &&
               !page.file_writeback_capable && !page.backing->has_file_source_ &&
               !page.backing->shared_vnode_;
    }

    std::size_t allocate_slots(std::span<std::shared_ptr<NativeCanonicalSlot>> slots,
        std::size_t min_count = 1)
    {
        for (auto& arena : memory_.native_canonical_arenas_) {
            if (!arena)
                arena = NativeCanonicalArena::create();
            if (!arena)
                return 0;
            if (const auto count = arena->allocate_contiguous(slots, min_count))
                return count;
        }
        return 0;
    }

    bool canonical_enabled() const noexcept
    {
        return JitBackendCapabilities::runtime_memory_table_links &&
               memory_.jit_page_table_enabled_ && memory_.jit_write_page_table_enabled_ &&
               !memory_.exclusive_write_observer_ &&
               memory_.parallel_access_ && !memory_.pages_->shared.load(std::memory_order_acquire);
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
            !private_write_safe(*page, translation) || page->file_writeback_capable ||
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
    ExclusiveAccess access_;
    std::optional<GuestMemoryGate::Lease> carrier_;
    std::optional<MemoryFault>& fault_;
};

void AddressSpace::set_native_image_probe_address(std::uint32_t address)
{
    auto lock = write_lock();
    ++native_image_epoch_;
    native_image_probe_address_ = address;
    native_layout_staging_exec_ = false;
}

void AddressSpace::set_native_fast_traps(std::vector<execution::NativeFastTrapSite> sites)
{
    auto lock = write_lock();
    // RunnerSession diffs these sites under quiescence before RUN. This
    // changes only its RX overlay. A normal write notification would
    // unnecessarily revoke the entire containing immutable extent.
    for (const auto& site : sites) {
        if (site.kind >= std::size(execution::native_fast_trap_signatures) ||
            (site.address & 3U) || site.address % page_size > page_size - 8U)
            continue;
        const auto old = std::ranges::find(native_fast_traps_, site.kind,
            &execution::NativeFastTrapSite::kind);
        if (old == native_fast_traps_.end())
            native_fast_traps_.push_back(site);
        else
            *old = site;
    }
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

void AddressSpace::reclaim_canonical_storage(std::size_t min_run)
{
    for (auto& arena : native_canonical_arenas_) {
        if (!arena)
            continue;
        // Idle sweeps punch even the final live run. A retired child can
        // still have an fd for this arena until the async wait completes.
        if (min_run == 1 || arena.use_count() > 1)
            arena->reclaim(min_run);
        if (arena.use_count() == 1)
            arena.reset();
    }
}

bool AddressSpace::has_idle_native_runner() const
{
    const auto lock = read_lock();
    return !native_active_lanes_ && !native_layout_staging_exec_ &&
        native_memory_session_ && native_memory_session_->can_recycle();
}

bool AddressSpace::release_idle_native_runner()
{
    std::unique_ptr<execution::NativeMemorySession> session;
    {
        ExclusiveAccess access { *this };
        if (!has_idle_native_runner())
            return false;
        // Only the helper's mirrors go away. The VM still owns its pages,
        // including the canonical storage mapped directly into the helper.
        session = std::move(native_memory_session_);
        // Capacity recycling uses the regular pool and attach path. Only a
        // hibernated VM needs to wake through a pristine, probed helper.
        set_runner_state_locked(NativeRunnerState::Unattached);
        native_write_tracked_pages_.clear();
        invalidate_canonical_validation_locked();
        native_canonical_tracked_pages_.clear();
    }
    retire_native_session(std::move(session));
    return true;
}

namespace {
// Only the control owner's scheduled trim carries a wall-clock limit.
// Keep the synchronous AddressSpace API for other callers. Never hand a
// live VM, a mapping lock or a scheduler reference to the disposal worker.
struct NativeTrimSlice {
    using Clock = std::chrono::steady_clock;
    static inline thread_local NativeTrimSlice* current {};
    Clock::time_point deadline;
    std::unique_ptr<execution::NativeMemorySession> retired;
    std::shared_ptr<execution::NativeMemorySession::Pool> pool;
    std::shared_ptr<NativeRetirementFence> released_slots;
    bool log_census {};
    NativeTrimSlice* previous;

    explicit NativeTrimSlice(Clock::time_point end)
        : deadline(end), previous(std::exchange(current, this)) {}
    ~NativeTrimSlice() { current = previous; }

    static bool expired()
    {
        return current && Clock::now() >= current->deadline;
    }

    // Leave time for one indivisible page operation, slot retirement and
    // census accounting. Unsliced callers retain the full synchronous pass.
    static bool stop_compression(bool pending_batch = false)
    {
        return current && Clock::now() + std::chrono::microseconds { pending_batch ? 200 : 100 } >=
            current->deadline;
    }
};
}

NativeTrimOutcome trim_native_memory_slice(AddressSpace& memory, HostResourceController& resources,
    std::chrono::steady_clock::time_point deadline, std::size_t page_budget)
{
    NativeTrimSlice slice(deadline);
    // A sweep must never detach a runner that woke after selection.
    auto outcome = memory.trim_idle_native_memory_detailed(!page_budget, page_budget != 0, page_budget,
        /*clear_idle_exclusive_tracking=*/true);
    if (slice.retired || slice.released_slots || slice.log_census) {
        // The stopped runner owns the retirement fence until its final
        // canonical pins are gone. Dispose of mirrors and punch released
        // slots off the control thread. Rejection destroys the captures here.
        static_cast<void>(resources.submit(HostWorkKind::Maintenance, std::nullopt,
            [retired = std::shared_ptr { std::move(slice.retired) }, pool = std::move(slice.pool),
                released = std::move(slice.released_slots), log_census = slice.log_census]() mutable {
                retired.reset();
                released.reset();
                if (pool)
                    pool->trim_idle();
                if (log_census)
                    native_census_summary().log();
            }));
    }
    return outcome;
}

std::size_t AddressSpace::trim_idle_native_memory()
{
    // Existing callers have no post-boot calm/foreground information.
    return trim_idle_native_memory_detailed(true, false).reclaimed_bytes;
}

NativeTrimOutcome AddressSpace::trim_idle_native_memory_detailed(bool allow_detach,
    bool allow_compress, std::size_t compress_page_budget, bool clear_idle_exclusive_tracking)
{
    NativeTrimOutcome outcome;
    using Status = NativeTrimStatus;
    using Block = execution::NativeMemorySession::TrimBlock;
    std::shared_ptr<execution::NativeMemorySession::Pool> pool;
    const auto trim = [&] {
        ExclusiveAccess access { *this };
        const auto state = native_runner_state_atomic();
        if (NativeTrimSlice::expired() || native_active_lanes_ || state == NativeRunnerState::Waking ||
            state == NativeRunnerState::Detaching) {
            outcome.status = Status::Busy;
            return;
        }
        // Only the scheduler can certify that every thread is waiting or suspended.
        // Leave shared backing identities intact, including reservations in other VMs.
        if (clear_idle_exclusive_tracking && !exclusive_write_observer_ &&
            ((allow_detach && native_memory_session_) ||
                (allow_compress && state == NativeRunnerState::Hibernated)) &&
            (has_exclusive_access_tracking() || !exclusive_guard_stamps_.empty())) {
            for (const auto& [address, stamp] : exclusive_guard_stamps_) {
                if (NativeTrimSlice::expired()) {
                    outcome.status = Status::Busy;
                    return;
                }
                const auto* page = find_page_locked(address);
                if (page && page->backing && !page->shared_writable &&
                    !page->backing->shared_write_tracking_enabled() && page->backing.use_count() == 1)
                    page->backing->invalidate_reservation_identity(address & (page_size - 1U), 1);
            }
            clear_exclusive_access_tracking();
            exclusive_guard_stamps_.clear();
        }
        if (native_memory_session_) {
            pool = native_memory_session_->pool.lock();
            outcome.status = Status::MirrorsTrimmed;
            if (allow_detach) {
                std::size_t scanned = 0;
                if (std::chrono::steady_clock::now() < native_hibernate_after_)
                    outcome.status = Status::Cooldown;
                else if (exclusive_write_observer_ || has_exclusive_access_tracking() ||
                    !exclusive_guard_stamps_.empty())
                    outcome.status = Status::ExclusiveTracking;
                else if (std::ranges::any_of(mapping_leases_, [](const auto& item) {
                             return !item.second.observation_only;
                         }) || !all_resident_pages_locked(0, std::uint64_t { 1 } << 32U,
                             [&](std::uint32_t, const Page& page) {
                                 if (++scanned % 64 == 0 && NativeTrimSlice::expired())
                                     return false;
                                 return !page.backing || (!page.backing->surface_tracker() &&
                                     !(page.backing->shared_write_tracking_enabled() &&
                                         page.backing->reservation_granules_.load(std::memory_order_acquire)));
                             }))
                    outcome.status = NativeTrimSlice::expired() ? Status::Busy : Status::ProtectedMapping;
            }
            const bool eligible = allow_detach && outcome.status == Status::MirrorsTrimmed;
            // A rejected detach must not fall through to the synchronous
            // clean-mirror UNMAP protocol on a latency-sensitive tick.
            if (NativeTrimSlice::current && !eligible)
                return;
            if (NativeTrimSlice::expired()) {
                outcome.status = Status::Busy;
                return;
            }
            std::optional<MemoryFault> fault;
            NativeLease lease(*this, fault);
            std::shared_ptr<NativeRetirementFence> fence;
            if (eligible) {
                fence = std::make_shared<NativeRetirementFence>();
                native_memory_session_->retirement_fence = fence;
                set_runner_state_locked(NativeRunnerState::Detaching);
            }
            execution::NativeMemorySession::IdleTrim result;
            try {
                result = native_memory_session_->trim_for_idle(lease, eligible);
            } catch (...) {
                native_memory_session_->retirement_fence.reset();
                set_runner_state_locked(NativeRunnerState::Attached);
                throw;
            }
            outcome.reclaimed_bytes = result.bytes;
            if (result.detach && eligible) {
                std::ranges::copy(native_canonical_arenas_, fence->arenas.begin());
                native_retirement_fence_ = fence;
                if (auto* slice = NativeTrimSlice::current) {
                    slice->retired = std::move(native_memory_session_);
                    slice->pool = std::move(pool);
                } else {
                    native_memory_session_.reset();
                }
                native_write_tracked_pages_.clear();
                invalidate_canonical_validation_locked();
                native_canonical_tracked_pages_.clear();
                native_compress_cursor_ = 0;
                set_runner_state_locked(NativeRunnerState::Hibernated);
                execution::native_memory_census.hibernated_runners.fetch_add(1, std::memory_order_relaxed);
                outcome.detached = true;
                outcome.status = Status::Detached;
            } else {
                native_memory_session_->retirement_fence.reset();
                set_runner_state_locked(NativeRunnerState::Attached);
                switch (result.blocked) {
                case Block::Busy: outcome.status = Status::Busy; break;
                case Block::DirtyPublication: outcome.status = Status::DirtyPublicationFailed; break;
                case Block::ExclusiveTracking: outcome.status = Status::ExclusiveTracking; break;
                case Block::RunnerFloor: outcome.status = Status::RunnerFloor; break;
                case Block::None: break;
                }
            }
        }
        // Retirement reclaims freed canonical slots through its fence.
        // Scheduled sweeps punch freshly freed runs after each commit.
        if (NativeTrimSlice::current)
            return;
        reclaim_canonical_storage(1);
        // Avoid rescanning immutable file mirrors on every compression tick.
        if (state != NativeRunnerState::Hibernated || !allow_compress)
            outcome.reclaimed_bytes += trim_file_mirrors_locked();
    };
    if (owns_exclusive_access() || native_runner_state_atomic() == NativeRunnerState::Waking ||
        native_runner_state_atomic() == NativeRunnerState::Detaching) {
        outcome.status = Status::Busy;
    } else {
        trim();
        if (pool && !NativeTrimSlice::current)
            pool->trim_idle();
        if (allow_compress && compress_page_budget && native_runner_hibernated_atomic() &&
            outcome.status != Status::Busy && !(NativeTrimSlice::current && outcome.detached))
            compress_native_pages(outcome, compress_page_budget);
    }
    if (native_census_summary().sample(outcome)) {
        if (auto* slice = NativeTrimSlice::current)
            slice->log_census = true;
        else
            native_census_summary().log();
    }
    return outcome;
}

void AddressSpace::compress_native_pages(NativeTrimOutcome& outcome, std::size_t budget)
{
    if (NativeTrimSlice::stop_compression()) {
        outcome.more_pages = true;
        return;
    }
    using Store = NativeColdPageStore;
    struct Snapshot {
        GuestPageBytes bytes;
        std::uint64_t identity, generation;
        std::uint32_t base;
        bool repacked;
        Store::Encoded encoded;
    };
    // Bound both lock hold time and temporary memory, even for large budgets.
    const auto limit = std::min<std::size_t>(budget, 8);
    auto batch = std::make_unique_for_overwrite<Snapshot[]>(limit);
    // After a wake, scattered restores can strand partially empty slabs.
    // Repack surviving records into the current tail during the next forward
    // sweep. Allow one partial tail per hibernated VM before doing extra work.
    const auto slabs = Store::census.slabs.load(std::memory_order_relaxed);
    const auto tails = execution::native_memory_census.live_hibernated.load(std::memory_order_relaxed);
    const bool sparse = slabs > tails &&
        Store::census.payload.load(std::memory_order_relaxed) < (slabs - tails) * (Store::slab_bytes / 2);
    auto& exclusions = outcome.exclusion_reason;
    const auto eligible = [&](std::uint32_t base, const Page& page) {
        const auto& b = page.backing;
        if (!b && !(sparse && page.cold))
            return false;
        const auto flags = page_permission_locked(base / page_size);
        if (!writable_page_locked(base) || (flags & unsigned(MemoryPermission::Execute)) || page.instructions) {
            ++exclusions.protection;
            return false;
        }
        const auto region = vm_map_.cached_region_at_or_after(base);
        if (!region || region->address > base || region->purgable ||
            region->inheritance != VmInheritance::Copy) {
            ++exclusions.protection;
            return false;
        }
        if (page.file_cached || page.file_writeback_capable || page.file_writeback ||
            (b && (b->file_backed() || b->has_file_source_ || b->has_immutable_bytes())) ||
            atlas_pages_.contains(base) || find_file_mapping_locked(base)) {
            ++exclusions.file;
            return false;
        }
        if (page.writable_alias() || page.copy_on_write_possible ||
            (b && (b.use_count() != 1 || b->copy_on_write_shared() ||
                b->shared_group_id.load(std::memory_order_relaxed)))) {
            ++exclusions.shared;
            return false;
        }
        if ((b && (b->surface_tracker() || b->shared_write_tracking_enabled() ||
                b->shared_execution_tracking_.load(std::memory_order_acquire) ||
                b->shared_write_token_ptr_.load(std::memory_order_acquire) ||
                b->shared_identity_published_.load(std::memory_order_relaxed) ||
                b->reservation_granules_.load(std::memory_order_acquire))) ||
            write_tracked_pages_.contains(base) || exclusive_write_tracked_pages_.contains(base) ||
            native_write_tracked_pages_.contains(base) || native_canonical_tracked_pages_.contains(base)) {
            ++exclusions.observed;
            return false;
        }
        if (std::ranges::any_of(mapping_leases_, [base](const auto& entry) {
                const auto& lease = entry.second;
                return lease.begin < std::uint64_t { base } + page_size && lease.end > base &&
                    (!lease.observation_only || !lease.observation.expired());
            })) {
            ++exclusions.leased;
            return false;
        }
        if (b && b->native_slot() && b->native_slot().use_count() != 1) {
            ++exclusions.pinned;
            return false;
        }
        return true;
    };
    const auto idle = [&] {
        if (!native_runner_hibernated_atomic() || native_active_lanes_ || native_memory_session_ ||
            !native_retirement_fence_.expired()) {
            if (!outcome.detached)
                outcome.status = NativeTrimStatus::Busy;
            return false;
        }
        if (pages_->shared.load(std::memory_order_acquire)) {
            ++exclusions.shared;
            return false;
        }
        if (exclusive_write_observer_ || has_exclusive_access_tracking() ||
            !exclusive_guard_stamps_.empty()) {
            ++exclusions.observed;
            if (!outcome.detached)
                outcome.status = NativeTrimStatus::ExclusiveTracking;
            return false;
        }
        return true;
    };
    // Advance past rejected pages as well. Each hibernation gets one
    // forward pass, including incompressible pages and existing cold records.
    constexpr auto address_limit = std::uint64_t { 1 } << 32U;
    bool finished = false;
    while (budget && !finished && !NativeTrimSlice::stop_compression()) {
        std::size_t count = 0;
        std::uint64_t epoch, layout;
        {
            auto lock = write_lock();
            if (!idle())
                break;
            epoch = native_residency_epoch_;
            layout = native_layout_generation_;
            const auto target = std::min(limit, budget);
            const auto capture = [&](std::uint32_t base, Page& page) {
                // A sparse tail of excluded pages must not consume the time
                // needed to encode a partially filled batch on every retry.
                if (NativeTrimSlice::stop_compression(count != 0)) {
                    native_compress_cursor_ = base;
                    return false;
                }
                native_compress_cursor_ = base + page_size;
                if (!eligible(base, page))
                    return true;
                auto& snapshot = batch[count++];
                snapshot.repacked = page.cold;
                // The normal restore path allocates before consuming a record.
                // Even if revalidation fails the page retains its full bytes.
                if (page.cold)
                    restore_cold_page_locked(base, page);
                snapshot.base = base;
                snapshot.identity = page.backing->storage_identity();
                snapshot.generation = page.write_generation;
                std::memcpy(snapshot.bytes.data(), page.backing->bytes().data(), page_size);
                return count < target;
            };
            finished = all_resident_pages_locked(native_compress_cursor_, address_limit, capture) ||
                (!native_compress_cursor_ && count == target);
            if (finished)
                native_compress_cursor_ = 0;
        }
        if (!count)
            break;
        budget -= count;
        std::size_t encoded_count = 0;
        while (encoded_count < count && !NativeTrimSlice::stop_compression()) {
            Store::encode(batch[encoded_count].bytes, batch[encoded_count].encoded);
            ++encoded_count;
        }

        auto lock = write_lock();
        if (!idle() || epoch != native_residency_epoch_ || layout != native_layout_generation_) {
            exclusions.changed += count;
            break;
        }
        for (std::size_t i = 0; i < count; ++i) {
            const auto& snapshot = batch[i];
            if (i == encoded_count || NativeTrimSlice::stop_compression()) {
                // Capture advanced the cursor, possibly past the final page.
                // Rewind only after checking the same hibernation and layout.
                native_compress_cursor_ = snapshot.base;
                finished = false;
                break;
            }
            const auto& encoded = snapshot.encoded;
            if (encoded.kind == Store::Kind::Resident) {
                ++exclusions.incompressible;
                continue;
            }
            const auto base = snapshot.base;
            auto* page = find_page_locked(base);
            // Unobserved scalar stores and JIT writes need not increment any
            // generation. Compare the full original bytes before replacing.
            if (!page || !page->backing || !eligible(base, *page) || snapshot.generation != page->write_generation ||
                page->backing->storage_identity() != snapshot.identity ||
                std::memcmp(page->backing->bytes().data(), snapshot.bytes.data(), page_size)) {
                ++exclusions.changed;
                continue;
            }
            if (!native_cold_pages_)
                native_cold_pages_ = std::make_unique<Store>();
            native_cold_pages_->insert(base, encoded);
            auto old = std::move(page->backing);
            page->cold = true;
            const auto end = std::uint64_t { base } + page_size;
            native_write_tracked_pages_.erase_range(base, end);
            native_canonical_tracked_pages_.erase_range(base, end);
            note_native_page_change_locked(base);
            refresh_jit_page_locked(base, JitPageRefresh::All, page);
            resident_current_.fetch_sub(1, std::memory_order_relaxed);
            if (old->native_slot())
                ++outcome.slots_released;
            old.reset();
            if (snapshot.repacked)
                continue; // Repacking did not release a resident guest page.
            if (encoded.kind == Store::Kind::Zero)
                ++outcome.zero_pages;
            else
                ++outcome.compressed_pages;
            outcome.compressed_bytes_saved += page_size - encoded.size;
        }
    }
    outcome.more_pages = !finished && (outcome.status == NativeTrimStatus::Busy || !budget ||
        NativeTrimSlice::stop_compression());
    if (outcome.slots_released) {
        auto lock = write_lock();
        if (auto* slice = NativeTrimSlice::current) {
            // The arena lock rechecks released bits against any intervening
            // reuse before MADV_REMOVE. Weak references never pin the VM.
            slice->released_slots = std::make_shared<NativeRetirementFence>();
            std::ranges::copy(native_canonical_arenas_, slice->released_slots->arenas.begin());
        } else {
            reclaim_canonical_storage(1);
        }
    }
    outcome.reclaimed_bytes += outcome.compressed_bytes_saved;
    if (outcome.compressed_bytes_saved && !outcome.detached)
        outcome.status = NativeTrimStatus::Compressed;
}

std::size_t AddressSpace::trim_file_mirrors_locked()
{
    file_page_cache_->trim_idle();
    if (pages_->shared.load(std::memory_order_acquire))
        return 0;
    std::size_t released = 0;
    visit_pages_locked(0, std::uint64_t { 1 } << 32U, [&](std::uint32_t base, const Page& page) {
        if (!page.backing || !page.file_cached || page.write_generation || page.instructions ||
            page.shared_writable || page.copy_may_observe_shared || page.file_writeback_capable ||
            page.backing->native_slot() || page.backing->shared_write_tracking_enabled() ||
            atlas_pages_.contains(base) || write_tracked_pages_.contains(base) ||
            exclusive_write_tracked_pages_.contains(base) || writable_page_locked(base))
            return;
        const auto* file = find_file_mapping_locked(base);
        // A live descriptor can change between eviction and refault. Require
        // an immutable generation and an unmodified, private file mapping.
        if (!file || file->mode != PageMappingMode::CopyOnWrite || file->needs_copy ||
            !file->backing || (!file->backing->immutable_snapshot &&
                !file->backing->immutable_file_view) ||
            std::ranges::any_of(mapping_leases_, [base](const auto& entry) {
                return entry.second.begin < std::uint64_t { base } + page_size &&
                    entry.second.end > base;
            }) || !file->cache->release_idle_page(page.backing))
            return;
        // A rejected runner UNMAP can leave a clean mirror behind. Keep
        // tracking until VM unmap and revalidate before the next execution.
        note_native_page_change_locked(base);
        pages_->erase(base);
        refresh_jit_page_locked(base);
        released += page_size;
    });
    resident_current_.store(resident_current_.load(std::memory_order_relaxed) - released / page_size,
        std::memory_order_relaxed);
    return released;
}

void AddressSpace::with_native_memory(std::optional<MemoryFault>& fault, void* context,
    execution::NativeMemory::LeaseCallback callback)
{
    const auto* dispatch = execution::NativeDispatchScope::current();
    NativeLease lease(*this, fault, dispatch && dispatch->same_vm);
    callback(context, lease);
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
