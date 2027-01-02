/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "execution/native_memory.hpp"
#include "execution/native_dispatch.hpp"
#include "foundation/address_space.hpp"
#include "foundation/file_page_transform.hpp"
#include "foundation/native_host_load_guard.hpp"
#include "foundation/native_canonical_storage.hpp"
#include "jit_backend_capabilities.hpp"
#include "native_file_visibility.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <iterator>
#include <limits>
#include <new>
#include <shared_mutex>
#include <utility>

#if defined(__ANDROID__)
#include <pthread.h>
#include <system_error>
#endif

namespace ilemu {
namespace {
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
        const auto* page = memory_.find_page_locked(base);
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
            file.transform || !file.backing || file.backing->immutable_snapshot)
            return false;
        const auto& view = file.backing->immutable_file_view;
        if (!view || file.file_offset > view->size() ||
            end - start > view->size() - file.file_offset)
            return false;
        const auto offset = file.file_offset + (base - start);
        if (offset + size > file.backing->end_offset ||
            view->bytes().data() + offset != bytes)
            return false;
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
        for (auto va = base + page_size; va < end; va += page_size)
            if ((memory_.page_permission_locked(va / page_size) & 7U) != guest)
                return false;
        if (!memory_.all_resident_pages_locked(base, end, [&](std::uint32_t va, const Page& page) {
                return page.file_cached && page.backing && !page.instructions &&
                    !has_writable_aliases(page) && !page.write_generation &&
                    page.backing->bytes().data() == bytes + (va - base);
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
        const auto flags = memory_.page_permission_locked(base / page_size);
        const auto guest = flags & 7U;
        if (!(guest & unsigned(access)) ||
            (guest != 1U && guest != 3U && guest != 5U))
            return {};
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
        // A normal 1 MiB offer fits in one permission chunk. Equal adjacent
        // bytes prove the whole clipped range has the base page's flags.
        const auto lo = min_va / page_size;
        const auto hi = max_va / page_size;
        const auto& chunk = memory_.page_permissions_[lo / page_permission_chunk_size];
        if (lo / page_permission_chunk_size == (hi - 1U) / page_permission_chunk_size &&
            chunk && std::memcmp(chunk->data() + lo % page_permission_chunk_size,
                chunk->data() + lo % page_permission_chunk_size + 1, hi - lo - 1U) == 0) {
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
        return mirror_page(base, memory_.find_page_locked(base), false);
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
        if (translated_permissions(base, page) != snapshot.permissions)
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

    std::size_t offer_anonymous_range(std::uint32_t base, std::span<CanonicalPage> result) override
    {
        constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
        auto* first = memory_.find_page_locked(base);
        if (result.size() < 2 || !canonical_enabled() || base < 0x10000U ||
            base != native_page_base(base) || !canonical_eligible_page(base, first) ||
            first->backing->native_slot() || memory_.find_file_mapping_locked(base))
            return 0;
        const auto region = memory_.vm_map_.region_at_or_after(base);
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
                std::ranges::copy(page->backing->bytes(), slots[i]->bytes().begin());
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
    native_image_probe_address_ = address;
    native_layout_staging_exec_ = false;
}

void AddressSpace::set_native_fast_traps(std::vector<execution::NativeFastTrapSite> sites)
{
    auto lock = write_lock();
    const auto invalidate = [&](std::uint32_t base) {
        note_native_page_change_locked(base);
        native_write_tracked_pages_.erase_range(base, std::uint64_t { base } + page_size);
    };
    for (const auto& site : sites) {
        const auto old = std::ranges::find(native_fast_traps_, site.kind,
            &execution::NativeFastTrapSite::kind);
        const auto base = native_page_base(site.address);
        if (old == native_fast_traps_.end()) {
            native_fast_traps_.push_back(site);
        } else {
            if (*old == site)
                continue;
            const auto previous = native_page_base(old->address);
            if (previous != base)
                invalidate(previous);
            *old = site;
        }
        invalidate(base);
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
        if (arena.use_count() == 1)
            arena.reset();
        else
            arena->reclaim(min_run);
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
        native_write_tracked_pages_.clear();
        native_canonical_tracked_pages_.clear();
        native_canonical_dirty_all_.store(true, std::memory_order_relaxed);
    }
    retire_native_session(std::move(session));
    return true;
}

std::size_t AddressSpace::trim_idle_native_memory()
{
    ExclusiveAccess access { *this };
    reclaim_canonical_storage(4);
    if (native_memory_session_) {
        native_memory_session_->trim_idle();
        if (auto pool = native_memory_session_->pool.lock())
            pool->trim_idle();
    }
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
