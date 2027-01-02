/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "runner_client.hpp"
#include "guarded_exclusive.hpp"
#include "mirror_page_map.hpp"
#include "data_alias_backing.hpp"
#include "runner/read_shadow.h"
#include "execution/native_a32_layout.hpp"
#include "execution/run.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <shared_mutex>
#include "execution/native_dispatch.hpp"
#include <optional>
#include <stdexcept>
#include <csignal>
#include <string>
#include <utility>
#include <vector>

namespace ilemu::execution::native_a32 {

static_assert(low_address_limit == READ_SHADOW_LOW_LIMIT);
static_assert(native_page_size == ILEMU_A32_PAGE_SIZE);
static_assert(native_max_canonical_range <= ILEMU_A32_MAX_CANONICAL_RANGE);
static_assert(unsigned(NativeAccess::Read) == ILEMU_A32_READ);
static_assert(unsigned(NativeAccess::Write) == ILEMU_A32_WRITE);
static_assert(unsigned(NativeAccess::Execute) == ILEMU_A32_EXEC);

inline constexpr std::uint32_t page_base(std::uint32_t address)
{
    return address & ~(ILEMU_A32_PAGE_SIZE - 1U);
}

inline constexpr std::uint64_t low_page_bit(std::uint32_t address)
{
    static_assert(low_address_limit <= 64U * native_page_size);
    return address < low_address_limit
        ? std::uint64_t { 1 } << (address / native_page_size) : 0;
}

// libc++ can compare std::array<std::byte> one byte at a time.
inline bool same_page(const NativePageBytes& bytes, MirrorImage::View image) noexcept
{
    return std::memcmp(bytes.data(), image.data(), native_page_size) == 0;
}

inline bool is_zero_page(const NativePageBytes& bytes) noexcept
{
    alignas(64) static constexpr NativePageBytes zero {};
    return same_page(bytes, zero);
}

enum class WriteGuard { Writable, PrivateSwap };

class InitialImageCollision final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class RunnerSession final : public NativeMemorySession {
    static constexpr std::size_t canonical_cluster_pages = 16;
    static_assert(canonical_cluster_pages <= native_max_canonical_range);
    // The coordinator already excludes active, recent and UI processes.
    // Use the census of owned mirror copies as a local pressure signal,
    // without probing system memory or changing the idle-trim interface.
    static std::size_t active_floor() noexcept
    {
        constexpr std::size_t pressure_pages = 64U * 1024U * 1024U / native_page_size;
        return native_memory_census.mirror_owned_baseline_pages.load(std::memory_order_relaxed)
            >= pressure_pages ? 8U : 12U;
    }
    bool attached_ = false;

    struct Extent : NativeMemoryLease::ImmutableExtent {
        bool stale = false;
        std::uint64_t end() const { return std::uint64_t { base } + size; }
    };

public:
    std::mutex session_mutex_;
    std::shared_mutex vm_quiesce_mutex_;
    bool retired = false;
    unsigned active_carriers = 0;
    std::uint64_t mapping_epoch = 0;

    RunnerSession* a32_session() noexcept override { return this; }
    // Only singleton turns borrow stream storage. Async replies are
    // already owned by individual channels.
    class TurnBuffers {
        RunnerClient& runner_;
        RunnerClient::ReplyBuffers& spare_;
        static RunnerClient::ReplyBuffers& spare()
        {
            thread_local RunnerClient::ReplyBuffers buffers;
            return buffers;
        }
    public:
        explicit TurnBuffers(RunnerSession& session) : runner_(session.runner), spare_(spare())
        {
            runner_.swap_idle_buffers(spare_);
        }
        TurnBuffers(const TurnBuffers&) = delete;
        TurnBuffers& operator=(const TurnBuffers&) = delete;
        ~TurnBuffers() { runner_.swap_idle_buffers(spare_); }
    };

    struct FaultRepair {
        RunnerClient::Repair command {};
        std::optional<MirrorPage> mapping;
        // A PROTECT retry runs under the same lease as the guard fault.
        MirrorPageMap::iterator grant;
        // A checkpoint may stop execution before the retry. Keep the offer
        // local until RUN so cancellation cannot leave a phantom mapping.
        struct Range {
            NativeMemoryLease* memory;
            std::array<NativeMemoryLease::CanonicalPage, canonical_cluster_pages> pages;
        };
        std::optional<Range> range;
    };

    struct TurnScratch {
        std::vector<MirrorPage> neighbors;
        std::vector<std::byte> bytes;
        FaultRepair repair;
    };
    static TurnScratch& scratch()
    {
        thread_local TurnScratch storage;
        return storage;
    }
    static void clear_scratch()
    {
        auto& buffers = scratch();
        // Successful repairs already consumed their pins. Only a cancelled
        // or failed retry can leave a pending command. Packers start afresh.
        if (buffers.repair.command.operation) {
            buffers.repair.command = {};
            buffers.repair.mapping.reset();
            buffers.repair.range.reset();
        }
        buffers.neighbors.clear();
    }

    bool has_dirty_pages() const noexcept { return !dirty_pages_.empty(); }
    bool can_recycle() const noexcept override
    {
        return !retired && !active_carriers && !has_dirty_pages();
    }
    bool journal_full() const { return dirty_pages_.size() >= ILEMU_A32_MAX_DIRTY_PAGES; }

    explicit RunnerSession(const std::filesystem::path& executable,
        const std::atomic_bool* start_cancelled = nullptr,
        const RunnerStartupControl* startup = nullptr, std::shared_ptr<RunnerReaper> reaper = {})
        : path(executable), runner(executable, start_cancelled, startup, std::move(reaper))
    {
    }

    void attached() noexcept override
    {
        if (std::exchange(attached_, true))
            return;
        auto& census = native_memory_census;
        const auto count = census.active_runners.fetch_add(1, std::memory_order_relaxed) + 1;
        auto peak = census.peak_active_runners.load(std::memory_order_relaxed);
        while (peak < count && !census.peak_active_runners.compare_exchange_weak(
                   peak, count, std::memory_order_relaxed)) {}
    }

    void detached() noexcept override
    {
        if (std::exchange(attached_, false))
            native_memory_census.active_runners.fetch_sub(1, std::memory_order_relaxed);
    }

    ~RunnerSession() override
    {
        detached();
        if (!retirement_fence && canonical_pages_.empty() && !has_mapped_data_alias_)
            return;
        // Retain just the borrowed slots and alias owners, never the VM or
        // its full 4 KiB mirror snapshots. Allocation failure stays synchronous.
        struct Pins {
            // Destroyed last, after the child exited and its slots were released.
            std::shared_ptr<void> fence;
            decltype(canonical_pages_) canonical;
            std::vector<std::shared_ptr<DataAliasBacking>> aliases;
        };
        try {
            auto pins = std::make_shared<Pins>();
            if (has_mapped_data_alias_)
                for (const auto& entry : shared_pages_)
                    if (const auto& alias = entry.page->second.alias)
                        pins->aliases.push_back(alias);
            pins->canonical.swap(canonical_pages_);
            pins->fence = std::move(retirement_fence);
            runner.finish(std::move(pins));
        } catch (...) {
            runner.retire();
        }
    }

    std::optional<std::uint32_t> host_process_id() const noexcept override
    {
        const auto pid = runner.process_id();
        return pid > 0 ? std::optional { static_cast<std::uint32_t>(pid) }
                       : std::nullopt;
    }

    void load_private_layout()
    {
        const auto layout = runner.query_host_load_layout();
        for (std::size_t i = 0; i < layout.count; ++i)
            private_loads_[i] = { layout.loads[i].first_page * ILEMU_A32_PAGE_SIZE,
                std::uint64_t {layout.loads[i].end_page} * ILEMU_A32_PAGE_SIZE };
        private_load_count_ = layout.count;
    }

    std::span<const NativeHostLoad> host_image_loads() const noexcept override
    {
        return {private_loads_.data(), private_load_count_};
    }

    bool supports_anywhere_probe() const noexcept override
    {
        return runner.supports_anywhere_probe();
    }

    bool permits_anywhere_range(std::uint32_t base, std::uint32_t size) override
    {
        unmap_preserved_for_probe(base, size);
        return runner.permits_anywhere_range(base, size);
    }

    bool supports_anywhere_search() const noexcept override
    {
        return runner.supports_anywhere_search();
    }

    std::optional<std::uint32_t> find_anywhere_range(
        std::uint32_t base, std::uint32_t size, std::uint32_t limit) override
    {
        // The caller supplies a guest VM gap. A previous guest mapping
        // there is recyclable after refresh, unlike a private runner VMA.
        base = std::max(base, ILEMU_A32_ALIAS_MIN_ADDRESS);
        if (std::uint64_t { base } + size > limit)
            return {};
        unmap_preserved_for_probe(base, size);
        sync_layout();
        const auto after = clear_ranges_.upper_bound(base);
        if (after != clear_ranges_.begin() && std::prev(after)->second >= base + size)
            return base;
        auto found = runner.find_anywhere_range(base, size, limit);
        // A private VMA can force the search past the initial candidate.
        // Recycle later extents only if they could have hidden the last gap.
        if (!found && unmap_preserved_for_probe(base, limit - base))
            found = runner.find_anywhere_range(base, size, limit);
        if (found)
            remember_clear(*found, size);
        return found;
    }

    bool reset_for_exec() noexcept override
    {
        std::unique_lock stopped(vm_quiesce_mutex_);
        try {
            dirty_pages_.clear();
            if (trim_error_ || !runner.reset_image())
                return false;
            if (runner.keeps_immutable()) {
                // A second exec may precede the first shared-region mapping.
                constexpr std::size_t limit = 64;
                // Prefer extents used by the image that just exited.
                trim_extents(extents_, limit);
                trim_extents(preserved_immutable_, limit - extents_.size());
                std::ranges::move(extents_, std::back_inserter(preserved_immutable_));
                std::ranges::sort(preserved_immutable_, {}, &Extent::base);
            }
        } catch (...) {
            // A partial reset retires this helper before the new image loads.
            return false;
        }
        clear_ranges_.clear();
        last_read_ = last_fetch_ = 0;
        shared_pages_.clear();
        untracked_shared_pages_.clear();
        tracked_generation_.reset();
        shared_sample_.reset();
        alias_writers_.clear();
        scratch().neighbors.clear();
        pages_.clear();
        trampoline_table_.reset();
        fast_traps_.clear();
        reset_extent_cache();
        extents_.clear();
        stale_count_ = 0;
        canonical_pages_.clear();
        released_since_trim_ = 0;
        canonical_observer_stamp_.reset();
        hot_page_count_ = 0;
        allocations_.fill({});
        last_private_store_ = 0;
        consecutive_private_stores_ = 0;
        has_mapped_data_alias_ = false;
        blocked_low_pages_mask_ = 0;
        exclusive_hints_.clear();
        read_shadows_.clear();
        probed_image_.reset();
        canonical_scan_.reset();
        full_next_.reset();
        range_next_.reset();
        range_end_ = 0;
        shared_next_.reset();
        discard_untracked_ = false;
        descriptor_generation_.reset();
        invalidate_mirrors();
        return true;
    }

    void anonymous_allocation(std::uint32_t base, std::uint64_t end) noexcept override
    {
        allocations_[next_allocation_++ % allocations_.size()] = { base, end };
    }

    void record_changed_page(std::uint32_t base) noexcept override
    {
        if (auto* extent = extent_at(base)) {
            mark_stale(*extent);
            return;
        }
        // AddressSpace keeps tracking VAs after trim, UNMAP and canonical
        // promotion. A hole has no mirror to refresh, and canonical pins
        // have their own observer journal. Shadows are checked independently.
        if (!needs_full_refresh() && pages_.contains(base))
            NativeMemorySession::record_changed_page(base);
    }

    void invalidate_mirrors() noexcept override
    {
        NativeMemorySession::invalidate_mirrors();
        if (!extents_.empty()) {
            stale_count_ = stale_keys_.size() + 1;
            for (auto& extent : extents_)
                extent.stale = true;
        }
    }

    bool mapping_changed(std::uint32_t base, std::uint64_t end) noexcept override
    {
        auto it = extent_lower_bound(base);
        if (it != extents_.begin())
            --it;
        for (; it != extents_.end() && it->base < end; ++it)
            if (it->end() > base)
                mark_stale(*it);
        if (last_read_ >= base && last_read_ < end)
            last_read_ = 0;
        if (last_fetch_ >= base && last_fetch_ < end)
            last_fetch_ = 0;
        if (last_private_store_ >= base && last_private_store_ < end)
            consecutive_private_stores_ = 0;
        for (auto& extent : allocations_)
            if (extent.base < end && extent.end > base)
                extent = {};

        // Large surface mappings can overflow the sparse journal. Validate
        // their mirrors directly instead of walking the whole process.
        if (end - base <= change_capacity * native_page_size || needs_full_refresh())
            return false;
        const auto first = pages_.lower_bound(base);
        if (first != pages_.end() && first->first < end) {
            range_next_ = std::min(range_next_.value_or(first->first), first->first);
            range_end_ = std::max(range_end_, end);
        }
        return true;
    }

    bool has_canonical_page(std::uint32_t base) const noexcept override
    {
        return canonical_pages_.contains(base);
    }

    IdleTrim trim_for_idle(NativeMemoryLease& memory, bool may_hibernate) override
    {
        // Same lock order as CarrierTurn. The metadata lock covers synchronous
        // exchanges. A channel remains active through reply/journal consumption.
        std::unique_lock metadata(session_mutex_, std::try_to_lock);
        if (!metadata || retired || active_carriers || memory.has_running_peer())
            return { 0, false, TrimBlock::Busy };
        if (trim_error_)
            return { 0, false, TrimBlock::DirtyPublication };
        std::unique_lock stopped(vm_quiesce_mutex_, std::try_to_lock);
        if (!stopped || !runner.waiting_for_first_command())
            return { 0, false, TrimBlock::Busy };
        try {
            runner.flush_restores();
            publish_writes(memory);
        } catch (...) {
            // A partial exchange cannot certify a clean image. Preserve the
            // session and report it through the normal runner failure path.
            trim_error_ = std::current_exception();
            return { 0, false, TrimBlock::DirtyPublication };
        }
        if (has_dirty_pages())
            return { 0, false, TrimBlock::DirtyPublication };
        if (may_hibernate && attached_) {
            auto& active = native_memory_census.active_runners;
            auto count = active.load(std::memory_order_relaxed);
            const auto floor = active_floor();
            while (count > floor) {
                if (!active.compare_exchange_weak(count, count - 1, std::memory_order_relaxed))
                    continue;
                attached_ = false;
                retired = true;
                exclusive_hints_.clear();
                // Pins travel with the child even when it is the last slot
                // owner. The reaper releases them before the retirement fence.
                // Charge a conservative fixed helper cost plus private copies.
                // Canonical slots and immutable file extents remain guest-owned.
                std::size_t bytes = 1024 * 1024;
                for (const auto& [base, page] : pages_)
                    bytes += native_page_size * (!page.alias + page.bytes.owned());
                return { bytes, true };
            }
        }
        const auto bytes = trim_stopped();
        if (trim_error_)
            return { bytes, false, TrimBlock::DirtyPublication };
        if (may_hibernate && attached_)
            return { bytes, false, TrimBlock::RunnerFloor };
        return { bytes, false };
    }

    void trim_idle() override
    {
        std::unique_lock stopped(vm_quiesce_mutex_);
        trim_stopped();
    }

