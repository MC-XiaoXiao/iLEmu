// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space.hpp"
#include "foundation/dyld_shared_cache.hpp"

#include <algorithm>
#include <limits>
#include <map>

namespace ilemu {

SharedImmutableCodeDomain::SharedImmutableCodeDomain(const DyldSharedCache& cache)
    : cache_generation{cache.generation_identity()}
{
    static_assert(AddressSpace::page_size == 4096);
    static std::atomic<std::uint64_t> next_id{1};
    do {
        domain_id = next_id.fetch_add(1, std::memory_order_relaxed);
    } while (!domain_id);
    std::array<std::unique_ptr<Chunk>, 1024> directory;
    const auto files = cache.files();
    for (std::size_t i = 0; i < files.size(); ++i) {
        const auto file = files[i];
        for (const auto& range : file.mappings) {
            if ((range.initial_protection & 7U) != 5U || !range.size ||
                range.address > UINT32_MAX || range.size > (1ULL << 32) - range.address ||
                ((range.address | range.size | range.file_offset) & 4095U))
                continue;
            auto view = cache.immutable_file_view_at(i);
            if (!view || view->content_identity() != file.content_identity ||
                range.file_offset > view->size() || range.size > view->size() - range.file_offset)
                continue;
            const auto end = range.address + range.size;
            intervals.push_back({static_cast<std::uint32_t>(range.address), end,
                range.file_offset, std::move(view), file.content_identity,
                sha256(file.content_identity.digest)});
            for (auto base = range.address; base < end; base += AddressSpace::page_size) {
                auto& chunk = directory[base >> 22];
                if (!chunk)
                    chunk = std::make_unique<Chunk>();
                auto& entry = (*chunk)[(base >> 12) & 1023U];
                if (entry.interval) {
                    // Ambiguous subcache layout. Fail closed for this session.
                    intervals.clear();
                    page_count = 0;
                    return;
                }
                entry = {static_cast<std::uint32_t>(intervals.size()),
                    static_cast<std::uint32_t>(page_count++)};
            }
        }
    }
    for (std::size_t i = 0; i < directory.size(); ++i)
        pages[i] = std::move(directory[i]);
}

void AddressSpace::set_immutable_code_cache(std::shared_ptr<SharedImmutableCodeCache> cache)
{
    auto lock = write_lock();
    if (!immutable_cache_)
        immutable_cache_ = std::move(cache);
}

void AddressSpace::disable_immutable_execution()
{
    auto lock = write_lock();
    immutable_debug_disabled_.store(true);
    if (guard_storage_ && guard_storage_->revoke())
        mutex_.interrupt_all_leases();
}

void AddressSpace::observe_immutable_mapping_locked(std::uint32_t address,
    const FileMapping& mapping, MemoryPermission permissions,
    const std::shared_ptr<const DyldSharedCache>& generation)
{
    if (!generation) {
        immutable_change_locked(address, mapping.end, true);
        return;
    }
    immutable_change_locked(address, mapping.end);
    if (!guard_storage_) {
        // The mapping thread acquired the publication mutex before taking
        // the VM gate. Neither the domain nor its generation changes again.
        guard_storage_ = std::make_unique<SharedImmutableCodeGuard>(*immutable_cache_);
    }
    auto& guard = *guard_storage_;
    immutable_guard_.store(&guard, std::memory_order_release);
    immutable_cache_->loaded.store(true, std::memory_order_release);
    const auto reject = [&] {
        if (guard.reject_mapping())
            mutex_.interrupt_all_leases();
    };
    const auto& domain = *guard.domain;
    if (domain.cache_generation != generation->generation_identity() ||
        generation != immutable_cache_->generation) {
        reject();
        return;
    }
    // Only the exact unslid placement of a cache member is admissible.
    const auto files = generation->files();
    for (std::size_t i = 0; i < files.size(); ++i) {
        const auto file = files[i];
        if (file.content_identity != mapping.backing->content_identity)
            continue;
        for (const auto& range : file.mappings) {
            if (mapping.file_offset < range.file_offset ||
                mapping.file_offset - range.file_offset >= range.size)
                continue;
            if (address != range.address + (mapping.file_offset - range.file_offset) ||
                mapping.end > range.address + range.size ||
                generation->immutable_file_view_at(i) != mapping.backing->immutable_file_view)
                reject();
            else if (permissions != (MemoryPermission::Read | MemoryPermission::Execute))
                immutable_change_locked(address, mapping.end, true);
            return;
        }
    }
    // Some generations map an auxiliary non-executable tail beyond the table.
    if (has_permission(permissions, MemoryPermission::Execute))
        reject();
}

bool AddressSpace::immutable_domain_contains(std::uint32_t pc) const noexcept
{
    const auto* guard = immutable_guard();
    if (!guard || guard->revoked.load() || immutable_debug_disabled())
        return false;
    const auto* page = guard->domain->page(pc);
    return page && !guard->test(guard->excluded_pages, page->bit) &&
        !guard->cache.is_globally_excluded(page->bit);
}

bool AddressSpace::verify_canonical_immutable_domain()
{
    const auto* current = immutable_guard();
    if (!current || current->revoked.load(std::memory_order_acquire) || immutable_debug_disabled())
        return false;
    if (current->domain_verified.load(std::memory_order_acquire))
        return true;

    auto lock = metadata_lock();
    auto* guard = immutable_guard_.load(std::memory_order_acquire);
    if (!guard || guard->revoked.load() || guard->mismatched || immutable_debug_disabled())
        return false;
    if (guard->domain_verified.load())
        return true;
    const auto retry = [guard] {
        guard->cache.domain_retry_count.fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    const auto exclude = [&](std::uint32_t address) {
        if (guard->exclude(guard->domain->page(address)->bit))
            mutex_.interrupt_all_leases();
        return !guard->revoked.load();
    };
    const auto reject = [&] {
        if (guard->reject_mapping())
            mutex_.interrupt_all_leases();
        return false;
    };
    if (guard->domain->intervals.empty())
        return reject();
    for (const auto& interval : guard->domain->intervals) {
        // Compare offsets once per contiguous mapping. Both advance byte for byte.
        std::uint64_t cursor = interval.guest_start;
        auto mapping = file_mappings_.upper_bound(interval.guest_start);
        if (mapping == file_mappings_.begin())
            return retry();
        --mapping;
        while (cursor < interval.guest_end) {
            if (mapping == file_mappings_.end() || mapping->first > cursor ||
                mapping->second.end <= cursor)
                return retry();
            const auto& file = mapping->second;
            const auto limit = std::min(file.end, interval.guest_end);
            const auto offset = interval.file_offset + (cursor - interval.guest_start);
            if (file.mode != PageMappingMode::CopyOnWrite ||
                file.transform || !file.backing ||
                file.backing->immutable_file_view != interval.view ||
                file.backing->content_identity != interval.identity ||
                file.file_offset > offset || offset - file.file_offset != cursor - mapping->first ||
                file.backing->end_offset < offset + (limit - cursor))
                return reject();
            cursor = limit;
            ++mapping;
        }
        // A whole-range write query would miss a single writable subrange.
        for (std::uint64_t base = interval.guest_start; base < interval.guest_end; base += page_size) {
            const auto address = static_cast<std::uint32_t>(base);
            if (!range_accessible_locked(address, page_size, MemoryPermission::Read | MemoryPermission::Execute) ||
                range_accessible_locked(address, page_size, MemoryPermission::Write)) {
                if (!exclude(address))
                    return false;
            }
        }
        for (auto it = pages_->pages.lower_bound(interval.guest_start);
             it != pages_->pages.end() && it->first < interval.guest_end; ++it) {
            const auto& page = it->second;
            const auto offset = interval.file_offset + (it->first - interval.guest_start);
            if (!page.backing || !page.file_cached || page.shared_writable ||
                page.copy_may_observe_shared || page.file_writeback_capable ||
                page.backing->shared_write_tracking_enabled() || !page.backing->has_immutable_bytes() ||
                page.backing->bytes().data() != interval.view->range(offset, page_size).data() ||
                page.instructions) {
                if (!exclude(it->first))
                    return false;
            }
        }
    }
    // Includes inherited exclusions and pages excluded before verification.
    for (std::size_t i = 0; i < guard->excluded_pages.size(); ++i) {
        if (guard->excluded_pages[i].load() & guard->cache.published_pages[i].load())
            return reject();
    }
    guard->cache.domain_verified_count.fetch_add(1, std::memory_order_relaxed);
    guard->activated.store(true, std::memory_order_release);
    guard->domain_verified.store(true, std::memory_order_release);
    return true;
}

// The VM write gate has interrupted and drained execution leases. Direct
// links may reach any canonical page, even one never dispatched locally.
void AddressSpace::immutable_change_locked(std::uint32_t first, std::uint64_t end, bool exclude)
{
    auto* guard = guard_storage_.get();
    if (!guard || guard->revoked.load() || first >= end)
        return;
    const bool active = guard->activated.load(std::memory_order_acquire);
    if (!active && !exclude)
        return;
    const auto already_excluded = [guard](std::uint32_t bit) noexcept {
        return guard->test(guard->excluded_pages, bit) &&
            guard->cache.is_globally_excluded(bit);
    };
    const auto revoke_active = [&] {
        if (guard->revoke()) {
            guard->cache.active_revoked_count.fetch_add(1, std::memory_order_relaxed);
            mutex_.interrupt_all_leases();
        }
    };
    first &= ~(page_size - 1U);
    if (end <= std::uint64_t{first} + page_size) {
        if (const auto* page = guard->domain->page(first)) {
            if (already_excluded(page->bit)) {
                guard->cache.excluded_already_count.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (active) {
                // Fine-grained page mutation (e.g. lazy HLE overlay) on an unpublished
                // page can exclude just this page safely via Dekker seq_cst ordering;
                // only a conflict with published_pages revokes the process.
                if (exclude) {
                    if (guard->exclude(page->bit)) {
                        guard->cache.active_revoked_count.fetch_add(1, std::memory_order_relaxed);
                        mutex_.interrupt_all_leases();
                    }
                } else {
                    revoke_active();
                }
            } else if (guard->exclude(page->bit)) {
                mutex_.interrupt_all_leases();
            }
        }
        return;
    }
    for (const auto& interval : guard->domain->intervals) {
        if (first >= interval.guest_end || end <= interval.guest_start)
            continue;
        const auto limit = std::min(end, interval.guest_end);
        const auto range_start = std::max<std::uint64_t>(first, interval.guest_start);
        if (active) {
            bool all_excluded = true;
            for (std::uint64_t base = range_start; base < limit; base += page_size) {
                if (!already_excluded(guard->domain->page(static_cast<std::uint32_t>(base))->bit)) {
                    all_excluded = false;
                    break;
                }
            }
            if (all_excluded) {
                guard->cache.excluded_already_count.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            const auto pages_in_range = (limit - range_start + page_size - 1U) / page_size;
            if (exclude && pages_in_range <= 16U) {
                for (std::uint64_t base = range_start; base < limit; base += page_size) {
                    const auto bit = guard->domain->page(static_cast<std::uint32_t>(base))->bit;
                    if (already_excluded(bit))
                        continue;
                    if (guard->exclude(bit)) {
                        guard->cache.active_revoked_count.fetch_add(1, std::memory_order_relaxed);
                        mutex_.interrupt_all_leases();
                        return;
                    }
                }
                continue;
            }
            revoke_active();
            return;
        }
        for (std::uint64_t base = range_start; base < limit; base += page_size) {
            if (guard->exclude(guard->domain->page(static_cast<std::uint32_t>(base))->bit)) {
                mutex_.interrupt_all_leases();
                return;
            }
        }
    }
}

bool AddressSpace::overlay_instructions(
    std::span<const CopyInOperation> operations)
{
    if (operations.empty())
        return true;
    auto lock = write_lock();
    using Bytes = std::array<std::byte, page_size>;
    std::map<std::uint32_t, std::shared_ptr<Bytes>> prepared;
    // Preflight and prepare all pages before publishing any replacement.
    for (const auto& operation : operations) {
        if (operation.data.empty())
            continue;
        const auto end = static_cast<std::uint64_t>(operation.address) +
                         operation.data.size();
        if (end > std::uint64_t { std::numeric_limits<std::uint32_t>::max() } +
                      1U ||
            !range_accessible_locked(operation.address, operation.data.size(),
                MemoryPermission::Execute))
            return false;
        for (std::uint64_t current = operation.address; current < end;) {
            const auto base =
                static_cast<std::uint32_t>(current) & ~(page_size - 1U);
            const auto offset = static_cast<std::size_t>(current - base);
            const auto count =
                std::min<std::size_t>(page_size - offset, end - current);
            const auto* page = find_page_locked(base);
            if (!page || !page->backing || page->shared_writable ||
                page->backing->shared_write_tracking_enabled() ||
                range_accessible_locked(
                    base, page_size, MemoryPermission::Write))
                return false;
            auto [entry, inserted] = prepared.try_emplace(base);
            if (inserted) {
                const auto backing_read = page->backing->lock_instruction_read(
                    !page->instructions && page->externally_mutable_backing());
                entry->second = std::make_shared<Bytes>(
                    page->instructions ? *page->instructions
                                       : page->backing->copy_bytes());
            }
            std::copy_n(operation.data.data() + (current - operation.address),
                count, entry->second->data() + offset);
            current += count;
        }
    }
    ensure_unique_page_map_locked();
    for (auto& [base, bytes] : prepared) {
        // mark_written_batch_locked passes exclude=true for this entire page.
        mark_written_locked(base, page_size);
        atlas_pages_.erase(base);
        find_page_locked(base)->instructions = std::move(bytes);
        refresh_jit_page_locked(base);
    }
    return true;
}

} // namespace ilemu
