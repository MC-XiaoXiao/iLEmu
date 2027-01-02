/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>

namespace ilemu {

// Only the platform entry point supplies this directory and non-exportable
// authentication service. Command-line cache/rootfs paths never supply either.
void configure_jit_native_cache(std::filesystem::path directory,
    std::optional<std::array<std::byte, 32>> (*authenticate)(
        std::span<const std::byte>));

struct JitArtifactKey;
struct BlockArtifact;

class JitNativeCache final {
public:
    static constexpr std::size_t minimum_quota_bytes = 512U * 1024U;
    static constexpr std::size_t commit_metadata_bytes = 80U;
    [[nodiscard]] static std::shared_ptr<JitNativeCache> open(
        const std::filesystem::path& namespace_hint, std::size_t quota_bytes,
        std::size_t resident_budget_bytes = 0);
    ~JitNativeCache();
    // Immutable startup index only. Uncommitted additions are not readable.
    [[nodiscard]] std::size_t indexed_records() const noexcept;
    // A cold group uses pread and SHA-256 over a private snapshot. Lookups
    // never call the platform signing service.
    [[nodiscard]] std::shared_ptr<const BlockArtifact> lookup(
        const JitArtifactKey& key) noexcept;
    // Reuse the resident table's JitArtifactKeyHash across both partitions.
    // The hash only selects candidates. Each hit requires an exact key match.
    [[nodiscard]] std::shared_ptr<const BlockArtifact> lookup(
        const JitArtifactKey& key, std::size_t hash) noexcept;
    // Only compiler-produced native artifacts may enter the signing queue.
    // Interactive demand and background work have independent queues,
    // authenticated commits and bounded disk partitions.
    // Admission never waits on the writer. Only Busy denotes lock contention.
    enum class Admission { Accepted, Busy, Rejected };
    Admission offer(std::shared_ptr<const BlockArtifact> artifact,
        bool high_priority = true) noexcept;
    struct WriterStats {
        bool saturated;
        std::size_t queued_bytes;
        std::size_t pending_keys;
        std::uint64_t dropped_saturated, dropped_busy, dropped_queue, dropped_oversize;
    };
    [[nodiscard]] WriterStats writer_stats(bool high_priority = true) const;
    struct GroupStats {
        std::uint64_t inflations, joined;
        std::size_t resident_bytes, peak_bytes, budget, reserved_bytes;
        bool retiring;
    };
    [[nodiscard]] GroupStats group_stats(bool high_priority = false) const;
    void cancel_writeback() noexcept;
    // Persistence-worker operations: retire optional native files before a
    // portable payload takes the shared disk budget. Cached groups remain
    // valid. Uncached groups become misses when the descriptor is retired.
    [[nodiscard]] bool discard_persistence() noexcept;
    // An engaged result owns a shared namespace lease until portable writes
    // end; native writers require the exclusive form of the same lease.
    [[nodiscard]] static std::optional<std::shared_ptr<void>> reserve_portable_namespace(
        const std::filesystem::path& namespace_hint) noexcept;

private:
    struct Impl;
    explicit JitNativeCache(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
    // Destroy the secondary writer before releasing the namespace lease.
    std::unique_ptr<JitNativeCache> interactive_;
};

} // namespace ilemu