    std::size_t trim_stopped()
    {
        std::size_t released = 0;
        runner.trim_idle();
        // Called between leases. No RUN can observe a half-retired range.
        // Retire merge baselines only after publication and acknowledged UNMAP.
        if (!trim_error_ && dirty_pages_.empty()) {
            try {
                trim_clean_mirrors(released);
            } catch (const RunnerResponseError&) {
                // A rejected UNMAP leaves the affected mirror installed.
            } catch (...) {
                // Fail through the normal per-process runner error path.
                trim_error_ = std::current_exception();
            }
        }
        const auto discard = []<typename T>(std::vector<T>& scratch, std::size_t limit) {
            if (scratch.capacity() > limit)
                std::vector<T>().swap(scratch);
        };
        if (dirty_pages_.capacity() > 64)
            dirty_pages_.shrink_to_fit();
        discard(alias_writers_, 64);
        if (!canonical_scan_)
            discard(canonical_changes_, 64);
        discard(scratch().bytes, 32 * 1024);
        discard(scratch().neighbors, ILEMU_A32_MAX_READ_AHEAD);
        released_since_trim_ = 0;
        return released;
    }

    std::size_t mirror_count() const noexcept { return pages_.size(); }

    StopReason refresh(NativeMemoryLease& memory, const auto& checkpoint)
    {
        return refresh(memory, checkpoint, [] { return StopReason::None; });
    }

    StopReason refresh(NativeMemoryLease& memory, const auto& checkpoint, const auto& before_pending)
    {
        // The caller holds both the VM lease (no running peer) and the
        // session mutex. A clean turn never issues a runner VM operation.
        const auto stamps = memory.refresh_stamps();
        const auto sites = memory.fast_trap_sites();
        const bool sync_traps = runner.supports_fast_trampolines() &&
            (sites.size() != fast_traps_.size() || (!sites.empty() &&
                std::memcmp(sites.data(), fast_traps_.data(), sites.size_bytes()) != 0));
        if (!sync_traps && !trim_error_ && !stale_count_ && changed_pages().empty() && !needs_full_refresh() &&
            !full_next_ && !range_next_ && stamps.descriptor && stamps.descriptor == descriptor_generation_ &&
            !canonical_scan_ && (canonical_pages_.empty() ||
                (stamps.canonical && stamps.canonical == canonical_observer_stamp_)) &&
            !shared_next_ && !discard_untracked_ && untracked_shared_pages_.empty() &&
            (shared_pages_.empty() || (stamps.tracked && tracked_generation_)) &&
            (!hot_page_count_ || canonical_pages_.size() == canonical_page_limit) &&
            released_since_trim_ < 32 &&
            dirty_pages_.capacity() >= pages_.size() &&
            (!has_mapped_data_alias_ || alias_writers_.capacity() >= pages_.size()) &&
            (read_shadows_.empty() || std::ranges::all_of(read_shadows_, [&](const auto& shadow) {
                return memory.is_page_current(shadow.first, shadow.second);
            }))) {
            if (shared_pages_.empty()) {
                tracked_generation_.reset();
                return StopReason::None;
            }
            if (stamps.tracked == tracked_generation_)
                return StopReason::None;
            // The aggregate token covers all processes. Resolve a short
            // delta under the existing lease before stopping the VM. The
            // first actual refresh still observes the setup checkpoint.
            std::unique_lock stopped(vm_quiesce_mutex_, std::defer_lock);
            return refresh_shared_pages(memory, [&] {
                if (stopped.owns_lock())
                    return checkpoint();
                if (const auto reason = before_pending(); reason != StopReason::None)
                    return reason;
                stopped.lock();
                return StopReason::None;
            }, stamps.tracked);
        }

        if (const auto reason = before_pending(); reason != StopReason::None)
            return reason;
        std::unique_lock stopped(vm_quiesce_mutex_);
        if (sync_traps) {
            static_assert(sizeof(NativeFastTrapSite) == sizeof(IlemuA32FastTrapSpec));
            static_assert(std::size(native_fast_trap_signatures) == ILEMU_A32_TRAMP_COUNT);
            std::array<IlemuA32FastTrapSpec, ILEMU_A32_TRAMP_COUNT> specs;
            if (sites.size() > specs.size())
                throw std::runtime_error("too many native-a32 fast traps");
            for (std::size_t i = 0; i < sites.size(); ++i) {
                const auto& site = sites[i];
                if (site.kind >= specs.size() || (site.address & 3U))
                    throw std::runtime_error("invalid native-a32 fast trap");
                specs[i] = { site.address, site.kind, site.svc_offset, site.tail_offset, 0 };
            }
            // An already mapped RX page can still have current backing
            // generations when only its trampoline overlay has changed.
            for (const auto& old : fast_traps_)
                if (std::ranges::find(sites, old) == sites.end())
                    revoke_trap_page(page_base(old.address));
            for (const auto& site : sites)
                if (std::ranges::find(fast_traps_, site) == fast_traps_.end())
                    revoke_trap_page(page_base(site.address));
            trampoline_table_ = runner.set_fast_traps(std::span(specs).first(sites.size()));
            fast_traps_.assign(sites.begin(), sites.end());
        }
        const auto reason = refresh_pending(memory, checkpoint, stamps);
        if (reason == StopReason::None)
            refresh_read_shadows(memory);
        return reason;
    }

private:
    // Erase only the ranges acknowledged by this exchange. Work backwards
    // so trimming a large sorted vector does not shift the surviving prefix.
    void unmap_extents(std::vector<Extent>& extents, std::size_t first, std::size_t end)
    {
        std::array<IlemuA32Range, RunnerClient::vm_batch_size> batch;
        while (first < end) {
            const auto count = std::min(end - first, batch.size());
            const auto start = end - count;
            for (std::size_t i = 0; i < count; ++i) {
                const auto& extent = extents[start + i];
                batch[i] = { extent.base, extent.size, 0 };
            }
            runner.unmap_ranges(std::span(batch).first(count));
            extents.erase(extents.begin() + static_cast<std::ptrdiff_t>(start),
                extents.begin() + static_cast<std::ptrdiff_t>(end));
            end = start;
        }
    }

    void trim_extents(std::vector<Extent>& extents, std::size_t keep)
    {
        unmap_extents(extents, keep, extents.size());
    }

    static void drop_prefix(NativeMemoryLease::ImmutableExtent& extent, std::uint32_t skip)
    {
        const auto* bytes = extent.bytes.get() + skip;
        extent.bytes = { std::move(extent.bytes), bytes };
        extent.offset_pages += skip / ILEMU_A32_PAGE_SIZE;
        extent.base += skip;
        extent.size -= skip;
    }

    bool map_immutable(Extent& extent, std::uint32_t base)
    {
        if (runner.map_immutable(extent))
            return true;
        // A private runner VMA in the other half must not demote the
        // demand window to copied mirrors. MAP_IMMUTABLE rolls back the
        // complete prefix on failure and the descriptor is still pinned.
        constexpr auto mask = ILEMU_A32_MAX_RANGE - 1U;
        const auto first = std::max(extent.base, base & ~mask);
        const auto end = std::min(extent.end(), std::uint64_t { base | mask } + 1);
        if (end - first == extent.size)
            return false;
        if (first != extent.base)
            drop_prefix(extent, first - extent.base);
        extent.size = static_cast<std::uint32_t>(end - first);
        return runner.map_immutable(extent);
    }

    // Keep both neighboring mappings and their original file pins. Used
    // for first-write COW and for traps discovered after MAP_IMMUTABLE.
    void unmap_extent_page(std::vector<Extent>& ranges, Extent* extent, std::uint32_t base)
    {
        const auto index = extent - ranges.data();
        const auto prefix = base - extent->base;
        const auto skip = prefix + ILEMU_A32_PAGE_SIZE;
        const bool split = prefix && skip < extent->size;
        reset_extent_cache();
        // Allocate before UNMAP, but leave the interval intact on rejection.
        if (split && ranges.size() == ranges.capacity()) {
            ranges.reserve(ranges.size() * 2);
            extent = ranges.data() + index;
        }
        runner.unmap(base);
        if (extent->size == ILEMU_A32_PAGE_SIZE) {
            ranges.erase(ranges.begin() + index);
            return;
        }
        if (!prefix || split) {
            auto tail = *extent;
            drop_prefix(tail, skip);
            if (tail.stale && &ranges == &extents_)
                stale_count_ = stale_keys_.size() + 1;
            if (!prefix) {
                *extent = std::move(tail);
                return;
            }
            ranges.insert(ranges.begin() + index + 1, std::move(tail));
        }
        extent->size = prefix;
    }

    void revoke_trap_page(std::uint32_t base)
    {
        if (auto* extent = extent_at(base)) {
            unmap_extent_page(extents_, extent, base);
        } else if (auto old = first_preserved_after(base);
                   old != preserved_immutable_.end() && old->base <= base) {
            unmap_extent_page(preserved_immutable_, &*old, base);
        } else if (auto page = pages_.find(base); page &&
                   page->second.permissions == (ILEMU_A32_READ | ILEMU_A32_EXEC) &&
                   !page->second.shared_storage) {
            runner.unmap(base);
            erase_shared_page(page);
            pages_.erase(page);
        }
    }

    bool clip_trap_pages(std::uint32_t base, NativeMemoryLease::ImmutableExtent& offer) const
    {
        if (!(offer.permissions & ILEMU_A32_EXEC))
            return true;
        for (const auto& site : fast_traps_) {
            const auto page = page_base(site.address);
            if (page - offer.base >= offer.size)
                continue;
            if (page == base)
                return false;
            if (page > base) {
                offer.size = page - offer.base;
            } else {
                drop_prefix(offer, page + ILEMU_A32_PAGE_SIZE - offer.base);
            }
        }
        return true;
    }

    void patch_fast_traps(std::uint32_t base, NativePage& page) const
    {
        if (!trampoline_table_ || page.permissions != (ILEMU_A32_READ | ILEMU_A32_EXEC) ||
            page.shared_storage)
            return;
        for (const auto& site : fast_traps_) {
            if (page_base(site.address) != base)
                continue;
            auto stub = std::span(page.bytes).subspan(site.address - base);
            const auto* signature = match_native_fast_trap(site.kind, stub);
            if (!signature || signature->svc_offset != site.svc_offset ||
                signature->tail_offset != site.tail_offset || !trampoline_table_->entry_pc[site.kind])
                continue;
            // Only this session's copy contains the runner's relocated entry.
            const std::uint32_t patch[] { 0xe51ff004U, trampoline_table_->entry_pc[site.kind] };
            std::memcpy(stub.data(), patch, sizeof(patch));
            page.immutable_image.reset();
        }
    }

    StopReason refresh_pending(NativeMemoryLease& memory, const auto& checkpoint,
        const NativeMemoryLease::RefreshStamps& stamps)
    {
        if (trim_error_)
            std::rethrow_exception(trim_error_);
        // Restore journal capacity after an idle trim before any guest store.
        dirty_pages_.reserve(pages_.size());
        if (has_mapped_data_alias_)
            alias_writers_.reserve(pages_.size());
        // Every admitted turn advances at least one chunk. Yield only between
        // completed exchanges, never with an UNMAP or its rebuild outstanding.
        bool advanced = false;
        const auto before_chunk = [&] {
            return std::exchange(advanced, true) ? checkpoint() : StopReason::None;
        };
        if (stale_count_) {
            // Keep the keys until every command succeeds. A checkpoint can
            // resume with already-erased keys or newly invalidated neighbours.
            const bool scan = stale_count_ > stale_keys_.size();
            std::size_t cursor = 0;
            auto it = extents_.begin();
            for (;;) {
                if (scan) {
                    while (it != extents_.end() && !it->stale)
                        ++it;
                    if (it == extents_.end())
                        break;
                } else {
                    if (cursor == stale_count_)
                        break;
                    const auto key = stale_keys_[cursor++];
                    it = extent_lower_bound(key);
                    if (it == extents_.end() || it->base != key || !it->stale)
                        continue;
                }
                if (const auto reason = before_chunk(); reason != StopReason::None)
                    return reason;
                // A broad VM notification may leave the exact immutable
                // view, permissions and all resident overrides unchanged.
                const auto current = [&](Extent& extent) {
                    if (!extent.bytes || !memory.match_preserved_immutable(extent.base,
                            extent.size, static_cast<std::uint8_t>(extent.permissions), extent.bytes.get()))
                        return false;
                    extent.stale = false;
                    return true;
                };
                if (current(*it)) {
                    ++it;
                    continue;
                }
                std::array<IlemuA32Range, refresh_chunk> ranges;
                std::size_t count = 1;
                ranges[0] = { it->base, it->size, 0 };
                auto end = std::next(it);
                auto stop = StopReason::None;
                while (end != extents_.end() && end->stale) {
                    auto& last = ranges[count - 1];
                    const bool merge = last.address + last.size == end->base &&
                        end->size <= runner.immutable_limit() - last.size;
                    if (!merge && (count == ranges.size() || (stop = before_chunk()) != StopReason::None))
                        break;
                    if (current(*end))
                        break;
                    if (merge)
                        last.size += end->size;
                    else
                        ranges[count++] = { end->base, end->size, 0 };
                    ++end;
                }
                runner.unmap_ranges(std::span(ranges).first(count));
                reset_extent_cache();
                it = extents_.erase(it, end);
                if (stop != StopReason::None)
                    return stop;
            }
            stale_count_ = 0;
        }
        if (!canonical_pages_.empty()) {
            const auto stamp = stamps.canonical;
            while (canonical_scan_ || (!canonical_pages_.empty() &&
                       (!stamp || stamp != canonical_observer_stamp_))) {
                if (const auto reason = before_chunk(); reason != StopReason::None)
                    return reason;
                if (!canonical_scan_) {
                    // canonical_changes consumes a lease-local journal. Keep
                    // our own copy until this pass and any newer delta finish.
                    const auto changes = memory.canonical_changes(canonical_observer_stamp_);
                    canonical_scan_.emplace(CanonicalScan { stamp, changes ? 0 : canonical_pages_.size(), changes.has_value() });
                    if (changes)
                        canonical_changes_.assign(changes->begin(), changes->end());
                }
                refresh_canonical_chunk(memory);
            }
        }
        if (released_since_trim_ >= 32) {
            memory.reclaim_canonical_storage();
            released_since_trim_ = 0;
        }

        const auto descriptor = stamps.descriptor;
        if (needs_full_refresh() || descriptor != descriptor_generation_ ||
            (!descriptor && !full_next_)) {
            // Open a fresh journal BEFORE yielding the lease. Changes behind
            // the cursor must be replayed, and overflow starts a new full pass.
            validate_mirrors();
            range_next_.reset();
            range_end_ = 0;
            full_next_ = 0;
            descriptor_generation_ = descriptor;
        }
        while (full_next_) {
            if (const auto reason = before_chunk(); reason != StopReason::None)
                return reason;
            auto page = pages_.lower_bound(*full_next_);
            // A lease without sparse invalidation cannot certify a prefix
            // across turns. Drop those snapshots and fault them in on demand.
            refresh_range(memory, page, std::uint64_t { 1 } << 32U, !descriptor);
            if (page == pages_.end())
                full_next_.reset();
            else
                full_next_ = page->first;
        }
        // A new mapping behind the cursor rewinds it on the next lease.
        // Keep keys across checkpoints, never iterators into the mirror map.
        while (range_next_) {
            if (const auto reason = before_chunk(); reason != StopReason::None)
                return reason;
            auto page = pages_.lower_bound(*range_next_);
            refresh_range(memory, page, range_end_);
            if (page == pages_.end() || page->first >= range_end_) {
                range_next_.reset();
                range_end_ = 0;
            } else {
                range_next_ = page->first;
            }
        }
        while (!changed_pages().empty()) {
            if (const auto reason = before_chunk(); reason != StopReason::None)
                return reason;
            const auto changed = changed_pages();
            if (changed.size() == 1) {
                const auto base = changed.front();
                refresh_one(memory, pages_.find(base));
                acknowledge_page(base);
            } else if (const auto reason = refresh_changes(memory, changed, before_chunk);
                       reason != StopReason::None) {
                return reason;
            }
        }

        // Validate physical publications after local changes, including
        // tokens attached to private file pages before their first COW.
        if (!shared_pages_.empty()) {
            if (const auto reason = refresh_shared_pages(memory, before_chunk, stamps.tracked);
                reason != StopReason::None)
                return reason;
        } else {
            shared_next_.reset();
            discard_untracked_ = false;
            tracked_generation_.reset();
        }
        // Promotion is optional. Bound its work independently of how many
        // dirty pages were published during the preceding execution window.
        for (unsigned attempts = 0; attempts < 2 && hot_page_count_ &&
             canonical_pages_.size() < canonical_page_limit; ++attempts) {
            if (const auto reason = before_chunk(); reason != StopReason::None)
                return reason;
            promote_canonical_page(memory, hot_pages_[--hot_page_count_]);
        }
        return StopReason::None;
    }

