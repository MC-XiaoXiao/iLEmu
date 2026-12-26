/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "foundation/content_identity.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <mutex>
#include <vector>

namespace Dynarmic::A32 {
class NativeCodeSlab;
}

namespace ilemu {
class DyldSharedCache;
class ImmutableFileView;
class JitCodeCacheReservation;

struct CanonicalFileInterval {
    std::uint32_t guest_start;
    std::uint64_t guest_end;
    std::uint64_t file_offset;
    std::shared_ptr<const ImmutableFileView> view;
    ContentIdentity identity;
    PortableExecutableIdentity executable_identity;
};

// One immutable sparse page directory per session. Each populated entry
// names both an interval and a dense bit position in each process guard.
struct SharedImmutableCodeDomain {
    struct Page {
        std::uint32_t interval{};
        std::uint32_t bit{};
    };
    using Chunk = std::array<Page, 1024>;
    explicit SharedImmutableCodeDomain(const DyldSharedCache& cache);
    [[nodiscard]] const Page* page(std::uint32_t pc) const noexcept
    {
        const auto& chunk = pages[pc >> 22];
        if (!chunk)
            return nullptr;
        const auto& entry = (*chunk)[(pc >> 12) & 1023U];
        return entry.interval ? &entry : nullptr;
    }

    std::uint64_t domain_id;
    ContentIdentity cache_generation;
    std::vector<CanonicalFileInterval> intervals;
    std::array<std::unique_ptr<const Chunk>, 1024> pages;
    std::size_t page_count{};
};

struct SharedImmutableCodeCache {
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__ANDROID__)
    static constexpr std::size_t capacity = 768U * 1024U * 1024U;
#else
    static constexpr std::size_t capacity = 128U * 1024U * 1024U;
#endif
    std::shared_ptr<Dynarmic::A32::NativeCodeSlab> slab;
    [[nodiscard]] bool contains_block(std::uint64_t descriptor) const noexcept;
    std::shared_ptr<JitCodeCacheReservation> reservation;
    // The guest chooses its cache at shared-region map time. Publish once,
    // retaining the parsed generation so future processes reuse its views.
    std::mutex mutex;
    std::atomic<bool> loaded{};
    std::shared_ptr<const DyldSharedCache> generation;
    std::shared_ptr<const SharedImmutableCodeDomain> domain;

    std::atomic<std::uint64_t> domain_verified_count{};
    std::atomic<std::uint64_t> domain_retry_count{};
    std::atomic<std::uint64_t> domain_rejected_count{};
    std::atomic<std::uint64_t> cert_failed_count{};
    std::atomic<std::uint64_t> excluded_pages_marked{};
    std::atomic<std::uint64_t> active_revoked_count{};
    std::atomic<std::uint64_t> excluded_already_count{};

    using Bitmap = std::vector<std::atomic<std::uint64_t>>;
    Bitmap global_excluded_pages;
    Bitmap published_pages;

    static bool test(const Bitmap& bits, std::uint32_t bit) noexcept
    {
        return (bits[bit / 64].load() >> (bit % 64)) & 1U;
    }
    static bool set(Bitmap& bits, std::uint32_t bit) noexcept
    {
        const auto mask = std::uint64_t{1} << (bit % 64);
        return !(bits[bit / 64].fetch_or(mask) & mask);
    }
    bool is_globally_excluded(std::uint32_t bit) const noexcept
    {
        return test(global_excluded_pages, bit);
    }
    // Both sides use sequentially consistent mark-then-test operations.
    // At least one side must see a concurrent conflicting reservation.
    // Read-before-RMW avoids cross-core lock-or cache-line bounces once a
    // page bit has already been published (the >99% steady-state case).
    bool publish(std::uint32_t bit) noexcept
    {
        if (!test(published_pages, bit))
            set(published_pages, bit);
        return !is_globally_excluded(bit);
    }
};

struct SharedImmutableCodeGuard {
    using Bitmap = SharedImmutableCodeCache::Bitmap;
    explicit SharedImmutableCodeGuard(SharedImmutableCodeCache& source)
        : cache{source}, domain{source.domain},
          excluded_pages(source.global_excluded_pages.size()) {}
    static bool test(const Bitmap& bits, std::uint32_t bit) noexcept
    {
        return SharedImmutableCodeCache::test(bits, bit);
    }
    // Return true only on a new revocation, so the VM can interrupt leases.
    bool exclude(std::uint32_t bit) noexcept
    {
        if (cache.set(excluded_pages, bit))
            cache.excluded_pages_marked.fetch_add(1, std::memory_order_relaxed);
        cache.set(cache.global_excluded_pages, bit);
        return test(cache.published_pages, bit) && reject_mapping();
    }
    bool revoke() noexcept
    {
        if (revoked.exchange(true))
            return false;
        ++epoch;
        return true;
    }
    // The mismatch belongs to the mapped image, unlike a parent's local
    // validation history. A fork inheriting that image must also opt out.
    bool mismatched{};
    bool reject_mapping() noexcept
    {
        if (!mismatched)
            cache.domain_rejected_count.fetch_add(1, std::memory_order_relaxed);
        mismatched = true;
        return revoke();
    }
    void reset() noexcept
    {
        revoked.store(true);
        mismatched = false;
        activated.store(false);
        domain_verified.store(false);
        for (auto& word : excluded_pages) word.store(0);
        ++epoch;
        revoked.store(false);
    }

    SharedImmutableCodeCache& cache; // Owned by the enclosing AddressSpace.
    const std::shared_ptr<const SharedImmutableCodeDomain> domain;
    std::atomic<std::uint64_t> epoch{1};
    std::atomic<bool> revoked{false};
    std::atomic<bool> domain_verified{false};
    std::atomic<bool> activated{false};
    Bitmap excluded_pages;
};
} // namespace ilemu