    // acknowledge_page searches the entire journal. Drain a burst once,
    // coalescing duplicate notifications and adjacent VAs even if the
    // writer visited them out of order. A new journal receives changes
    // made by the lease itself while refreshing the detached batch.
    StopReason refresh_changes(NativeMemoryLease& memory, std::span<const std::uint32_t> changed,
        const auto& before_chunk)
    {
        std::array<std::uint32_t, change_capacity> storage;
        std::ranges::copy(changed, storage.begin());
        auto keys = std::span(storage).first(changed.size());
        if (!std::ranges::is_sorted(keys))
            std::ranges::sort(keys);
        keys = keys.first(static_cast<std::size_t>(std::ranges::unique(keys).begin() - keys.begin()));
        validate_mirrors();
        struct Restore {
            RunnerSession& session;
            std::span<std::uint32_t>& pending;
            ~Restore()
            {
                // On a checkpoint or exception retain every unconfirmed VA.
                for (const auto base : pending)
                    session.record_changed_page(base);
            }
        } restore { *this, keys };
        while (!keys.empty()) {
            keys = keys.subspan(refresh_adjacent(memory, keys));
            if (!keys.empty()) {
                if (const auto reason = before_chunk(); reason != StopReason::None)
                    return reason;
            }
        }
        return StopReason::None;
    }

    std::size_t refresh_adjacent(NativeMemoryLease& memory, std::span<const std::uint32_t> keys)
    {
        const auto base = keys.front();
        std::size_t count = 1;
        while (count < keys.size() && count < refresh_chunk &&
               keys[count] == base + count * native_page_size)
            ++count;
        if (count == 1) {
            refresh_one(memory, pages_.find(base));
        } else {
            auto page = pages_.lower_bound(base);
            refresh_range(memory, page, std::uint64_t { base } + count * native_page_size);
        }
        return count;
    }

public:
    void probe_image(std::optional<std::uint32_t> address, bool retry_initial_collision = false)
    {
        if (!address)
            return;
        const auto base = page_base(*address);
        if (probed_image_ == base)
            return;
        unmap_preserved_for_probe(base, native_page_size);
        if (!pages_.contains(base) && !extent_at(base) && !has_canonical_page(base) && !requires_assist(base)) {
            bool mapping_probe = true;
            try {
                const bool mapped = map(base, ILEMU_A32_READ | ILEMU_A32_EXEC);
                mapping_probe = false;
                if (mapped)
                    runner.unmap(base);
            } catch (const RunnerResponseError& error) {
                auto message = std::string("native-a32 main image preflight: ") + error.what();
                if (mapping_probe && retry_initial_collision && error.code().value() == EEXIST)
                    throw InitialImageCollision(std::move(message));
                throw std::runtime_error(std::move(message));
            } catch (const std::exception& error) {
                throw std::runtime_error(
                    std::string("native-a32 main image preflight: ") + error.what());
            }
        }
        probed_image_ = base;
    }

    [[nodiscard]] std::uint64_t blocked_low_pages_mask() const noexcept
    {
        return blocked_low_pages_mask_;
    }

    bool requires_assist(std::uint32_t address) const
    {
        return (blocked_low_pages_mask_ & low_page_bit(address)) != 0;
    }

    void refresh_read_shadows(NativeMemoryLease& memory)
    {
        for (auto page = read_shadows_.begin(); page != read_shadows_.end();) {
            if (memory.is_page_current(page->first, page->second)) {
                ++page;
                continue;
            }
            // Never issue another RUN if we cannot retire stale data.
            runner.revoke_read_shadow(page->first);
            page = read_shadows_.erase(page);
        }
    }

    bool prepare_read_shadow(NativeMemoryLease& memory,
        const IlemuA32RunResult& fault, const CpuThreadState& thread)
    {
        if (!read_shadow_enabled_ || fault.signal_number != SIGSEGV ||
            fault.fault_access != ILEMU_A32_ACCESS_READ ||
            fault.exception_pc != thread.registers[15] ||
            !requires_assist(fault.fault_address))
            return false;
        const auto base = page_base(fault.fault_address);
        if (read_shadows_.contains(base))
            return false;

        const auto pc = thread.registers[15];
        const bool thumb = (thread.cpsr & 0x20U) != 0;
        if (pc < low_address_limit || (pc & (thumb ? 1U : 3U)) != 0)
            return false;
        auto bytes = extent_code(page_base(pc));
        if (!bytes) {
            const auto code = pages_.find(page_base(pc));
            if (code == pages_.end() || code->second.dirty ||
                (code->second.permissions & (ILEMU_A32_READ | ILEMU_A32_EXEC)) !=
                    (ILEMU_A32_READ | ILEMU_A32_EXEC))
                return false;
            bytes = code->second.bytes.view();
        }
        std::uint32_t opcode = 0;
        const auto offset = pc - page_base(pc);
        if (offset <= native_page_size - 4U) {
            opcode = arm_word(*bytes, offset);
        } else {
            // Only a narrow Thumb load can be serviced at the last halfword.
            opcode = std::to_integer<unsigned>((*bytes)[offset]) |
                     (std::to_integer<unsigned>((*bytes)[offset + 1U]) << 8U);
            if (shadow_wide_load(static_cast<std::uint16_t>(opcode)))
                return false;
        }
        ReadShadowLoad load;
        if (!shadow_decode(opcode, thread.registers.data(), thread.cpsr, fault.fault_address, &load))
            return false;

        auto canonical = memory.snapshot_page(fault.fault_address, NativeAccess::Read);
        if (!canonical.page || canonical.fault || canonical.incompatibility ||
            (canonical.page->permissions & ILEMU_A32_READ) == 0 ||
            !canonical.page->private_read_safe)
            return false;
        // Allocate before installing. No successfully authorized helper slot
        // can outlive the parent's validation record.
        const auto pending = read_shadows_.emplace(base, std::move(*canonical.page)).first;
        if (!runner.install_read_shadow(base, pending->second.bytes)) {
            read_shadows_.erase(pending);
            read_shadow_enabled_ = false;
            return false;
        }
        return true;
    }

    // Valid under the current lease until the next mapping edit. In
    // particular, never retain this across a carrier handoff or a repair.
    struct PageLookup {
        MirrorPageMap::iterator mirror;
        Extent* extent;
        bool canonical;

        bool permits(NativeAccess access) const noexcept
        {
            if (mirror)
                return (mirror->second.permissions & unsigned(access)) != 0;
            if (extent)
                return !extent->stale && (extent->permissions & unsigned(access)) != 0;
            return canonical && access != NativeAccess::Execute;
        }

        bool write_granted() const noexcept
        {
            return canonical || (mirror && mirror->second.dirty &&
                (mirror->second.permissions & ILEMU_A32_WRITE));
        }
    };

    PageLookup lookup_page(std::uint32_t address, NativeAccess access)
    {
        const auto base = page_base(address);
        // Instruction fetch typically stays in an immutable extent. A
        // data fault usually hits a mirror or an unmapped gap instead.
        if (access == NativeAccess::Execute) {
            if (auto* extent = extent_at(address))
                return { pages_.end(), extent, false };
        }
        const auto page = pages_.find(base);
        if (page)
            return { page, nullptr, false };
        if (access != NativeAccess::Execute) {
            if (auto* extent = extent_at(address))
                return { page, extent, false };
        }
        return { page, nullptr, has_canonical_page(base) };
    }

    bool permits(std::uint32_t address, NativeAccess access)
    {
        return lookup_page(address, access).permits(access);
    }

    std::optional<std::uint32_t> arm_instruction_at(std::uint32_t pc)
    {
        if ((pc & 3U) != 0)
            return {};
        const auto base = page_base(pc);
        if (auto bytes = extent_code(base))
            return arm_word(*bytes, pc - base);
        const auto page = pages_.find(base);
        if (page == pages_.end() || (page->second.permissions & ILEMU_A32_EXEC) == 0)
            return {};
        if (page->second.dirty)
            return arm_word(runner.pull(base), pc - base);
        return arm_word(page->second.bytes.view(), pc - base);
    }

    struct RetryAfterPeers {};

    // Stopping RUN alone is insufficient. A returning carrier still owns its
    // journal until it reacquires the memory gate and session metadata. Yield
    // both to let the last carrier publish before retrying the instruction.
    void require_settled_writes(const NativeMemoryLease& memory)
    {
        if (memory.has_running_peer()) {
            runner.interrupt_all();
            throw RetryAfterPeers {};
        }
    }

    std::optional<MemoryFault> load(NativeMemoryLease& memory,
        std::uint32_t address, NativeAccess access, FaultRepair* repair = nullptr)
    {
        return load(memory, address, access, lookup_page(address, access), repair).fault;
    }

    // Only an installed mirror needs post-fault grant or exclusive handling.
    // A staged repair, canonical mapping or immutable extent has no such entry.
    struct LoadResult {
        std::optional<MemoryFault> fault;
        MirrorPageMap::iterator mirror {};
        bool restored = false;
    };

    LoadResult load(NativeMemoryLease& memory,
        std::uint32_t address, NativeAccess access, const PageLookup& lookup, FaultRepair* repair = nullptr)
    {
        const auto base = page_base(address);
        if (auto old = first_preserved_after(base);
            old != preserved_immutable_.end() && old->base <= base) {
            const auto bit = unsigned(access);
            if ((old->permissions & bit) == bit &&
                memory.match_preserved_immutable(old->base, old->size,
                    static_cast<std::uint8_t>(old->permissions), old->bytes.get())) {
                reset_extent_cache();
                auto restored = extents_.insert(extent_lower_bound(old->base), std::move(*old));
                preserved_immutable_.erase(old);
                restored->stale = false;
                runner.restore_immutable({ restored->base, restored->size, restored->permissions });
                extents_mru_[0] = &*restored;
                return { {}, {}, true };
            }
            runner.unmap(old->base, old->size);
            preserved_immutable_.erase(old);
        }
        // Publish any stores before reloading this page for a new access.
        const auto existing = lookup.mirror;
        if (existing && access != NativeAccess::Write && !existing->second.dirty &&
            (existing->second.permissions & unsigned(access)) && memory.is_page_current(base, existing->second)) {
            acknowledge_page(base);
            return { {}, existing };
        }
        if (existing != pages_.end() && existing->second.dirty) {
            require_settled_writes(memory);
            if (existing->second.alias) {
                publish_writes(memory);
            } else {
                std::erase(dirty_pages_, existing);
                if (auto error = publish_page(memory, existing))
                    std::rethrow_exception(error);
            }
        }
        if (existing == pages_.end() && runner.supports_immutable() &&
            access != NativeAccess::Write && !lookup.canonical) {
            if (const auto* current = lookup.extent) {
                if (!current->stale && (current->permissions & unsigned(access)))
                    return {};
            } else if (auto offer = memory.immutable_extent(base, access,
                           memory.has_running_peer() ? ILEMU_A32_MAX_RANGE : runner.immutable_limit());
                       offer && clip_trap_pages(base, *offer)) {
                // A prior COW split or a demand mirror can occupy part of
                // a newly eligible window. Map only the hole containing
                // the miss. An unknown runner collision still falls back.
                auto it = extent_lower_bound(base);
                auto first = offer->base;
                auto end = first + offer->size;
                if (it != extents_.begin())
                    first = std::max(first, static_cast<std::uint32_t>(std::prev(it)->end()));
                if (it != extents_.end())
                    end = std::min(end, it->base);
                if (pages_.size()) {
                    auto occupied = pages_.lower_bound(first);
                    while (occupied && occupied->first < base) {
                        first = occupied->first + ILEMU_A32_PAGE_SIZE;
                        ++occupied;
                    }
                    if (occupied)
                        end = std::min(end, occupied->first);
                }
                if (const auto skip = first - offer->base)
                    drop_prefix(*offer, skip);
                offer->size = end - first;
                reset_extent_cache();
                unmap_preserved_for_probe(first, offer->size);
                it = extents_.insert(it, Extent { std::move(*offer) });
                if (map_immutable(*it, base)) {
                    // SCM_RIGHTS has transferred the file. Keep the byte
                    // view, but don't turn session extents into FD pins.
                    if (it->descriptor_pin) {
                        it->descriptor_pin.reset();
                        it->descriptor = -1;
                    }
                    extents_mru_[0] = &*it;
                    return {};
                }
                extents_.erase(it);
            }
        }
        if (access == NativeAccess::Write && lookup.extent)
            unmap_extent_page(extents_, lookup.extent, base);
        const bool upgrade = existing != pages_.end() && repair && access == NativeAccess::Write &&
            existing->second.permissions == ILEMU_A32_READ && !existing->second.alias;
        // Only a current, non-reflected private source can certify that the
        // store fault detached identical bytes under this lease.
        const bool unchanged = upgrade && !existing->second.shared_storage &&
            !existing->second.external_write_token && memory.is_page_current(base, existing->second);
        auto result = memory.snapshot_page(address, access);
        if (result.incompatibility)
            throw std::runtime_error(
                std::string("native-a32 memory: ") + result.incompatibility);
        if (result.fault)
            return { result.fault };
        if (lookup.canonical)
            throw std::logic_error("native-a32 canonical mapping changed during a lease");
        if (!result.page)
            throw std::runtime_error("native-a32 cannot mirror this guest page");
        if ((result.page->permissions & unsigned(access)) == 0)
            throw std::runtime_error("native-a32 memory source returned a page without the requested access");

        if (existing != pages_.end()) {
            const bool grant = upgrade && result.page->private_write_safe;
            replace(memory, existing, std::move(*result.page), grant && unchanged, grant);
            acknowledge_page(base);
            return { {}, existing };
        }
        patch_fast_traps(base, *result.page);
        auto alias = result.page->shared_storage ? ensure_data_alias(memory, base, *result.page) : nullptr;
        // Acknowledging a hardware write must not have to allocate. Reserve
        // enough journal slots before presenting another page to the helper.
        if (dirty_pages_.capacity() == pages_.size())
            dirty_pages_.reserve(std::max(std::size_t { 16 }, pages_.size() * 2));
        if (alias && alias_writers_.capacity() < pages_.size() + 1)
            alias_writers_.reserve(std::max(std::size_t { 16 }, (pages_.size() + 1) * 2));
        // An actual store has already faulted. For a new RW mirror the
        // snapshot and alias check authorize the same permission we would
        // otherwise request immediately after MAP. Journal it either way.
        const bool grant_write = access == NativeAccess::Write &&
            result.page->permissions == (ILEMU_A32_READ | ILEMU_A32_WRITE);
        // A store miss proves demand. Reserve a quarter of the slots for
        // written mirrors and exclusive retries. Only a fresh lease offer
        // can authorize the mapping.
        if (grant_write && result.page->private_write_safe && !alias &&
            !result.page->shared_storage && base >= low_address_limit &&
            runner.supports_canonical_pages() &&
            canonical_pages_.size() + hot_page_count_ < direct_page_limit) {
            if (try_anonymous_range(memory, base, repair) ||
                promote_canonical_page(memory, base, Promotion::Initial, repair)) {
                // An immediately rejected offer rebuilds an armed mirror.
                // It still needs the normal first-write / STREX handling.
                return { {}, repair && repair->command.operation ? pages_.end() : pages_.find(base) };
            }
        }
        const auto access_mode = mirror_access(*result.page, alias);
        const auto permissions = grant_write ? access_mode.granted : access_mode.armed;
        const bool code = access != NativeAccess::Write && !result.page->shared_storage &&
            permissions == (ILEMU_A32_READ | ILEMU_A32_EXEC);
        const bool data = access == NativeAccess::Read &&
            ((permissions == ILEMU_A32_READ &&
                 (!result.page->shared_storage || result.page->external_write_token)) ||
                access_mode.guarded());
        if ((code || data) && base >= low_address_limit && !alias &&
            try_read_ahead(memory, base, *result.page, permissions, repair))
            return {};
        // The covering preserved extent was already handled above. An
        // alias supplies its own bytes and needs no zero-page scan.
        const bool needs_data = !alias && !is_zero_page(result.page->bytes);
        // Fold the first private store into the retry. Only a single RW/NX
        // page with a negotiated private grant can join the dirty journal.
        const bool private_store = grant_write && result.page->private_write_safe &&
            !alias && runner.supports_private_write_repair();
        // An unaliased, token-backed read uses the same snapshot and
        // shared-page index as a range repair. Never grant a shared store.
        const bool shared_read = data && result.page->shared_storage && !alias &&
            result.page->external_write_token &&
            (permissions == ILEMU_A32_READ || runner.supports_tracked_read_repair());
        const bool private_repair = !result.page->shared_storage &&
            (private_store || (access != NativeAccess::Write && !(permissions & ILEMU_A32_WRITE)));
        if (repair && runner.supports_run_repair() && base >= low_address_limit &&
            (shared_read || private_repair)) {
            repair->command = { needs_data ? ILEMU_A32_REPAIR_MAP_DATA : ILEMU_A32_REPAIR_MAP_ZERO,
                base, permissions };
            repair->mapping.emplace(std::move(*result.page));
            if (needs_data) {
                if (repair->mapping->bytes.retained()) {
                    repair->command.data = repair->mapping->bytes.view();
                } else {
                    // Baseline-free repairs borrow scratch until the retry.
                    auto& bytes = scratch().bytes;
                    bytes.assign(result.page->bytes.begin(), result.page->bytes.end());
                    repair->command.data = bytes;
                }
            }
            return {};
        }
        if (alias) {
            runner.map_data_alias(base, alias->fd);
            if (grant_write)
                runner.protect(base, permissions);
        } else if (needs_data && base >= low_address_limit) {
            runner.map_and_push(base, permissions, result.page->bytes);
        } else {
            // A low mapping can be refused while its address space continues
            // with software assistance, so only send data after it succeeds.
            if (!map(base, permissions))
                return {};
            if (needs_data)
                runner.push(base, result.page->bytes);
        }
        const auto page = pages_.emplace(base,
            MirrorPage { std::move(*result.page), std::move(alias) }).first;
        update_shared_page(page);
        if (grant_write)
            record_dirty(page);
        acknowledge_page(base);
        return { {}, page };
    }

    bool permit_write(std::uint32_t address, WriteGuard guard, FaultRepair* repair = nullptr)
    {
        return permit_write(pages_.find(page_base(address)), guard, repair);
    }

    bool permit_write(MirrorPageMap::iterator page, WriteGuard guard, FaultRepair* repair)
    {
        if (page == pages_.end() || (page->second.permissions & ILEMU_A32_WRITE) == 0 ||
            page->second.dirty)
            return false;
        const auto base = page->first;
        if (guard == WriteGuard::PrivateSwap &&
            (!page->second.private_write_safe || page->second.shared_storage || page->second.alias ||
                page->second.permissions != (ILEMU_A32_READ | ILEMU_A32_WRITE)))
            return false;
        // The first hardware store traps on the read-only mirror. Leave the
        // page writable across internal retries and rearm at the next boundary.
        const auto mode = mirror_access(page->second);
        const auto permissions = mode.granted;
        if (repair && runner.supports_run_repair() && base >= low_address_limit &&
            permissions != page->second.permissions) {
            repair->command = { ILEMU_A32_REPAIR_PROTECT, base, permissions };
            repair->grant = page;
            return true;
        }
        runner.protect(base, permissions);
        page->second.concurrent_grant = active_carriers > 1 && mode.guarded();
        record_dirty(page);
        ++mapping_epoch;
        return true;
    }

    RunnerClient::RunOutcome run(const CpuThreadState& thread, std::uint32_t timeout_ms,
        FaultRepair& repair, SvcBatch* svc_batch = nullptr,
        RegisterCallBatch* calls = nullptr, std::chrono::steady_clock::time_point sampled_at = {})
    {
        if (!repair.command.operation) {
            // An empty journal still requests inline promotion. Reuse its
            // zeroed page list across clean RUNs.
            static constexpr std::optional<RunnerClient::InlineRequest> clean {
                RunnerClient::InlineRequest { .all_eligible = true } };
            if (dirty_pages_.empty())
                return runner.run(thread, timeout_ms, clean, nullptr, svc_batch, calls, sampled_at);
            return runner.run(thread, timeout_ms, inline_request(), nullptr, svc_batch, calls, sampled_at);
        }
        const auto base = repair.command.base;
        if (repair.command.operation == ILEMU_A32_REPAIR_MAP_RANGE) {
            const auto count = repair.command.count;
            auto& neighbors = scratch().neighbors;
            const auto complete = [&] {
                auto& last = (repair.command.permissions & ILEMU_A32_EXEC) ? last_fetch_ : last_read_;
                last = base + (count - 1) * ILEMU_A32_PAGE_SIZE;
                for (unsigned i = 0; i < count; ++i)
                    acknowledge_page(base + i * ILEMU_A32_PAGE_SIZE);
                repair.mapping.reset();
                repair.command = {};
            };
            // Establish all records before RUN. On a confirmed rejection
            // retain only the demand snapshot for a single-page retry.
            update_shared_page(pages_.emplace(base, std::move(*repair.mapping)).first);
            for (unsigned i = 1; i < count; ++i)
                update_shared_page(pages_.emplace(base + i * ILEMU_A32_PAGE_SIZE,
                    std::move(neighbors[i - 1])).first);
            try {
                auto outcome = runner.run(thread, timeout_ms, inline_request(), &repair.command, nullptr, nullptr, sampled_at);
                complete();
                return outcome;
            } catch (const RunnerResponseError&) {
                if (repair.command.applied) {
                    complete();
                    throw;
                }
                for (unsigned i = 0; i < count; ++i) {
                    const auto page = pages_.find(base + i * ILEMU_A32_PAGE_SIZE);
                    erase_shared_page(page);
                    if (!i)
                        repair.mapping.emplace(std::move(page->second));
                    pages_.erase(page);
                }
                repair.command = { ILEMU_A32_REPAIR_MAP_DATA, base, repair.command.permissions,
                    repair.command.data.first(native_page_size) };
            } catch (...) {
                runner.retire();
                throw;
            }
        }
        if (repair.range) {
            const auto count = repair.command.count;
            install_range(std::span(repair.range->pages).first(count));
            try {
                auto outcome = runner.run(thread, timeout_ms, inline_request(), &repair.command, nullptr, nullptr, sampled_at);
                acknowledge_range(base, count);
                repair.range.reset();
                repair.command = {};
                return outcome;
            } catch (const RunnerResponseError&) {
                if (repair.command.applied) {
                    acknowledge_range(base, count);
                    repair.range.reset();
                    repair.command = {};
                    throw;
                }
                // The outer error confirms no guest entry and a closed FD.
                // Retry with the same demand-only mirror as standalone MAP.
                reject_range(*repair.range->memory, base, count);
                repair.range.reset();
                repair.command = {};
                return runner.run(thread, timeout_ms, inline_request());
            } catch (...) {
                // An ambiguous exchange may still hold the descriptor or
                // have installed the mapping. Retire before dropping pins.
                runner.retire();
                throw;
            }
        }
        const bool mapping = repair.mapping.has_value();
        MirrorPageMap::iterator page;
        if (mapping) {
            // Establish the parent record before a guarded RUN can report a
            // store to the new page. The lease keeps the snapshot current.
            page = pages_.emplace(base, std::move(*repair.mapping)).first;
            update_shared_page(page);
        } else {
            page = repair.grant;
        }
        // Include both first-store mappings and protection grants in the
        // inline request. An outer refusal confirms that neither ran.
        const bool writable = (repair.command.permissions & ILEMU_A32_WRITE) != 0;
        if (writable)
            record_dirty(page);
        try {
            auto outcome = runner.run(thread, timeout_ms, inline_request(), &repair.command, nullptr, nullptr, sampled_at);
            if (mapping)
                acknowledge_page(base);
            repair.command = {};
            repair.mapping.reset();
            return outcome;
        } catch (const RunnerResponseError&) {
            if (!repair.command.applied) {
                if (writable) {
                    dirty_pages_.pop_back();
                    page->second.dirty = false;
                }
                if (mapping) {
                    erase_shared_page(page);
                    pages_.erase(page);
                }
            }
            throw;
        }
    }

    std::optional<InstructionRegion> low_exclusive_window(NativeMemoryLease& memory,
        const CpuThreadState& thread, std::uint32_t address)
    {
        const auto pc = thread.registers[15];
        const auto code = inspect_exclusive_code(memory, pc);
        if (!code || !requires_assist(address))
            return {};
        const auto inst = code->decode(pc, (thread.cpsr & 0x20U) != 0);
        if (inst.kind != arm::InstructionKind::ExclusiveTransfer || !inst.load ||
            thread.registers[inst.rn] + inst.immediate != address)
            return {};
        return InstructionRegion { pc,
            std::uint64_t { pc } + GuardedExclusiveWindow::Signature::reach + 4U };
    }

    // Ordinary stores need neither a signature scan nor a published mirror
    // before retry. Defer uncertain and cross-page instructions to the full
    // check, which validates code storage and the preceding exclusive load.
    bool may_store_exclusive(std::uint32_t pc, bool thumb)
    {
        const auto base = page_base(pc);
        const auto offset = pc - base;
        if (offset > native_page_size - 4)
            return true;
        auto bytes = extent_code(base);
        if (!bytes) {
            const auto page = pages_.find(base);
            if (!page || page->second.dirty || !page->second.bytes.retained())
                return true;
            bytes = page->second.bytes.view();
        }
        const auto opcode = arm_word(*bytes, offset);
        return thumb ? ilemu_a32_thumb_store_exclusive(static_cast<std::uint16_t>(opcode),
                           static_cast<std::uint16_t>(opcode >> 16U))
                     : ilemu_a32_arm_store_exclusive(opcode);
    }

    void observe_guarded_exclusive(NativeMemoryLease& memory, MirrorPageMap::iterator data,
        std::uint32_t address, std::uint32_t pc, std::uint64_t incarnation, bool thumb = false)
    {
        // Includes ordinary read-only runner mappings (COW and data aliases)
        // as well as private and tracked guards. Guest write permission must
        // already have been checked, including any first-write translation.
        constexpr auto rw = ILEMU_A32_READ | ILEMU_A32_WRITE;
        if (data == pages_.end() || (data->second.permissions & rw) != rw)
            return;
        const auto code = inspect_exclusive_code(memory, pc);
        if (!code)
            return;
        const auto window = GuardedExclusiveWindow::from_guard_fault(*code, pc, thumb, address);
        if (!window)
            return;
        data->second.exclusive_store = true;
        // An alternating pair of yielding threads must not evict each
        // other's retry. Bound stale entries from exited threads.
        auto it = std::ranges::find(exclusive_hints_, incarnation, &HintEntry::first);
        if (it == exclusive_hints_.end() && exclusive_hints_.size() == ILEMU_A32_MAX_THREAD_SLOTS)
            it = std::ranges::min_element(exclusive_hints_, {}, &HintEntry::first);
        ExclusiveHint hint { *window, address, data->second.storage };
        if (it == exclusive_hints_.end())
            exclusive_hints_.emplace_back(incarnation, hint);
        else
            *it = { incarnation, hint };
    }

    std::optional<InstructionRegion> take_guarded_exclusive_window(NativeMemoryLease& memory,
        const CpuThreadState& thread, std::uint64_t incarnation)
    {
        if (exclusive_hints_.empty() && (thread.registers[15] & 0xfffU) <
                native_page_size - GuardedExclusiveWindow::Signature::reach)
            return {};
        // Most turns have no pending exclusive work. Consult the lease
        // only before actually inspecting or changing a stopped mapping.
        if (memory.has_running_peer())
            return {};
        const auto it = std::ranges::find(exclusive_hints_, incarnation, &HintEntry::first);
        if (it == exclusive_hints_.end())
            return page_tail_exclusive_window(memory, thread);
        auto& pending = it->second;
        const auto base = page_base(pending.data);
        const bool canonical = has_canonical_page(base);
        if (canonical || !pending.window.accepts_entry(thread)) {
            if (canonical || --pending.remaining_entries == 0)
                exclusive_hints_.erase(it);
            return page_tail_exclusive_window(memory, thread);
        }
        const auto hint = pending;
        exclusive_hints_.erase(it);
        const auto code = inspect_exclusive_code(memory, hint.window.store_pc);
        if (!code)
            return {};
        const auto region = hint.window.validated_region(thread, *code, hint.data);
        if (!region)
            return {};
        constexpr auto rw = ILEMU_A32_READ | ILEMU_A32_WRITE;
        const auto data = memory.refresh_page(base);
        if (!data || data->storage != hint.data_storage || (data->permissions & rw) != rw)
            return {};
        // Try a fresh, fully checked offer before a software LDREX creates
        // reservation tracking, which would itself prohibit direct mapping.
        if (data->private_write_safe && !data->shared_storage && base >= low_address_limit &&
            runner.supports_canonical_pages() && canonical_pages_.size() < canonical_page_limit) {
            promote_canonical_page(memory, base, Promotion::Exclusive);
            if (has_canonical_page(base))
                return {};
        }
        return region;
    }

    [[nodiscard]] std::optional<RunnerClient::InlineRequest> inline_request()
    {
        const auto limit = std::max(runner.inline_batch_limit(), std::size_t { 1 });
        if (dirty_pages_.size() > limit)
            return std::nullopt;

        RunnerClient::InlineRequest request;
        for (const auto page : dirty_pages_) {
            if (mirror_access(page->second).guarded())
                request.previous_pages[request.previous_count++] = page->first;
        }
        request.all_eligible = request.previous_count == dirty_pages_.size();
        return request;
    }

    void accept_promoted_pages(std::span<const std::uint32_t> pages)
    {
        if (!pages.empty())
            ++mapping_epoch;
        for (const auto base : pages) {
            const auto page = pages_.find(base);
            if (page != pages_.end() && page->second.dirty &&
                std::exchange(page->second.concurrent_grant, false))
                continue;
            if (page == pages_.end() || page->second.dirty ||
                !mirror_access(page->second).guarded())
                throw std::runtime_error("native-a32 runner reported an unauthorized dirty page");
            record_dirty(page);
        }
    }

    void publish_inline_pages(NativeMemoryLease& memory,
        std::span<const RunnerClient::InlinePage> updates)
    {
        std::array<MirrorPageMap::iterator, ILEMU_A32_MAX_INLINE_PAGES_V2> mirrors;
        std::array<std::uint32_t, ILEMU_A32_MAX_INLINE_PAGES_V2> addresses;
        if (updates.size() > mirrors.size())
            throw std::runtime_error("native-a32 inline dirty page limit exceeded");
        // Check all addresses before publishing any bytes, including before
        // reporting a protection error from a valid record. Mirror entries
        // remain stable through commit and replacement under this lease.
        for (std::size_t i = 0; i < updates.size(); ++i) {
            const auto base = updates[i].address;
            // Inline replies normally follow journal order. Unguarded
            // writers can leave gaps in the list of eligible pages.
            const auto page = i < dirty_pages_.size() && dirty_pages_[i]->first == base
                ? dirty_pages_[i] : pages_.find(base);
            // Keep duplicate checks contiguous. Walking the wire records
            // revisits one separate 4 KiB payload for each earlier address.
            const auto earlier = std::span { addresses }.first(i);
            if (page == pages_.end() || !page->second.dirty ||
                !mirror_access(page->second).guarded() ||
                std::ranges::find(earlier, base) != earlier.end())
                throw std::runtime_error("native-a32 runner returned an unauthorized inline dirty page");
            addresses[i] = base;
            mirrors[i] = page;
        }

        std::uint32_t first_error = 0;
        for (std::size_t i = 0; i < updates.size(); ++i) {
            const auto& update = updates[i];
            commit_page(memory, update.address, mirrors[i]->second, update.bytes);
            if (!first_error)
                first_error = update.rearm_status;
        }
        if (updates.size() == dirty_pages_.size())
            dirty_pages_.clear();
        else
            std::erase_if(dirty_pages_, [](auto page) { return !page->second.dirty; });
        for (auto mirror : std::span(mirrors).first(updates.size()))
            finish_writeback(memory, mirror, mirror->second.runner_current);
        if (first_error != 0)
            throw RunnerResponseError(static_cast<int>(first_error),
                std::generic_category(), "native-a32 runner rearm inline dirty page");
    }

    void publish_writes(NativeMemoryLease& memory)
    {
        if (dirty_pages_.empty())
            return;
        std::exception_ptr first_error;
        if (has_mapped_data_alias_) {
            for (const auto mirror : dirty_pages_) {
                auto& page = mirror->second;
                if (page.dirty && page.alias) {
                    if (auto error = publish_data_alias(memory, page); error && !first_error)
                        first_error = std::move(error);
                }
            }
            std::erase_if(dirty_pages_, [](auto page) { return !page->second.dirty; });
        }
        if (dirty_pages_.size() == 1) {
            if (auto error = publish_page(memory, dirty_pages_.front()); error && !first_error)
                first_error = std::move(error);
            dirty_pages_.clear();
        }
        if (dirty_pages_.empty()) {
            if (first_error)
                std::rethrow_exception(first_error);
            return;
        }

        std::ranges::sort(dirty_pages_, {}, [](auto page) { return page->first; });
        const RunnerClient::PageCommit commit =
            [this, &memory](std::uint32_t base, const NativePageBytes& bytes) {
                commit_page(memory, base, bytes);
            };
        std::array<RunnerClient::PageRearm, RunnerClient::writeback_batch_size> requests;
        for (std::span remaining { dirty_pages_ }; !remaining.empty();) {
            const auto chunk = remaining.first(std::min(remaining.size(), requests.size()));
            for (std::size_t i = 0; i < chunk.size(); ++i) {
                const auto page = chunk[i];
                requests[i] = { page->first, mirror_access(page->second).armed };
            }
            if (auto error = runner.pull_and_protect_pages(
                    std::span(requests).first(chunk.size()), commit); error && !first_error)
                first_error = std::move(error);
            remaining = remaining.subspan(chunk.size());
        }
        // A pull callback can run while later replies are still queued.
        // Finish any PROTECT/PUSH only after draining the entire exchange.
        for (const auto mirror : dirty_pages_) {
            if (!mirror->second.dirty)
                finish_writeback(memory, mirror, mirror->second.runner_current);
        }
        dirty_pages_.clear();
        if (first_error)
            std::rethrow_exception(first_error);
    }

    const std::filesystem::path path;
    RunnerClient runner;
    // Only the lease owner may dispatch user threads. Reuse the result
    // buffer at the VM's high-water mark, without reserving it on the stack.
    std::vector<IlemuA32RunResult> thread_results;

private:
    static constexpr auto canonical_page_limit = native_canonical_arena_count * ILEMU_A32_CANONICAL_SLOTS;
    static constexpr auto direct_page_limit = (canonical_page_limit * 3) / 4;
    // Read-first mirrors become candidates on their first published store.
    static constexpr std::uint8_t required_writebacks = 1;

    // Index file snapshots by their physical identity as well. Keep them
    // after writable aliases of the same backing, out of alias promotion.
    struct SharedKey {
        std::uint64_t storage;
        bool private_file;
        std::uint32_t base;

        bool operator==(const SharedKey&) const = default;
        bool operator<(const SharedKey& other) const noexcept
        {
            if (storage != other.storage)
                return storage < other.storage;
            return private_file != other.private_file ? !private_file : base < other.base;
        }
        bool aliases(std::uint64_t id) const { return !private_file && storage == id; }
    };

    static SharedKey shared_key(const NativePageState& page, std::uint32_t base)
    {
        return { page.shared_storage ? page.shared_storage : page.storage,
            !page.shared_storage, base };
    }

    struct SharedPage {
        SharedKey key;
        MirrorPageMap::iterator page;
        const std::atomic<std::uint64_t>* write_token;
        std::uint64_t write_generation;
    };

    struct ExclusiveHint {
        GuardedExclusiveWindow window;
        std::uint32_t data;
        std::uint64_t data_storage;
        unsigned remaining_entries = 8;
    };

    static std::uint32_t arm_word(MirrorImage::View bytes, std::uint32_t offset)
    {
        std::uint32_t word = 0;
        for (unsigned i = 0; i < 4; ++i)
            word |= std::to_integer<std::uint32_t>(bytes[offset + i]) << (8U * i);
        return word;
    }

    // A fetch fault on the next code page can lose a native reservation
    // before the store even reaches its data guard. Do not fault in the
    // following page speculatively.
    std::optional<InstructionRegion> page_tail_exclusive_window(
        NativeMemoryLease& memory, const CpuThreadState& thread)
    {
        constexpr auto span = GuardedExclusiveWindow::Signature::reach;
        const auto pc = thread.registers[15];
        const bool thumb = (thread.cpsr & 0x20U) != 0;
        if (pc - page_base(pc) < native_page_size - span ||
            (pc & (thumb ? 1U : 3U)) || (thread.cpsr & 0x200U))
            return {};
        // A wide Thumb instruction at the last halfword needs both pages.
        const auto offset = pc - page_base(pc);
        if (offset <= native_page_size - 4) {
            auto bytes = extent_code(page_base(pc));
            if (!bytes) {
                const auto page = pages_.find(page_base(pc));
                if (page == pages_.end() || page->second.dirty ||
                    !(page->second.permissions & ILEMU_A32_EXEC))
                    return {};
                bytes = page->second.bytes.view();
            }
            const auto word = arm_word(*bytes, offset);
            const auto first = static_cast<std::uint16_t>(word);
            const auto inst = thumb ? arm::decode_t32(first, arm::thumb_is_wide(first)
                ? std::optional { static_cast<std::uint16_t>(word >> 16) } : std::nullopt, 0)
                : arm::decode_a32(word);
            if (!(inst.kind == arm::InstructionKind::ExclusiveTransfer && inst.load) &&
                !(inst.kind == arm::InstructionKind::Branch && !inst.link && !inst.exchange))
                return {};
        }
        const auto code = inspect_exclusive_code(memory, pc);
        if (!code)
            return {};
        auto inst = code->decode(pc, thumb);
        if (inst.kind == arm::InstructionKind::Branch && !inst.link && !inst.exchange &&
            arm::condition_passed(inst.condition, thread.cpsr)) {
            const auto target = pc + inst.pc_offset + inst.immediate;
            if (target <= pc || page_base(target) != page_base(pc))
                return {};
            inst = code->decode(target, thumb);
        }
        if (inst.kind != arm::InstructionKind::ExclusiveTransfer || !inst.load ||
            !arm::condition_passed(inst.condition, thread.cpsr))
            return {};
        return InstructionRegion { pc, std::uint64_t { pc } + span + 4U };
    }

    // Gather halfwords in fetch order. Clip to resident, current RX pages
    // so an unrelated unmapped neighbor never disqualifies a short loop.
    std::optional<GuardedExclusiveWindow::Signature> inspect_exclusive_code(
        NativeMemoryLease& memory, std::uint32_t pc)
    {
        using Signature = GuardedExclusiveWindow::Signature;
        Signature code;
        const auto base = page_base(pc);
        struct CodePage {
            std::uint64_t storage;
            MirrorImage::View bytes;
        };
        const auto current = [&](std::uint32_t address) -> std::optional<CodePage> {
            if (auto bytes = extent_code(address))
                return CodePage { reinterpret_cast<std::uintptr_t>(bytes->data()), *bytes };
            const auto page = pages_.find(address);
            if (page == pages_.end() || page->second.dirty ||
                page->second.permissions != (ILEMU_A32_READ | ILEMU_A32_EXEC) ||
                page->second.shared_storage || !page->second.storage ||
                !memory.is_page_current(address, page->second))
                return {};
            return CodePage { page->second.storage, page->second.bytes.view() };
        };
        const auto center = current(base);
        if (!center || (pc & 1U))
            return {};
        code.begin = pc - std::min(pc, Signature::reach);
        code.end = std::min(std::uint64_t { 1 } << 32U,
            std::uint64_t { pc } + Signature::reach + 4U);
        std::size_t slot = 0;
        for (auto next = std::uint64_t { page_base(code.begin) }; next < code.end;
             next += native_page_size) {
            const auto page = next == base ? center : current(static_cast<std::uint32_t>(next));
            if (!page) {
                if (next < base)
                    code.begin = base;
                else
                    code.end = next;
                continue;
            }
            code.code_storage[slot++] = page->storage;
            const auto limit = std::min(code.end, next + native_page_size);
            for (auto pos = std::max<std::uint64_t>(code.begin, next); pos < limit; pos += 2U) {
                const auto offset = pos - next;
                code.halves[(pos - code.begin) / 2U] = static_cast<std::uint16_t>(
                    std::to_integer<unsigned>(page->bytes[offset]) |
                    (std::to_integer<unsigned>(page->bytes[offset + 1U]) << 8U));
            }
        }
        return code;
    }

    void record_dirty(MirrorPageMap::iterator mirror)
    {
        dirty_pages_.push_back(mirror);
        auto& page = mirror->second;
        page.dirty = true;
        if (page.alias)
            ++page.alias->writers;
    }

    static constexpr std::size_t refresh_chunk = 16;
    static_assert(refresh_chunk * native_page_size <= ILEMU_A32_MAX_RANGE);

    struct CanonicalScan {
        std::optional<NativeMemoryLease::CanonicalObserverStamp> stamp;
        std::size_t next;
        bool sparse;
    };

    void refresh_canonical_chunk(NativeMemoryLease& memory)
    {
        auto& scan = *canonical_scan_;
        std::array<std::uint32_t, refresh_chunk> revoked;
        std::size_t count = 0;
        using Page = NativeMemoryLease::CanonicalPage;
        std::array<Page, refresh_chunk> sparse;
        std::span<Page> batch;
        bool complete;
        if (scan.sparse) {
            std::size_t n = 0;
            for (unsigned i = 0; i < refresh_chunk && scan.next < canonical_changes_.size(); ++i)
                if (auto* page = canonical_pages_.find(canonical_changes_[scan.next++]))
                    sparse[n++] = *page;
            batch = std::span(sparse).first(n);
            complete = scan.next == canonical_changes_.size();
        } else {
            // Erase swaps a validated suffix page into the hole. The prefix
            // below the saved cursor remains untouched across checkpoints.
            const auto n = std::min(scan.next, refresh_chunk);
            scan.next -= n;
            batch = canonical_pages_.dense().subspan(scan.next, n);
            complete = !scan.next;
        }
        if (scan.stamp && !batch.empty())
            memory.validate_unobserved_canonical_pages(batch);
        // At most 16 addresses, usually in order. Keep adjacent revocations
        // together as they arrive, without a separate sort of the batch.
        for (const auto& page : batch) {
            if (scan.stamp && page.permitted)
                continue;
            auto pos = count++;
            while (pos && revoked[pos - 1] > page.base) {
                revoked[pos] = revoked[pos - 1];
                --pos;
            }
            revoked[pos] = page.base;
        }
        // Keep every canonical pin until all revocations are acknowledged.
        std::array<IlemuA32Range, refresh_chunk> ranges;
        for (std::size_t i = 0; i < count; ++i)
            ranges[i] = { revoked[i], ILEMU_A32_PAGE_SIZE, 0 };
        runner.unmap_ranges(std::span(ranges).first(count));
        for (std::size_t i = 0; i < count;) {
            auto end = i + 1;
            while (end < count && revoked[end] == revoked[end - 1] + native_page_size)
                ++end;
            const auto bytes = static_cast<std::uint32_t>((end - i) * native_page_size);
            remember_clear(revoked[i], bytes);
            // A bulk revocation (for example, sharing a surface) can
            // invalidate hundreds of pages that the process never reads
            // again. Once unmapped, let the next access take a fresh
            // snapshot under its own lease. Keep isolated hot pages warm.
            const bool rebuild = end == i + 1;
            released_since_trim_ += end - i;
            for (; i < end; ++i) {
                const auto base = revoked[i];
                canonical_pages_.erase(base);
                if (rebuild)
                    rebuild_canonical_mirror(memory, base);
            }
        }
        if (complete || canonical_pages_.empty()) {
            canonical_observer_stamp_ = scan.stamp;
            canonical_scan_.reset();
        }
    }

    // Most writes between consecutive RUNs affect only one backing. Resolve
    // a bounded delta through the alias index before touching scattered tokens.
    // Save addresses, not iterators: replacement can reindex the same mapping.
    bool changed_shared_pages(NativeMemoryLease& memory, std::uint64_t generation,
        std::span<std::uint32_t>& changed)
    {
        if (!tracked_generation_ || untracked_shared_pages_.size() > refresh_chunk)
            return false;
        // A few unversioned aliases must not force a scan of all the
        // versioned file mirrors. Copy keys before any replacement can
        // reorder the index. A missing journal still requires a full pass.
        std::size_t size = untracked_shared_pages_.size();
        std::ranges::copy(untracked_shared_pages_, changed.begin());
        const auto count = generation - *tracked_generation_;
        if (!count || shared_pages_.size() <= refresh_chunk) {
            if (count) {
                for (const auto& shared : shared_pages_)
                    if (shared.write_token &&
                        shared.write_token->load(std::memory_order_acquire) != shared.write_generation)
                        changed[size++] = shared.key.base;
            }
            changed = changed.first(size);
            return true;
        }
        std::array<std::uint64_t, 64> ids;
        if (count > ids.size())
            return false;
        auto writes = std::span { ids }.first(count);
        if (!memory.tracked_writes(*tracked_generation_, generation, writes))
            return false;
        std::size_t inspected = size;
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < writes.size(); ++i) {
            const auto id = writes[i];
            if (id < shared_pages_.front().key.storage || id > shared_pages_.back().key.storage)
                continue;
            const auto bit = UINT64_C(1) << (id & 63U);
            if ((seen & bit) && std::ranges::find(writes.first(i), id) != writes.first(i).end())
                continue;
            seen |= bit;
            for (auto it = find_shared_page({ id, false, 0 });
                 it != shared_pages_.end() && it->key.storage == id; ++it) {
                if (!it->write_token)
                    continue;
                if (++inspected > changed.size())
                    return false;
                if (it->write_token->load(std::memory_order_acquire) != it->write_generation)
                    changed[size++] = it->key.base;
            }
        }
        changed = changed.first(size);
        return true;
    }

    StopReason refresh_shared_pages(NativeMemoryLease& memory, const auto& before_chunk,
        std::optional<std::uint64_t> generation)
    {
        if (!shared_next_ && generation && !discard_untracked_) {
            if (generation == tracked_generation_ && untracked_shared_pages_.empty())
                return StopReason::None;
            std::array<std::uint32_t, 64> bases;
            std::span<std::uint32_t> changed { bases };
            if (changed_shared_pages(memory, *generation, changed)) {
                if (!changed.empty()) {
                    if (const auto reason = before_chunk(); reason != StopReason::None)
                        return reason;
                    if (changed.size() > 1 && !std::ranges::is_sorted(changed))
                        std::ranges::sort(changed);
                    while (!changed.empty())
                        changed = changed.subspan(refresh_adjacent(memory, changed));
                }
                tracked_generation_ = generation;
                return StopReason::None;
            }
        }
        // Save an ordered key, never an iterator into the mutable alias index.
        // A publication during a suspended scan requires another pass.
        do {
            if (!shared_next_)
                shared_sample_ = generation;
            auto index = shared_next_ ? static_cast<std::size_t>(
                find_shared_page(*shared_next_) - shared_pages_.begin()) : 0;
            while (index < shared_pages_.size()) {
                if (const auto reason = before_chunk(); reason != StopReason::None) {
                    shared_next_ = shared_pages_[index].key;
                    // No unversioned observation survives a lease. If this
                    // pass has to yield, start once more and evict those
                    // entries in bounded chunks instead of restarting forever.
                    if ((!generation || !untracked_shared_pages_.empty()) && !discard_untracked_) {
                        discard_untracked_ = true;
                        shared_next_ = SharedKey {};
                    }
                    return reason;
                }
                for (unsigned i = 0; i < refresh_chunk && index < shared_pages_.size(); ++i) {
                    const auto& shared = shared_pages_[index];
                    const bool discard = discard_untracked_ && (!generation || !shared.write_token);
                    if (!discard && shared.write_token &&
                        shared.write_token->load(std::memory_order_acquire) == shared.write_generation) {
                        ++index;
                        continue;
                    }
                    const auto key = shared.key;
                    // A surface publication can overrun the global write
                    // history. Combine consecutive stale VAs even on the
                    // full token scan, without stepping past this chunk.
                    std::size_t count = 1;
                    while (!discard && i + count < refresh_chunk && index + count < shared_pages_.size()) {
                        const auto& next = shared_pages_[index + count];
                        if (next.key.base != key.base + count * native_page_size || !next.write_token ||
                            next.write_token->load(std::memory_order_acquire) == next.write_generation)
                            break;
                        ++count;
                    }
                    if (count > 1) {
                        const auto last = shared_pages_[index + count - 1].key;
                        auto page = shared.page;
                        refresh_range(memory, page, std::uint64_t { key.base } + count * native_page_size);
                        // Revocation and alias changes can move the entire index.
                        const auto after = std::upper_bound(shared_pages_.begin(), shared_pages_.end(), last,
                            [](SharedKey target, const SharedPage& entry) { return target < entry.key; });
                        index = static_cast<std::size_t>(after - shared_pages_.begin());
                        i += static_cast<unsigned>(count - 1);
                        continue;
                    }
                    refresh_one(memory, shared.page, discard);
                    if (index < shared_pages_.size() && shared_pages_[index].key == key)
                        ++index;
                }
            }
            shared_next_.reset();
            tracked_generation_ = shared_sample_;
        } while (tracked_generation_ != generation);
        discard_untracked_ = false;
        return StopReason::None;
    }

    void trim_clean_mirrors(std::size_t& released)
    {
        reset_extent_cache();
        // Pool recycling deliberately retains PROT_NONE exec reservations.
        trim_extents(extents_, 0);
        stale_count_ = 0;
        const auto clean = [](const MirrorPage& page) {
            return !page.dirty && !page.alias &&
                (page.bytes.owned() || !(page.permissions & ILEMU_A32_WRITE));
        };
        std::array<IlemuA32Range, RunnerClient::vm_batch_size> ranges;
        std::size_t count = 0;
        const auto flush = [&] {
            if (count)
                unmap_mirrors(std::span(ranges).first(count), &released);
            count = 0;
        };
        for (auto it = pages_.begin(); it != pages_.end();) {
            if (!clean(it->second)) {
                ++it;
                continue;
            }
            auto& range = ranges[count++];
            range = { it->first, 0, 0 };
            do {
                range.size += ILEMU_A32_PAGE_SIZE;
                ++it;
            } while (it != pages_.end() && range.size < runner.immutable_limit() &&
                it->first == range.address + range.size && clean(it->second));
            if (count == ranges.size())
                flush();
        }
        flush();
    }

    void unmap_mirrors(std::span<const IlemuA32Range> ranges, std::size_t* released = nullptr)
    {
        runner.unmap_ranges(ranges);
        for (const auto& range : ranges) {
            if (!released)
                remember_clear(range.address, range.size);
            auto page = pages_.checked_find(range.address);
            for (auto bytes = range.size; bytes; bytes -= ILEMU_A32_PAGE_SIZE) {
                if (released)
                    *released += native_page_size * (1U + page->second.bytes.owned());
                erase_shared_page(page);
                pages_.erase(page++);
            }
        }
    }

    // An isolated change needs neither the next populated VA nor the
    // range packer's scratch buffers. Reuse the alias index's exact hit.
    void refresh_one(NativeMemoryLease& memory, MirrorPageMap::iterator page, bool discard = false)
    {
        if (!page)
            return;
        const auto base = page->first;
        if (!discard) {
            if (memory.is_page_current(base, page->second))
                return;
            if (auto updated = memory.refresh_page(base)) {
                replace(memory, page, std::move(*updated));
                return;
            }
        }
        runner.unmap(base);
        remember_clear(base, native_page_size);
        erase_shared_page(page);
        pages_.erase(page);
    }

    void refresh_range(NativeMemoryLease& memory, MirrorPageMap::iterator& page,
        std::uint64_t end, bool discard = false)
    {
        // Keep the old certificates and merge images until a whole PUSH
        // succeeds. Only unchanged mapping identities and guard modes can
        // be packed. Aliases and executable overlays always use replace().
        constexpr auto limit = ILEMU_A32_MAX_READ_AHEAD;
        struct Update {
            MirrorPageMap::iterator mirror;
            NativePageState state;
        };
        std::optional<std::array<Update, limit>> pending;
        std::uint32_t first_base = 0;
        unsigned count = 0;
        const auto push = [&] {
            if (!count)
                return;
            runner.push_range(first_base, scratch().bytes);
            const auto* bytes = scratch().bytes.data();
            for (auto& update : std::span(*pending).first(count)) {
                auto& mirror = update.mirror->second;
                if (mirror.bytes.owned())
                    std::memcpy(mirror.bytes.writable().data(), bytes, native_page_size);
                static_cast<NativePageState&>(mirror) = std::move(update.state);
                if (mirror.external_write_token)
                    update_shared_page(update.mirror);
                bytes += native_page_size;
            }
            count = 0;
        };
        const auto packable = [&](const MirrorPage& old) {
            if (old.dirty || old.alias)
                return false;
            if (!old.external_write_token)
                return old.private_write_safe && !old.shared_storage && !old.bytes.retained();
            return (old.permissions == ILEMU_A32_READ && !old.bytes.retained()) ||
                (old.permissions == (ILEMU_A32_READ | ILEMU_A32_WRITE) && old.shared_storage &&
                    old.bytes.owned() && runner.has_tracked_write_guards());
        };
        const auto compatible = [](const MirrorPage& old, const NativePage& updated) {
            return updated.external_write_token == old.external_write_token &&
                updated.private_write_safe == old.private_write_safe &&
                updated.shared_storage == old.shared_storage && updated.permissions == old.permissions &&
                updated.storage == old.storage &&
                (!old.bytes.retained() || !same_page(updated.bytes, old.bytes.view()));
        };
        const auto pack = [&](MirrorPageMap::iterator mirror, NativePage& updated) {
            auto& data = scratch().bytes;
            if (!count) {
                if (!pending)
                    pending.emplace();
                first_base = mirror->first;
                data.clear();
                data.reserve(limit * native_page_size);
            }
            data.insert(data.end(), updated.bytes.begin(), updated.bytes.end());
            (*pending)[count++] = { mirror, std::move(updated) };
            if (count == limit)
                push();
        };
        std::array<IlemuA32Range, refresh_chunk> revoked;
        std::size_t revoked_count = 0;
        const auto unmap = [&] {
            if (!revoked_count)
                return;
            unmap_mirrors(std::span(revoked).first(revoked_count));
            revoked_count = 0;
        };
        for (unsigned i = 0; i < refresh_chunk && page != pages_.end() && page->first < end; ++i) {
            const auto current = page++;
            const auto base = current->first;
            if (count && base != first_base + count * native_page_size)
                push();
            if (!discard) {
                if (memory.is_page_current(base, current->second)) {
                    push();
                    continue;
                }
                if (auto updated = memory.refresh_page(base)) {
                    unmap();
                    auto& old = current->second;
                    if (!packable(old) || !compatible(old, *updated)) {
                        push();
                        replace(memory, current, std::move(*updated));
                        continue;
                    }
                    if (count) {
                        pack(current, *updated);
                        continue;
                    }
                    // Keep the first snapshot in place until a second
                    // compatible stale page actually needs a PUSH.
                    if (i + 1 < refresh_chunk && page != pages_.end() &&
                        page->first < end && page->first == base + native_page_size &&
                        packable(page->second)) {
                        if (memory.is_page_current(page->first, page->second)) {
                            ++page;
                            ++i;
                        } else if (auto next = memory.refresh_page(page->first)) {
                            if (compatible(page->second, *next)) {
                                pack(current, *updated);
                                pack(page, *next);
                            } else {
                                replace(memory, current, std::move(*updated));
                                replace(memory, page, std::move(*next));
                            }
                            ++page;
                            ++i;
                            continue;
                        }
                    }
                    replace(memory, current, std::move(*updated));
                    continue;
                }
            }
            push();
            if (revoked_count && revoked[revoked_count - 1].address + revoked[revoked_count - 1].size == base)
                revoked[revoked_count - 1].size += ILEMU_A32_PAGE_SIZE;
            else
                revoked[revoked_count++] = { base, ILEMU_A32_PAGE_SIZE, 0 };
        }
        push();
        unmap();
    }

    std::exception_ptr publish_page(NativeMemoryLease& memory, MirrorPageMap::iterator mirror)
    {
        const auto base = mirror->first;
        auto& page = mirror->second;
        auto update = runner.pull_and_protect(base, mirror_access(page).armed);
        const bool current = commit_page(memory, base, page, update.bytes);
        finish_writeback(memory, mirror, current);
        return update.protection_error;
    }

    bool commit_page(NativeMemoryLease& memory, std::uint32_t base, const NativePageBytes& bytes)
    {
        return commit_page(memory, base, pages_.at(base), bytes);
    }

    bool commit_page(NativeMemoryLease& memory, std::uint32_t base, MirrorPage& page,
        const NativePageBytes& bytes)
    {
        page.incoming_generation.reset();
        if (!page.bytes.retained()) {
            if (!page.private_write_safe || !memory.commit_private_page(base, bytes))
                throw std::runtime_error("native-a32 lost private write eligibility");
        } else {
            auto& baseline = page.bytes.writable();
            if (!memory.commit_dirty_page(base, baseline, bytes,
                    page.shared_write_generation, &page.incoming_generation))
                throw std::runtime_error("native-a32 could not publish guest memory writes");
            baseline = bytes;
        }
        page.dirty = false;
        page.concurrent_grant = false;
        page.runner_current = page.private_write_safe || page.incoming_generation.has_value();
        return page.runner_current;
    }

    void finish_writeback(NativeMemoryLease& memory, MirrorPageMap::iterator mirror,
        bool runner_has_current_bytes = false)
    {
        const auto base = mirror->first;
        auto& page = mirror->second;
        // An ordinary private write copies the whole page without changing
        // its backing. Refresh the full certificate for exclusive retries,
        // COW detachment, materialization and shared three-way merges.
        if (std::exchange(page.exclusive_store, false) || !page.private_write_safe) {
            auto state = runner_has_current_bytes && !page.alias
                ? memory.refresh_page_state(base) : std::nullopt;
            if (state && state->storage == page.storage &&
                state->shared_storage == page.shared_storage &&
                state->permissions == page.permissions &&
                state->private_write_safe == page.private_write_safe &&
                (page.private_write_safe || state->shared_write_generation == page.incoming_generation)) {
                // No mapping or guard change. Keep the incoming merge baseline
                // and update just the certificate and physical write token.
                static_cast<NativePageState&>(page) = std::move(*state);
                update_shared_page(mirror);
            } else {
                auto updated = memory.refresh_page(base);
                if (!updated)
                    throw std::runtime_error("native-a32 lost a committed mirror");
                if (updated->storage != page.storage) {
                    for (auto& [owner, hint] : exclusive_hints_) {
                        if (page_base(hint.data) == base && hint.data_storage == page.storage)
                            hint.data_storage = updated->storage;
                    }
                }
                const bool unchanged = runner_has_current_bytes && page.private_write_safe &&
                    updated->storage == page.storage && !page.alias;
                replace(memory, mirror, std::move(*updated), unchanged);
            }
        }
        acknowledge_page(base);
        if (runner.supports_canonical_pages() && page.private_write_safe &&
            !page.alias && base >= low_address_limit &&
            page.writebacks < required_writebacks && hot_page_count_ < hot_pages_.size() &&
            ++page.writebacks == required_writebacks)
            hot_pages_[hot_page_count_++] = base;
    }

    void rebuild_canonical_mirror(NativeMemoryLease& memory, std::uint32_t base)
    {
        auto updated = memory.refresh_page(base);
        if (!updated)
            return;
        if (dirty_pages_.capacity() <= pages_.size())
            dirty_pages_.reserve(std::max(std::size_t { 16 }, pages_.size() * 2));
        unmap_preserved_for_probe(base, native_page_size);
        auto alias = ensure_data_alias(memory, base, *updated);
        if (alias) {
            runner.map_data_alias(base, alias->fd);
            if (alias_writers_.capacity() <= pages_.size())
                alias_writers_.reserve(std::max(std::size_t { 16 }, pages_.size() * 2));
        } else {
            runner.map_and_push(base, mirror_access(*updated, alias).armed, updated->bytes);
        }
        auto page = pages_.emplace(base, MirrorPage { std::move(*updated), std::move(alias) }).first;
        update_shared_page(page);
        acknowledge_page(base);
    }

    bool try_read_ahead(NativeMemoryLease& memory, std::uint32_t base,
        NativePage& demand, unsigned armed, FaultRepair* repair)
    {
        constexpr std::size_t max_pages = ILEMU_A32_MAX_READ_AHEAD;
        static_assert(max_pages * native_page_size <= ILEMU_A32_MAX_RANGE);
        // Interleaved data misses do not break sequential instruction fetch.
        const bool code = (armed & ILEMU_A32_EXEC) != 0;
        auto& last = code ? last_fetch_ : last_read_;
        const bool sequential = last + native_page_size == base;
        last = base;
        auto& buffers = scratch();
        auto& neighbors = buffers.neighbors;
        auto& bytes = buffers.bytes;
        neighbors.clear();
        // The copied path remains capped at the negotiated slot size.
        // The separate lazy descriptor path handles larger immutable runs.
        const auto count_limit = std::min(max_pages, (extent_free_end(base) - base) / native_page_size);
        for (std::size_t i = 1; i < count_limit; ++i) {
            const auto next = base + static_cast<std::uint32_t>(i * native_page_size);
            if (pages_.contains(next) || has_canonical_page(next))
                break;
            auto page = memory.read_ahead_page(base, next, demand.permissions, sequential);
            if (!page || page->permissions != demand.permissions ||
                mirror_access(*page, {}).armed != armed)
                break;
            if (demand.shared_storage) {
                // Each physical page must have a single guarded snapshot.
                // A second VA needs the demand path's alias promotion.
                const auto storage = page->shared_storage;
                const auto peer = find_shared_page({ storage, false, 0 });
                if (!storage || !page->external_write_token || storage == demand.shared_storage ||
                    (peer != shared_pages_.end() && peer->key.aliases(storage)) ||
                    std::ranges::any_of(neighbors, [storage](const auto& item) {
                        return item.shared_storage == storage;
                    }))
                    break;
            } else if (page->shared_storage) {
                break;
            }
            if (neighbors.empty()) {
                neighbors.reserve(max_pages - 1);
                bytes.clear();
                bytes.reserve(max_pages * native_page_size);
                bytes.insert(bytes.end(), demand.bytes.begin(), demand.bytes.end());
            }
            patch_fast_traps(next, *page);
            // Pack each page once and retain only its final mirror or pin.
            bytes.insert(bytes.end(), page->bytes.begin(), page->bytes.end());
            neighbors.emplace_back(std::move(*page));
        }
        if (neighbors.empty())
            return false;
        const auto count = neighbors.size() + 1;
        if (dirty_pages_.capacity() < pages_.size() + count)
            dirty_pages_.reserve(std::max(pages_.size() * 2, pages_.size() + count));
        unmap_preserved_for_probe(base, static_cast<std::uint32_t>(bytes.size()));
        // One outstanding fault per lease. No mirror is installed until the
        // retry checkpoint passes. Cancellation just discards the command.
        if (repair && runner.supports_range_repair() &&
            (armed != (ILEMU_A32_READ | ILEMU_A32_TRACKED_WRITE_GUARD) ||
                runner.supports_tracked_read_repair())) {
            repair->mapping.emplace(std::move(demand));
            repair->command = { ILEMU_A32_REPAIR_MAP_RANGE, base, armed, bytes };
            repair->command.count = static_cast<std::uint32_t>(count);
            return true;
        }
        if (!runner.try_map_and_push(base, armed, bytes))
            return false;
        update_shared_page(pages_.emplace(base, MirrorPage { std::move(demand) }).first);
        acknowledge_page(base);
        for (auto& page : neighbors) {
            base += ILEMU_A32_PAGE_SIZE;
            update_shared_page(pages_.emplace(base, std::move(page)).first);
            acknowledge_page(base);
        }
        last = base;
        return true;
    }

    bool try_anonymous_range(NativeMemoryLease& memory, std::uint32_t base, FaultRepair* repair)
    {
        if (!runner.supports_canonical_ranges())
            return false;
        consecutive_private_stores_ = last_private_store_ + native_page_size == base
            ? consecutive_private_stores_ + 1 : 1;
        last_private_store_ = base;
        const auto extent = std::ranges::find_if(allocations_, [base](const auto& allocation) {
            return allocation.base <= base && base < allocation.end;
        });
        // Without allocation history (e.g. the initial stack), migrate only
        // resident neighbors. Require a stream before prefaulting sparse holes.
        const bool known = extent != allocations_.end();
        const bool prefault = known &&
            (extent->end - extent->base <= 128U * 1024U ||
                (consecutive_private_stores_ >= 3 && base - extent->base >= 2 * native_page_size));
        const auto window = consecutive_private_stores_ >= 3 ? canonical_cluster_pages
            : (consecutive_private_stores_ == 2 ? 8U : 4U);
        auto limit = extent_free_end(base);
        if (known && extent->end < limit)
            limit = static_cast<std::uint32_t>(extent->end);
        const auto count = std::min<std::size_t>({ window, (limit - base) / native_page_size,
            direct_page_limit - canonical_pages_.size() - hot_page_count_ });
        std::size_t available = 1;
        while (available < count) {
            const auto next = static_cast<std::uint32_t>(base + available * native_page_size);
            if (pages_.contains(next) || has_canonical_page(next) ||
                (!prefault && !memory.refresh_page_state(next)))
                break;
            ++available;
        }
        if (available < 2)
            return false;
        std::array<NativeMemoryLease::CanonicalPage, canonical_cluster_pages> offer {};
        const auto length = memory.offer_anonymous_range(base, std::span(offer).first(available));
        if (!length)
            return false;
        if (length < 2 || length > available)
            throw std::logic_error("invalid native canonical range length");
        for (std::size_t i = 0; i < length; ++i) {
            const auto& page = offer[i];
            if (!page.pin || page.base != base + i * native_page_size ||
                page.descriptor != offer.front().descriptor ||
                page.offset != offer.front().offset + i * native_page_size ||
                !page.storage || !page.permitted)
                throw std::logic_error("invalid native canonical range offer");
        }
        unmap_preserved_for_probe(base, static_cast<std::uint32_t>(length * native_page_size));
        if (stage_canonical_run(memory, repair, std::span(offer).first(length))) {
            last_private_store_ = base + static_cast<std::uint32_t>((length - 1) * native_page_size);
            return true;
        }
        install_range(std::span(offer).first(length));
        const auto& first = canonical_pages_.at(base);
        try {
            runner.map_canonical_page(base, first.descriptor, first.offset,
                RunnerClient::CanonicalTarget::Empty, static_cast<std::uint32_t>(length));
        } catch (const RunnerResponseError&) {
            reject_range(memory, base, length);
            return true;
        }
        acknowledge_range(base, length);
        return true;
    }

    bool stage_canonical_run(NativeMemoryLease& memory, FaultRepair* repair,
        std::span<NativeMemoryLease::CanonicalPage> offer)
    {
        if (!repair || !runner.supports_canonical_run())
            return false;
        const auto& first = offer.front();
        repair->command = { ILEMU_A32_RUN_AFTER_CANONICAL, first.base, 0, {}, false,
            first.descriptor, first.offset, static_cast<std::uint32_t>(offer.size()) };
        auto& pending = repair->range.emplace();
        pending.memory = &memory;
        std::ranges::move(offer, pending.pages.begin());
        return true;
    }

    void install_range(std::span<NativeMemoryLease::CanonicalPage> offer)
    {
        for (auto& page : offer)
            canonical_pages_.insert(std::move(page));
    }

    void reject_range(NativeMemoryLease& memory, std::uint32_t base, std::size_t length)
    {
        for (std::size_t i = 0; i < length; ++i)
            canonical_pages_.erase(static_cast<std::uint32_t>(base + i * native_page_size));
        last_private_store_ = base;
        rebuild_canonical_mirror(memory, base);
    }

    void acknowledge_range(std::uint32_t base, std::size_t length)
    {
        // Stores within this writable run no longer fault. Continue at its end.
        last_private_store_ = static_cast<std::uint32_t>(base + (length - 1) * native_page_size);
        for (std::size_t i = 0; i < length; ++i)
            acknowledge_page(static_cast<std::uint32_t>(base + i * native_page_size));
    }

    enum class Promotion { Hot, Initial, Exclusive };

    bool promote_canonical_page(NativeMemoryLease& memory, std::uint32_t base,
        Promotion cause = Promotion::Hot, FaultRepair* repair = nullptr)
    {
        const bool initial = cause == Promotion::Initial;
        // Initial promotion follows a lookup that already proved a gap.
        auto page = initial ? pages_.end() : pages_.find(base);
        if (!initial &&
            (page == pages_.end() || page->second.dirty ||
             page->second.alias || page->second.shared_storage || !page->second.private_write_safe ||
             (cause == Promotion::Hot && page->second.writebacks != required_writebacks)))
            return false;
        auto mapping = memory.offer_unobserved_canonical_page(base);
        if (!mapping || !mapping->pin || !mapping->storage || mapping->base != base)
            return false;
        unmap_preserved_for_probe(base, native_page_size);
        if (initial && mapping->permitted && stage_canonical_run(memory, repair, { &*mapping, 1 }))
            return true;
        // Pin before sending. Ambiguous replies retire the runner before
        // session destruction releases any borrowed physical storage.
        auto& pending = canonical_pages_.insert(std::move(*mapping));
        if (!initial) {
            erase_shared_page(page);
            pages_.erase(page);
        }
        try {
            runner.map_canonical_page(base, pending.descriptor, pending.offset,
                initial ? RunnerClient::CanonicalTarget::Empty
                        : RunnerClient::CanonicalTarget::PrivateMirror);
        } catch (const RunnerResponseError&) {
            canonical_pages_.erase(base);
            rebuild_canonical_mirror(memory, base);
            return true;
        }
        // A permitted offer already validated this pin under the current
        // lease. Retain the previous stamp for the other pages so the next
        // refresh can still check changes since their last validation.
        if (!pending.permitted)
            canonical_observer_stamp_.reset();
        acknowledge_page(base);
        return true;
    }

    bool map(std::uint32_t base, unsigned permissions)
    {
        try {
            runner.map(base, permissions);
            return true;
        } catch (const RunnerResponseError& error) {
            const auto code = error.code().value();
            if (base >= low_address_limit ||
                (code != EPERM && code != EACCES && code != EADDRNOTAVAIL))
                throw;
            blocked_low_pages_mask_ |= low_page_bit(base);
            return false;
        }
    }

    struct MirrorAccess {
        unsigned armed;
        unsigned granted;

        bool guarded() const
        {
            return armed == (ILEMU_A32_READ | ILEMU_A32_WRITE_GUARD) ||
                   armed == (ILEMU_A32_READ | ILEMU_A32_TRACKED_WRITE_GUARD);
        }
    };

    MirrorAccess mirror_access(const NativePageState& page,
        const std::shared_ptr<DataAliasBacking>& alias) const
    {
        constexpr unsigned rw = ILEMU_A32_READ | ILEMU_A32_WRITE;
        if (!alias && page.permissions == rw) {
            if (runner.has_write_guards() && page.private_write_safe && !page.shared_storage) {
                const auto granted = runner.inline_batch_limit() != 0
                    ? rw | ILEMU_A32_PRIVATE_WRITE_GRANTED : rw;
                return { ILEMU_A32_READ | ILEMU_A32_WRITE_GUARD, granted };
            }
            // Only a snapshot is writable here, never a live shared backing.
            // Publish through the normal three-way merge at the next boundary.
            if (runner.has_tracked_write_guards() && page.shared_storage && page.external_write_token)
                return { ILEMU_A32_READ | ILEMU_A32_TRACKED_WRITE_GUARD,
                         rw | ILEMU_A32_TRACKED_WRITE_GUARD };
        }
        return { page.permissions & ~unsigned(ILEMU_A32_WRITE), page.permissions };
    }

    MirrorAccess mirror_access(const MirrorPage& page) const
    {
        return mirror_access(page, page.alias);
    }

    static bool data_alias_eligible(std::uint32_t base, const NativePageState& page)
    {
        return base >= ILEMU_A32_ALIAS_MIN_ADDRESS &&
            (page.permissions & (ILEMU_A32_READ | ILEMU_A32_EXEC)) == ILEMU_A32_READ;
    }

    std::shared_ptr<DataAliasBacking> ensure_data_alias(NativeMemoryLease& memory,
        std::uint32_t base, NativePage& snapshot)
    {
        const auto storage = snapshot.shared_storage;
        if (!storage)
            return {};
        bool writable = (snapshot.permissions & ILEMU_A32_WRITE) != 0;
        bool has_peer = false, dirty = false;
        bool eligible = runner.supports_data_alias() && data_alias_eligible(base, snapshot);
        std::shared_ptr<DataAliasBacking> alias;
        for (auto entry = find_shared_page({ storage, false, 0 });
            entry != shared_pages_.end() && entry->key.aliases(storage); ++entry) {
            dirty |= entry->page->second.dirty;
            if (entry->key.base == base)
                continue;
            has_peer = true;
            const auto& peer = entry->page->second;
            writable |= (peer.permissions & ILEMU_A32_WRITE) != 0;
            eligible &= data_alias_eligible(entry->key.base, peer);
            if (peer.alias && !alias)
                alias = peer.alias;
        }
        if (!has_peer)
            return {};
        if (!eligible) {
            if (writable || alias)
                throw std::runtime_error("native-a32 cannot mirror these writable guest aliases");
            return {};
        }
        if (alias)
            return alias;

        // Even a clean-looking peer can have a pending tracked-write report.
        require_settled_writes(memory);
        if (dirty) {
            publish_writes(memory);
            auto current = memory.refresh_page(base);
            if (!current || current->shared_storage != storage)
                throw std::runtime_error("native-a32 alias changed during promotion");
            snapshot = std::move(*current);
            // COW writeback can erase even unrelated entries from the sorted
            // vector. Recheck membership and eligibility on the now-clean set.
            return ensure_data_alias(memory, base, snapshot);
        }
        alias = std::make_shared<DataAliasBacking>(snapshot.bytes);
        for (auto entry = find_shared_page({ storage, false, 0 });
            entry != shared_pages_.end() && entry->key.aliases(storage); ++entry) {
            if (entry->key.base == base)
                continue;
            const auto peer_base = entry->key.base;
            unmap_preserved_for_probe(peer_base, native_page_size);
            runner.unmap(peer_base);
            runner.map_data_alias(peer_base, alias->fd);
            entry->page->second.alias = alias;
            entry->page->second.bytes.clear(); // DataAliasBacking owns the sole merge image.
        }
        has_mapped_data_alias_ = true;
        return alias;
    }

    std::exception_ptr publish_data_alias(NativeMemoryLease& memory, MirrorPage& mirror)
    {
        auto& backing = *mirror.alias;
        alias_writers_.clear();
        for (auto entry = find_shared_page({ mirror.shared_storage, false, 0 });
            entry != shared_pages_.end() && entry->key.aliases(mirror.shared_storage); ++entry) {
            if (entry->page->second.dirty)
                alias_writers_.push_back(entry->key.base);
        }
        const auto base = alias_writers_.front();
        auto update = runner.pull_and_protect(base, mirror_access(pages_.at(base)).armed);
        if (!memory.commit_dirty_aliases(alias_writers_, backing.image, update.bytes))
            throw std::runtime_error("native-a32 could not publish guest alias writes");
        backing.image = update.bytes;
        backing.writers = 0;
        auto writers = std::span(alias_writers_).subspan(1);
        std::array<IlemuA32Range, RunnerClient::vm_batch_size> protections;
        while (!writers.empty()) {
            const auto count = std::min(writers.size(), protections.size());
            for (std::size_t i = 0; i < count; ++i)
                protections[i] = { writers[i], ILEMU_A32_PAGE_SIZE, mirror_access(pages_.at(writers[i])).armed };
            try {
                runner.protect_ranges(std::span(protections).first(count));
            } catch (...) {
                if (!update.protection_error)
                    update.protection_error = std::current_exception();
                break;
            }
            writers = writers.subspan(count);
        }
        for (const auto writer : alias_writers_) {
            const auto entry = pages_.checked_find(writer);
            entry->second.dirty = false;
            finish_writeback(memory, entry);
        }
        return update.protection_error;
    }

    std::vector<SharedPage>::iterator find_shared_page(SharedKey key)
    {
        // New storage identities usually append. Alias scans need only
        // the first physical match, regardless of VA or private-file tag.
        if (shared_pages_.empty() || key.storage > shared_pages_.back().key.storage)
            return shared_pages_.end();
        if (!key.private_file && !key.base)
            return std::lower_bound(shared_pages_.begin(), shared_pages_.end(), key.storage,
                [](const SharedPage& entry, std::uint64_t id) { return entry.key.storage < id; });
        if (shared_pages_.back().key < key)
            return shared_pages_.end();
        return std::lower_bound(shared_pages_.begin(), shared_pages_.end(), key,
            [](const SharedPage& entry, SharedKey target) { return entry.key < target; });
    }

    void erase_shared_page(MirrorPageMap::iterator page)
    {
        if (!page->second.shared_storage && !page->second.external_write_token)
            return;
        if (!page->second.external_write_token)
            std::erase(untracked_shared_pages_, page->first);
        shared_pages_.erase(find_shared_page(shared_key(page->second, page->first)));
    }

    void update_shared_page(MirrorPageMap::iterator page)
    {
        const auto& snapshot = page->second;
        if (!snapshot.shared_storage && !snapshot.external_write_token)
            return;
        const auto key = shared_key(snapshot, page->first);
        const auto index = find_shared_page(key);
        const SharedPage shared { key, page, snapshot.external_write_token.get(),
            snapshot.external_write_generation };
        if (index != shared_pages_.end() && index->key == key) {
            if (!index->write_token && shared.write_token)
                std::erase(untracked_shared_pages_, page->first);
            else if (index->write_token && !shared.write_token)
                untracked_shared_pages_.push_back(page->first);
            *index = shared;
        } else {
            shared_pages_.insert(index, shared);
            if (!shared.write_token)
                untracked_shared_pages_.push_back(page->first);
        }
    }

    void replace(NativeMemoryLease& memory, MirrorPageMap::iterator page, NativePage&& updated,
        bool runner_has_current_bytes = false, bool grant_write = false)
    {
        const auto base = page->first;
        auto& old = page->second;
        patch_fast_traps(base, updated);
        // Borrow the existing pin for an unchanged mapping. Only an actual
        // alias transition needs to acquire and transfer another reference.
        const bool reconsider = old.shared_storage != updated.shared_storage ||
            (old.permissions != updated.permissions && (!old.alias || !data_alias_eligible(base, updated)));
        std::shared_ptr<DataAliasBacking> replacement;
        if (reconsider && updated.shared_storage)
            replacement = ensure_data_alias(memory, base, updated);
        const auto& alias = reconsider ? replacement : old.alias;
        if (alias != old.alias) {
            // Even attachment to an established alias replaces this mirror.
            require_settled_writes(memory);
            unmap_preserved_for_probe(base, native_page_size);
            runner.unmap(base);
            if (alias) {
                runner.map_data_alias(base, alias->fd);
                if (alias_writers_.capacity() < pages_.size())
                    alias_writers_.reserve(std::max(std::size_t {16}, pages_.size() * 2));
            } else {
                runner.map_and_push(base, mirror_access(updated, alias).armed, updated.bytes);
            }
        } else if (const auto mode = mirror_access(updated, alias);
                   grant_write || mode.armed != mirror_access(old).armed) {
            runner.protect(base, grant_write ? mode.granted : mode.armed);
        }
        // An attach via a guest fault can occur while a sibling is dirty.
        // Never replace that in-flight physical image with a canonical snapshot.
        bool same_image = false;
        if (alias) {
            if (!alias->writers && !same_page(updated.bytes, alias->image)) {
                runner.push(base, updated.bytes);
                alias->image = updated.bytes;
            }
        } else if (!runner_has_current_bytes && !old.alias) {
            same_image = old.bytes.retained() && same_page(updated.bytes, old.bytes.view());
            if (!same_image)
                runner.push(base, updated.bytes);
        }
        const bool reindex = old.shared_storage != updated.shared_storage ||
            (!old.shared_storage && old.storage != updated.storage);
        const bool update_index = reindex || old.external_write_token != updated.external_write_token ||
            old.external_write_generation != updated.external_write_generation;
        if (reindex || (old.external_write_token && !updated.external_write_token && !old.shared_storage))
            erase_shared_page(page);
        if (old.storage != updated.storage || old.permissions != updated.permissions)
            old.writebacks = 0;
        if (reconsider)
            old.alias = std::move(replacement);
        static_cast<NativePageState&>(old) = std::move(updated);
        if (old.alias)
            old.bytes.clear();
        else
            old.bytes.reset(std::move(updated), same_image);
        if (update_index)
            update_shared_page(page);
        if (grant_write)
            record_dirty(page);
    }

    void sync_layout()
    {
        if (layout_generation_ != runner.layout_generation()) {
            clear_ranges_.clear();
            layout_generation_ = runner.layout_generation();
        }
    }

    void remember_clear(std::uint32_t base, std::uint32_t size)
    {
        sync_layout();
        auto end = base + size;
        auto it = clear_ranges_.lower_bound(base);
        if (it != clear_ranges_.begin() && std::prev(it)->second >= base)
            --it;
        while (it != clear_ranges_.end() && it->first <= end) {
            base = std::min(base, it->first);
            end = std::max(end, it->second);
            it = clear_ranges_.erase(it);
        }
        if (clear_ranges_.size() >= 256)
            clear_ranges_.clear();
        clear_ranges_.emplace(base, end);
    }

    std::map<std::uint32_t, std::uint32_t> clear_ranges_;
    std::uint64_t layout_generation_ = 0;
    std::uint32_t last_read_ = 0, last_fetch_ = 0;
    bool read_shadow_enabled_ = runner.supports_read_shadow();
    std::map<std::uint32_t, NativePage> read_shadows_;
    MirrorPageMap pages_;
    std::vector<NativeFastTrapSite> fast_traps_;
    std::optional<IlemuA32TrampolineTable> trampoline_table_;
    std::exception_ptr trim_error_;
    std::vector<SharedPage> shared_pages_;
    std::vector<std::uint32_t> untracked_shared_pages_;
    std::optional<std::uint64_t> tracked_generation_;
    // Entries stay put across sparse/dense leaf changes. A dirty mirror
    // is published or removed from the journal before it can be erased.
    std::vector<MirrorPageMap::iterator> dirty_pages_;
    std::vector<std::uint32_t> alias_writers_;
    std::vector<Extent> extents_, preserved_immutable_;

    // Non-overlapping extents are ordered by both base and end.
    std::vector<Extent>::iterator first_preserved_after(std::uint32_t base)
    {
        if (preserved_immutable_.empty() || base >= preserved_immutable_.back().end())
            return preserved_immutable_.end();
        if (base < preserved_immutable_.front().end())
            return preserved_immutable_.begin();
        return std::ranges::upper_bound(preserved_immutable_, base, {}, &Extent::end);
    }

    bool unmap_preserved_for_probe(std::uint32_t base, std::uint32_t size)
    {
        const auto end = std::uint64_t { base } + size;
        auto first = first_preserved_after(base);
        auto last = first;
        while (last != preserved_immutable_.end() && last->base < end)
            ++last;
        if (first == last)
            return false;
        unmap_extents(preserved_immutable_,
            static_cast<std::size_t>(first - preserved_immutable_.begin()),
            static_cast<std::size_t>(last - preserved_immutable_.begin()));
        return true;
    }

    // Every structural edit invalidates all cached vector addresses.
    std::array<Extent*, 4> extents_mru_ {};
    std::uint32_t gap_begin_ = 0, gap_end_ = 0;
    std::size_t gap_next_ = 0;
    void reset_extent_cache() noexcept
    {
        extents_mru_.fill(nullptr);
        gap_end_ = 0;
    }
    std::vector<Extent>::iterator extent_lower_bound(std::uint32_t base) noexcept
    {
        // A demand miss has usually just located both neighbors in extent_at.
        if (base >= gap_begin_ && base < gap_end_)
            return extents_.begin() + static_cast<std::ptrdiff_t>(gap_next_);
        if (extents_.empty() || base <= extents_.front().base)
            return extents_.begin();
        if (base > extents_.back().base)
            return extents_.end();
        return std::ranges::lower_bound(extents_, base, {}, &Extent::base);
    }

    // No extent edits occur while staging neighboring pages. Clip the
    // entire batch once, including stale extents awaiting revocation.
    std::uint32_t extent_free_end(std::uint32_t base) noexcept
    {
        if (base >= gap_begin_ && base < gap_end_)
            return gap_end_;
        if (extents_.empty() || base >= extents_.back().end())
            return UINT32_MAX; // The runner requires a representable end.
        const auto next = extent_lower_bound(base);
        if (next != extents_.begin() && std::prev(next)->end() > base)
            return base;
        return next == extents_.end() ? UINT32_MAX : next->base;
    }
    // Invalidation is noexcept. Overflow switches to the authoritative
    // stale flags rather than allocating or losing a revocation.
    std::array<std::uint32_t, 16> stale_keys_;
    std::size_t stale_count_ = 0;

    void mark_stale(Extent& extent) noexcept
    {
        if (std::exchange(extent.stale, true) || stale_count_ > stale_keys_.size())
            return;
        if (stale_count_ < stale_keys_.size())
            stale_keys_[stale_count_] = extent.base;
        ++stale_count_;
    }

    std::optional<MirrorImage::View> extent_code(std::uint32_t base)
    {
        const auto* extent = extent_at(base);
        if (!extent || extent->stale || !(extent->permissions & ILEMU_A32_EXEC))
            return {};
        return MirrorImage::View { extent->bytes.get() + (base - extent->base), native_page_size };
    }

    [[gnu::always_inline]] Extent* extent_at(std::uint32_t address) noexcept
    {
        // Extents cannot wrap. Unsigned subtraction tests both live bounds,
        // including a prefix shortened in place by a first write.
        if (auto* first = extents_mru_[0]; first && address - first->base < first->size)
            return first;
        // Cache a whole hole for consecutive data misses and read-ahead.
        // Stale extents still occupy their addresses until the UNMAP.
        if (address >= gap_begin_ && address < gap_end_)
            return nullptr;
        if (extents_.empty())
            return nullptr;
        // Heap and stack writes often alternate across the immutable image.
        // Neither exterior gap needs a search or eviction of an interior gap.
        if (address < extents_.front().base || address >= extents_.back().end())
            return nullptr;
        // A hot code/data pair can alternate with dyld and a framework.
        // Keep all four probes ahead of the out-of-line binary search.
        for (std::size_t i = 1; i < extents_mru_.size(); ++i) {
            auto* extent = extents_mru_[i];
            if (!extent)
                break;
            if (address - extent->base < extent->size) {
                std::swap(extents_mru_[0], extents_mru_[i]);
                return extent;
            }
        }
        return find_extent(address);
    }

    [[gnu::noinline]] Extent* find_extent(std::uint32_t address) noexcept
    {
        auto it = std::ranges::upper_bound(extents_, address, {}, &Extent::base);
        // Both exterior gaps returned above. An interior gap is bounded
        // by two live, representable page addresses.
        if (address >= std::prev(it)->end()) {
            gap_begin_ = static_cast<std::uint32_t>(std::prev(it)->end());
            gap_end_ = it->base;
            gap_next_ = static_cast<std::size_t>(it - extents_.begin());
            return nullptr;
        }
        std::move_backward(extents_mru_.begin(), extents_mru_.end() - 1, extents_mru_.end());
        return extents_mru_.front() = &*std::prev(it);
    }

    // Dense pins with a flat, one-based index. Erase moves the last pin.
    class CanonicalPages {
        using Page = NativeMemoryLease::CanonicalPage;
        using Index = std::uint16_t;
        static_assert(canonical_page_limit <= UINT16_MAX);
        std::vector<Page> pages_;
        std::vector<Index> slots_;

        static std::size_t home(std::uint32_t base, std::size_t mask) noexcept
        {
            const auto hash = (base / ILEMU_A32_PAGE_SIZE) * 0x9e3779b9U;
            return (hash ^ (hash >> 16U)) & mask;
        }

        std::size_t slot(std::uint32_t base) const noexcept
        {
            const auto mask = slots_.size() - 1;
            auto pos = home(base, mask);
            while (slots_[pos] && pages_[slots_[pos] - 1U].base != base)
                pos = (pos + 1) & mask;
            return pos;
        }

        void reserve_one()
        {
            if (size() == canonical_page_limit)
                throw std::length_error("native-a32 canonical page limit");
            if (size() == pages_.capacity()) {
                const auto capacity = std::min(canonical_page_limit, size() + size() / 3 + 8);
                pages_.reserve(capacity);
            }
            if ((size() + 1) * 4 <= slots_.size() * 3)
                return;
            slots_.assign(std::max<std::size_t>(16, 2 * slots_.size()), 0);
            for (std::size_t i = 0; i < size(); ++i)
                slots_[slot(pages_[i].base)] = static_cast<Index>(i + 1);
        }

    public:
        std::size_t size() const noexcept { return pages_.size(); }
        bool empty() const noexcept { return pages_.empty(); }
        std::span<Page> dense() noexcept { return pages_; }
        bool contains(std::uint32_t base) const noexcept
        {
            return !empty() && slots_[slot(base)] != 0;
        }
        Page* find(std::uint32_t base) noexcept
        {
            if (empty())
                return nullptr;
            const auto index = slots_[slot(base)];
            return index ? &pages_[index - 1U] : nullptr;
        }
        Page& at(std::uint32_t base)
        {
            if (auto* page = find(base))
                return *page;
            throw std::out_of_range("native-a32 missing canonical page");
        }
        Page& insert(Page&& page)
        {
            // Reserving dense storage can move pins but only a rehash
            // changes the open slot for this base.
            const auto capacity = slots_.size();
            auto pos = capacity ? slot(page.base) : 0;
            if (capacity && slots_[pos])
                return pages_[slots_[pos] - 1U];
            reserve_one();
            if (capacity != slots_.size())
                pos = slot(page.base);
            pages_.push_back(std::move(page));
            slots_[pos] = static_cast<Index>(size());
            return pages_.back();
        }
        void erase(std::uint32_t base)
        {
            if (empty())
                return;
            auto hole = slot(base);
            const auto index = slots_[hole];
            if (!index)
                return;
            if (index != size()) {
                slots_[slot(pages_.back().base)] = index;
                pages_[index - 1U] = std::move(pages_.back());
            }
            pages_.pop_back();
            // Close the probe chain, including clusters that wrap at zero.
            const auto mask = slots_.size() - 1;
            for (auto pos = (hole + 1) & mask; slots_[pos]; pos = (pos + 1) & mask) {
                const auto start = home(pages_[slots_[pos] - 1U].base, mask);
                if (((hole - start) & mask) < ((pos - start) & mask)) {
                    slots_[hole] = slots_[pos];
                    hole = pos;
                }
            }
            slots_[hole] = 0;
        }
        void swap(CanonicalPages& other) noexcept
        {
            pages_.swap(other.pages_);
            slots_.swap(other.slots_);
        }
        void clear() noexcept
        {
            CanonicalPages released;
            swap(released);
        }
    };
    CanonicalPages canonical_pages_;
    std::optional<CanonicalScan> canonical_scan_;
    std::vector<std::uint32_t> canonical_changes_;
    std::optional<std::uint32_t> full_next_;
    std::optional<std::uint32_t> range_next_;
    std::uint64_t range_end_ = 0;
    std::optional<SharedKey> shared_next_;
    std::optional<std::uint64_t> shared_sample_;
    bool discard_untracked_ = false;
    std::size_t released_since_trim_ = 0;
    std::optional<NativeMemoryLease::CanonicalObserverStamp> canonical_observer_stamp_;
    struct Allocation { std::uint32_t base; std::uint64_t end; };
    std::array<Allocation, 64> allocations_ {};
    std::size_t next_allocation_ = 0;
    std::uint32_t last_private_store_ = 0;
    unsigned consecutive_private_stores_ = 0;
    // Drain at most two candidates per turn. A full queue defers new candidates.
    std::array<std::uint32_t, 512> hot_pages_;
    std::size_t hot_page_count_ = 0;
    bool has_mapped_data_alias_ = false;
    std::uint64_t blocked_low_pages_mask_ { };
    std::array<NativeHostLoad, ILEMU_A32_MAX_HOST_LOADS> private_loads_ {};
    std::size_t private_load_count_ {};
    std::optional<std::uint32_t> probed_image_;
    std::optional<std::uint64_t> descriptor_generation_;
    using HintEntry = std::pair<std::uint64_t, ExclusiveHint>;
    std::vector<HintEntry> exclusive_hints_;
};

} // namespace ilemu::execution::native_a32
