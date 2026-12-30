// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Store, identify and manage reusable portable and native JIT
// artifacts.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <limits>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "foundation/arm_cpu_model.hpp"
#include "foundation/content_identity.hpp"
#include "foundation/cpu.hpp"

namespace Dynarmic::A32 {
class NativeCodeSlab;
class NativeCodeTemplate;
}

namespace Dynarmic::IR {
class Block;
}

namespace ilemu {

class JitNativeCache;
struct SharedImmutableCodeCache;

enum class JitHostIsa : std::uint8_t {
    Unknown,
    X86_64,
    Arm64,
};

enum class JitArtifactRetention : std::uint8_t {
    Background,
    Normal,
    BootWorkingSet,
};

enum class JitArtifactValidationRejection : std::uint8_t {
    Unavailable,
    NoExactArtifact,
    EmptyIr,
    DependencyMismatch,
    DeserializeFailed,
    DescriptorMismatch,
    Exception,
    Count,
};

inline constexpr auto jit_artifact_validation_rejection_count =
    static_cast<std::size_t>(JitArtifactValidationRejection::Count);

// Every field that can change the generated block or its calling convention
// belongs in this key. In particular, no path or mtime participates in cache
// identity.
struct JitArtifactKey {
    PortableExecutableIdentity content_identity;
    PortableLayoutIdentity layout_identity;
    // Dynarmic's complete block location. guest_pc/thumb remain as readable
    // fields for diagnostics, but this value is the cache identity for all
    // CPSR/FPSCR/IT/single-step state that affects translation.
    std::uint64_t location_descriptor { };
    std::uint64_t dynarmic_build_fingerprint { };
    std::uint64_t codegen_options { };
    std::uint64_t host_feature_mask { };
    std::uint32_t guest_pc { };
    std::uint32_t timing_model_version { };
    std::uint32_t guest_ticks_per_second { };
    std::uint32_t image_slide { };
    std::uint32_t hle_abi_version { };
    std::uint32_t backend_abi_version { };
    std::uint32_t artifact_format_version { };
    ArmArchitectureVersion architecture { ArmArchitectureVersion::Armv6K };
    ArmCpuModelKind cpu_model { ArmCpuModelKind::Arm1176JzfS };
    JitHostIsa host_isa { JitHostIsa::Unknown };
    bool thumb { };

    friend constexpr bool operator==(
        const JitArtifactKey& left, const JitArtifactKey& right) noexcept
    {
        // The in-memory key has no padding. Disk records encode each field
        // separately and retain their own field order.
        static_assert(std::has_unique_object_representations_v<JitArtifactKey>);
        if (std::is_constant_evaluated()) {
            using Bytes = std::array<std::byte, sizeof(JitArtifactKey)>;
            return std::bit_cast<Bytes>(left) == std::bit_cast<Bytes>(right);
        }
        return std::memcmp(&left, &right, sizeof(left)) == 0;
    }
};

struct JitArtifactKeyHash {
    // guest_pc and thumb are redundant projections of the full descriptor.
    // Keep the page/model portion reusable across translations on one page.
    [[nodiscard]] static std::size_t prefix(const JitArtifactKey& key) noexcept;
    [[nodiscard]] static std::size_t with_location(
        std::size_t prefix_hash, std::uint64_t descriptor) noexcept
    {
        auto hash = (descriptor ^ prefix_hash) * 0x9e3779b97f4a7c15ULL;
        hash ^= hash >> 32U;
        hash *= 0xd6e8feb86659fd93ULL;
        return static_cast<std::size_t>(hash ^ (hash >> 32U));
    }

    [[nodiscard]] std::size_t operator()(
        const JitArtifactKey& key) const noexcept;
};

struct JitCodeDependency {
    std::uint32_t address { };
    std::uint32_t size { };
    PortableExecutableIdentity content_identity;
    PortableLayoutIdentity layout_identity;
};

struct JitConstantDependency {
    std::uint32_t address { };
    std::uint32_t size { };
    std::uint64_t value { };
    PortableExecutableIdentity content_identity;
    PortableLayoutIdentity layout_identity;
};

struct JitArtifactData {
    // The persistent payload is normalized portable IR. The optional native
    // companion below is an opaque, process-local handle.
    std::vector<std::byte> normalized_ir;
    std::vector<std::uint64_t> relocation_targets;
    std::vector<std::uint64_t> exit_locations;
    std::uint32_t instruction_count { };
    // Native-only, one complete primary page with both identities equal to
    // the key. No dependency vector or persistent-format field is needed.
    bool implicit_native_page_dependency { };
    // Translation timing is advisory metadata. It is useful for deciding
    // whether an entry was produced by a real translation rather than a
    // speculative profile hint, but it does not participate in executable
    // artifact identity.
    std::uint64_t translation_nanoseconds { };
    // Every executable page observed by Dynarmic while translating the block.
    // Empty explicit dependencies require the native-only implicit-page flag.
    std::vector<JitCodeDependency> code_dependencies;
    // Read-only values folded by Dynarmic's constant-memory pass.
    std::vector<JitConstantDependency> constant_dependencies;
    // Process-local reuse only. Native-only entries are budgeted by this store
    // but never enter writeback, journals, or snapshots.
    std::shared_ptr<const Dynarmic::A32::NativeCodeTemplate> native_template;
    [[nodiscard]] std::size_t code_dependency_count() const noexcept
    {
        return code_dependencies.size() + (implicit_native_page_dependency ? 1U : 0U);
    }
    [[nodiscard]] bool native_only() const noexcept
    {
        return native_template != nullptr && normalized_ir.empty();
    }
};

struct JitArtifactLimits {
    // Zero means unbounded. The default resident target matches the initial
    // metadata budget, including any process-local native templates. Live
    // executable code remains owned by Dynarmic's separate cache.
    std::size_t resident_bytes { 64U * 1024U * 1024U };
    std::size_t persistence_bytes { };
    // A disabled persistence store is a successful no-op on save and a cache
    // miss on load. This lets the host disable optional storage under pressure
    // without affecting Guest execution.
    bool persistence_enabled { true };
    // Zero disables the filesystem free-space safety check.
    std::uintmax_t minimum_free_bytes { };
    // A journal at or above this size is eligible for low-priority compaction.
    // Zero disables automatic compaction.
    std::size_t compaction_bytes { 64U * 1024U * 1024U };
    // Newly translated artifacts enter this bounded queue before the resident
    // LRU can evict them. Zero disables asynchronous writeback.
    std::size_t writeback_bytes { 16U * 1024U * 1024U };
    // Only persisted boot-working-set marks are eligible for startup payload
    // prefetch. Both limits are hard caps so a seed cannot turn index startup
    // back into an unbounded payload load.
    std::size_t startup_prefetch_entries { 256U };
    std::size_t startup_prefetch_bytes { 8U * 1024U * 1024U };
    // Retain evicted Android native templates for other VMs in this boot
    // and later sessions in the same process. A zero host budget disables it.
    std::size_t native_session_bytes { };

    // Apply after opening the pack so disk and group budgets stay independent.
    void bound_native_residency(std::size_t indexed_records) noexcept;
};

struct JitArtifactStoreStats {
    std::uint64_t lookups { };
    std::uint64_t memory_hits { };
    std::uint64_t disk_hits { };
    // Bounded, optional diagnostic breadcrumbs for reproducing a seeded hit.
    // These are only populated for the first few hits and do not affect lookup
    // admission or identity validation.
    std::uint64_t disk_hit_key_fingerprint_count { };
    std::array<std::uint64_t, 16> disk_hit_key_fingerprints { };
    std::uint64_t disk_read_retries { };
    std::uint64_t disk_read_waits { };
    std::uint64_t misses { };
    std::uint64_t publish_calls { };
    std::uint64_t deduplicated_publishes { };
    std::uint64_t disk_records_indexed { };
    std::uint64_t index_bytes { };
    std::uint64_t startup_payloads_prefetched { };
    std::uint64_t startup_prefetch_bytes { };
    std::uint64_t hotset_candidates { };
    std::uint64_t hotset_selected { };
    std::uint64_t hotset_skipped_byte_limit { };
    std::uint64_t prefetched_useful { };
    std::uint64_t prefetched_unused { };
    std::uint64_t saved_translation_nanoseconds { };
    std::uint64_t validation_successes { };
    std::uint64_t staged { };
    std::uint64_t native_imported { };
    std::uint64_t already_present { };
    std::uint64_t demand_native_emitted { };
    std::uint64_t demand_emit_failed { };
    std::uint64_t demand_consumed { };
    std::uint64_t staged_unused { };
    std::uint64_t duplicate_consumptions { };
    std::uint64_t unique_stage_attempts { };
    std::uint64_t negative_probe_hits { };
    std::uint64_t generation_retries { };
    std::uint64_t transient_retries { };
    std::uint64_t probe_fingerprint_hits { };
    std::uint64_t probe_fingerprint_collisions { };
    std::uint64_t probe_evictions { };
    std::uint64_t probe_table_entries { };
    std::uint64_t probe_table_peak_entries { };
    std::uint64_t memory_published_lookups { };
    std::uint64_t native_pack_lookups { };
    std::uint64_t disk_demand_lookups { };
    std::uint64_t disk_prefetched_lookups { };
    std::uint64_t load_cost_nanoseconds { };
    std::int64_t net_benefit_nanoseconds { };
    std::uint64_t demand_payload_disk_loads { };
    std::uint64_t demand_deserialization_nanoseconds { };
    std::uint64_t background_prepare_requests { };
    std::uint64_t background_prepare_deduplicated { };
    std::uint64_t background_prepare_rejected { };
    std::uint64_t background_prepare_completed { };
    std::uint64_t background_prepare_failed { };
    std::uint64_t background_prepare_unused { };
    std::uint64_t background_prepare_queue_entries { };
    std::uint64_t background_prepare_queue_peak_entries { };
    std::uint64_t background_prepared_entries { };
    std::uint64_t background_prepared_peak_entries { };
    std::uint64_t background_ir_deserialization_nanoseconds { };
    std::uint64_t initialization_nanoseconds { };
    std::uint64_t admission_attempts { };
    std::uint64_t admission_rejected { };
    std::uint64_t admission_positive { };
    std::uint64_t admission_low_confidence { };
    std::uint64_t admission_estimated_load_nanoseconds { };
    std::uint64_t admission_estimated_saved_nanoseconds { };
    std::uint64_t finalizations { };
    std::uint64_t finalization_failures { };
    std::uint64_t disk_loaded_entries { };
    std::uint64_t evictions { };
    std::uint64_t payload_evictions { };
    std::uint64_t compactions { };
    std::uint64_t quota_evictions { };
    std::uint64_t boot_working_set_artifacts { };
    std::uint64_t writeback_enqueued { };
    std::uint64_t writeback_saved { };
    std::uint64_t writeback_dropped { };
    std::uint64_t writeback_failures { };
    std::uint64_t writeback_cancellations { };
    std::array<std::uint64_t, jit_artifact_validation_rejection_count>
        validation_rejections { };
    std::size_t resident_bytes { };
    std::size_t writeback_pending_bytes { };
    std::uintmax_t disk_bytes { };
};

enum class JitArtifactBackgroundPrepareResult : std::uint8_t {
    Ready,
    Queued,
    Pending,
    ExactMiss,
    Unavailable,
};

enum class JitDemandArtifactStageResult : std::uint8_t {
    Staged,
    ExactMiss,
    PermanentValidationFailure,
    TransientFailure,
};

// Executor-local retry state. The caller supplies a monotonically increasing
// slice/attempt generation, so transient recovery never requires a clock read
// or store access on a suppressed slice.
class JitDemandArtifactTransientBackoff {
public:
    [[nodiscard]] bool retry_due(
        std::uint64_t attempt_generation) const noexcept
    {
        return attempt_generation >= next_attempt_generation_;
    }

    void record_failure(std::uint64_t attempt_generation) noexcept
    {
        retry_count_ = static_cast<std::uint8_t>(
            std::min<unsigned>(static_cast<unsigned>(retry_count_) + 1U, 7U));
        const auto delay = std::uint64_t { 1 }
                           << std::min<unsigned>(retry_count_ - 1U, 6U);
        next_attempt_generation_ =
            attempt_generation >
                    std::numeric_limits<std::uint64_t>::max() - delay
                ? std::numeric_limits<std::uint64_t>::max()
                : attempt_generation + delay;
    }

    void reset() noexcept
    {
        retry_count_ = 0U;
        next_attempt_generation_ = 0U;
    }

private:
    std::uint64_t next_attempt_generation_ { };
    std::uint8_t retry_count_ { };
};

struct BlockArtifact {
    JitArtifactKey key;
    JitArtifactData data;
    // Session-pool hits may outlive their store, but are never readmitted
    // to another store's LRU. Only a resident owner consumes this credit.
    mutable std::atomic<bool> native_reused { false };
};

enum class JitArtifactLookupProvenance : std::uint8_t {
    MemoryPublished,
    DiskDemand,
    DiskPrefetched,
    NativePack,
};

struct JitArtifactLookupToken {
    std::atomic<std::uint8_t> state { };
};

struct JitArtifactLookup {
    std::shared_ptr<const BlockArtifact> artifact;
    JitArtifactLookupProvenance provenance {
        JitArtifactLookupProvenance::MemoryPublished
    };
    std::shared_ptr<JitArtifactLookupToken> token;
    bool transient_failure { };
    // Successful pack lookup deliberately left out of the resident LRU.
    bool transient_native_pack { };

    [[nodiscard]] explicit operator bool() const noexcept
    {
        return artifact != nullptr;
    }
};

struct JitArtifactPreparedLookup {
    JitArtifactLookup lookup;
    std::shared_ptr<Dynarmic::IR::Block> block;
    std::uint64_t preparation_nanoseconds { };
    JitDemandArtifactStageResult result {
        JitDemandArtifactStageResult::TransientFailure
    };
    JitArtifactValidationRejection rejection {
        JitArtifactValidationRejection::Exception
    };

    [[nodiscard]] explicit operator bool() const noexcept
    {
        return lookup && block != nullptr;
    }
};

struct JitArtifactCompactionResult {
    bool completed { };
    bool cancelled { };
    bool failed { };
    bool temporary_cleanup { };
    bool temporary_cleanup_attempted { };
    bool temporary_cleanup_succeeded { };
    bool temporary_cleanup_failed { };
    bool temporary_residue_found { };
    std::uint64_t temporary_cleanup_attempts { };
    std::uint64_t temporary_cleanup_successes { };
    std::uint64_t temporary_cleanup_failures { };
    std::uint64_t temporary_residues { };
    std::uint64_t lock_wait_nanoseconds { };
    std::uint64_t snapshot_nanoseconds { };
    std::uint64_t save_nanoseconds { };
    std::uint64_t cleanup_nanoseconds { };
    std::uint64_t rename_nanoseconds { };
    std::uint64_t return_nanoseconds { };
    std::uint64_t first_cancellation_observed_nanoseconds { };
    std::uint64_t bytes_before_cancel { };
    std::uint64_t records_before_cancel { };
};

#if defined(__ANDROID__)
class JitNativeSessionPool;
#endif

class JitArtifactStore {
public:
    using CancellationCheck = std::function<bool()>;

    // A successful foreground session reservation permits optional retention.
    // Suspension is O(1); reclaim runs on a host worker and destroys stale
    // payloads outside the store/registry locks. Late reclaim cannot affect a
    // newly reserved session.
    static void begin_native_session_retention() noexcept;
    static void suspend_native_session_retention() noexcept;
    static void reclaim_native_session_retention() noexcept;

    explicit JitArtifactStore(std::filesystem::path persistence_path = { },
        JitArtifactLimits limits = { });
    ~JitArtifactStore();

    JitArtifactStore(const JitArtifactStore&) = delete;
    JitArtifactStore& operator=(const JitArtifactStore&) = delete;

    [[nodiscard]] JitArtifactLookup lookup(const JitArtifactKey& key,
        JitArtifactRetention retention = JitArtifactRetention::Normal,
        bool allow_disk_payload = true) const;
    // Reuse a receipt only after every result from its previous lookup has
    // completed. Independent lookups retain their own accounting state.
    [[nodiscard]] JitArtifactLookup lookup(const JitArtifactKey& key,
        JitArtifactRetention retention, bool allow_disk_payload,
        const std::shared_ptr<JitArtifactLookupToken>& receipt,
        bool admit_native_pack_to_resident = true) const;
    // Guest execution only submits and polls this bounded queue. The existing
    // low-priority persistence worker performs payload I/O and IR
    // deserialization, then publishes a one-shot prepared block for a later
    // executor safe boundary.
    [[nodiscard]] JitArtifactBackgroundPrepareResult request_background_prepare(
        const JitArtifactKey& key,
        JitArtifactRetention retention =
            JitArtifactRetention::Normal) const noexcept;
    [[nodiscard]] std::optional<JitArtifactPreparedLookup>
    take_background_prepared(const JitArtifactKey& key) const noexcept;
    [[nodiscard]] std::shared_ptr<const BlockArtifact> find(
        const JitArtifactKey& key,
        JitArtifactRetention retention = JitArtifactRetention::Normal) const;
    [[nodiscard]] bool has_persistent_native_cache() const noexcept
    {
        return native_persistent_cache_ != nullptr;
    }
    void record_validation_success() const noexcept;
    void record_staged(const JitArtifactLookup& lookup) const noexcept;
    void record_native_imported(const JitArtifactLookup& lookup) const noexcept;
    // A successful native-template lookup is paired with completion even when
    // import fails. Only admission and removal require the store lock.
    void record_native_template_completed(const JitArtifactLookup& lookup,
        bool imported, bool newly_emitted, bool immutable_resident = false) const noexcept;
    void record_already_present(const JitArtifactLookup& lookup) const noexcept;
    void record_demand_native_emitted() const noexcept;
    void record_demand_emit_failed() const noexcept;
    void record_demand_consumed(const JitArtifactLookup& lookup) const noexcept;
    void record_staged_unused(const JitArtifactLookup& lookup) const noexcept;
    void record_demand_stage_attempt() const noexcept;
    void record_demand_negative_probe_hit() const noexcept;
    void record_demand_generation_retry() const noexcept;
    void record_demand_transient_retry() const noexcept;
    void record_demand_probe_fingerprint_hit() const noexcept;
    void record_demand_probe_fingerprint_collision() const noexcept;
    void record_demand_probe_eviction() const noexcept;
    void record_demand_probe_size(std::size_t entries) const noexcept;
    // Benefit-driven admission for runtime demand artifacts. The caller has
    // already validated the payload; this method only records the estimate and
    // rejects entries whose predicted saved translation cannot pay for loading.
    [[nodiscard]] bool admit_demand_artifact(
        std::uint64_t estimated_load_nanoseconds,
        std::uint64_t estimated_saved_nanoseconds,
        std::uint8_t confidence) const noexcept;
    [[nodiscard]] std::shared_ptr<const BlockArtifact> publish(
        JitArtifactKey key, JitArtifactData data,
        JitArtifactRetention retention = JitArtifactRetention::Normal);
    // Constant-time catalog presence, including disk-only and queued entries.
    [[nodiscard]] bool empty() const;
    // Conservative, lock-free admission hint for portable demand preparation.
    // Once a portable payload or disk record is available, keep this true for
    // the store's lifetime; eviction may cause a harmless later lookup miss.
    [[nodiscard]] bool has_portable_artifacts() const noexcept
    {
        return portable_artifacts_available_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::size_t size() const;
    [[nodiscard]] JitArtifactStoreStats stats() const;
    // Changes whenever a new artifact becomes available to runtime lookups.
    // Executors use this to retry a previously negative probe without polling
    // the store on every CPU slice.
    [[nodiscard]] std::uint64_t publication_generation() const noexcept;
    void record_validation_rejection(
        JitArtifactValidationRejection rejection) const noexcept;
    // Pressure reclamation removes only non-boot artifacts that have no
    // external users. It never changes artifact validity or Guest execution;
    // later runtime lookup simply falls back to the disk record or demand JIT.
    struct PressureTrim {
        std::optional<std::size_t> target;
        std::size_t probes_left { };
        std::size_t reclaimed { };
    };
    // One bounded slice. Return true once the target or one LRU pass is complete.
    // The yield predicate runs under the store lock and must not reenter it.
    bool trim_resident_bytes(PressureTrim& trim, const CancellationCheck& yield);
    // Let queued writes drain. Cancellation and I/O errors remain terminal.
    void set_writeback_pressure(bool pressured) noexcept
    {
        writeback_pressure_.store(pressured, std::memory_order_relaxed);
    }
    // Stops optional background persistence and releases queued artifacts.
    // Guest execution and resident-cache lookups remain available.
    void cancel_writeback() noexcept;
    [[nodiscard]] bool compaction_needed() const noexcept;
    [[nodiscard]] JitArtifactCompactionResult compact_with_result(
        CancellationCheck cancellation_check) const noexcept;
    [[nodiscard]] bool compact() const noexcept;
    [[nodiscard]] bool compact(
        CancellationCheck cancellation_check) const noexcept;

    // Persistence is metadata-only. Initial snapshots carry an authenticated
    // tail index and per-record checksums; incremental publications use a
    // journal of authenticated compact indexes with per-record checksums.
    // Loading malformed data leaves the existing store unchanged and lets
    // execution fall back to JIT.
    [[nodiscard]] bool load(const std::filesystem::path& path) noexcept;
    [[nodiscard]] bool save() const noexcept;
    [[nodiscard]] bool save(const std::filesystem::path& path) const noexcept;
    // Force a complete authenticated snapshot. Unlike save(), this never
    // leaves a newly prepared seed dependent on an append journal.
    [[nodiscard]] bool finalize() const noexcept;

private:
    struct DiskArtifactRecord {
        std::uint64_t offset { };
        std::uint64_t serialized_bytes { };
        bool append_log { };
        ContentIdentity checksum;
        bool checksum_valid { };
        std::uint64_t generation { };
        std::uint64_t benefit_generation { };
        std::uint64_t benefit_hits { };
        std::uint64_t translation_nanoseconds { };
        bool boot_working_set { };
    };
    struct ArtifactRecord {
        std::shared_ptr<const BlockArtifact> artifact;
        // The payload and startup provenance are immutable while published.
        // Cross-lock flags use atomic_ref until shard-exclusive relocation.
        alignas(std::atomic_ref<bool>::required_alignment) mutable bool loaded_from_disk { };
        bool startup_prefetched { };
        bool startup_prefetch_used { };
        bool boot_working_set { };
        alignas(std::atomic_ref<bool>::required_alignment) mutable bool retention_checked { };
        alignas(std::atomic_ref<bool>::required_alignment) mutable bool recently_used { };
        bool unpersisted { };
        std::size_t resident_bytes { };
        std::uint64_t benefit_generation { };
        std::uint64_t benefit_hits { };

        [[nodiscard]] bool disk_import_pending() const noexcept
        {
            return std::atomic_ref { loaded_from_disk }.load(std::memory_order_acquire);
        }
        void finish_disk_import() noexcept
        {
            std::atomic_ref { loaded_from_disk }.store(false, std::memory_order_release);
        }
        [[nodiscard]] bool retention_ready() const noexcept
        {
            // Only a promoted portable record or a checked native-only
            // record can have this bit set. Readers never inspect LRU state.
            return std::atomic_ref { retention_checked }.load(std::memory_order_acquire);
        }
        void set_retention_ready(bool ready) noexcept
        {
            std::atomic_ref { retention_checked }.store(ready, std::memory_order_release);
        }
    };
    struct PendingWriteback {
        std::shared_ptr<const BlockArtifact> artifact;
        std::size_t serialized_bytes { };
        std::list<const JitArtifactKey*>::iterator queue_position;
        std::uint64_t benefit_generation { };
        std::uint64_t benefit_hits { };
        bool boot_working_set { };
    };
    struct DiskReadFlight {
        std::condition_variable_any condition;
        std::shared_ptr<const BlockArtifact> artifact;
        bool complete { };
        bool disk_hit { };
        bool transient_failure { };
    };
    struct BackgroundPreparedRecord {
        JitArtifactPreparedLookup prepared;
        std::list<JitArtifactKey>::iterator order_position;
    };
    struct HotsetCandidate {
        JitArtifactKey key;
        std::uint64_t benefit_generation { };
        std::uint64_t benefit_hits { };
        std::uint64_t translation_nanoseconds { };
    };
    struct HotsetSnapshot {
        std::vector<HotsetCandidate> candidates;
        ContentIdentity snapshot_id;
        std::uint64_t disk_index_generation { };
        std::uint64_t benefit_generation { };
        std::uint64_t mutation_generation { };
    };
    // Published artifacts own immutable keys. Keep their full hash with the
    // borrowed pointer so probes can reject collisions and reuse the hash
    // when a new key is inserted.
    class ResidentKey {
    public:
        explicit ResidentKey(const JitArtifactKey* key) noexcept
            : ResidentKey { key, JitArtifactKeyHash { }(*key) }
        {
        }

        ResidentKey(const JitArtifactKey* key, std::size_t hash) noexcept
            : key_ { key }
            , hash_ { hash }
        {
        }

        [[nodiscard]] operator const JitArtifactKey*() const noexcept
        {
            return key_;
        }
        [[nodiscard]] std::size_t hash() const noexcept { return hash_; }

    private:
        const JitArtifactKey* key_;
        std::size_t hash_;
    };
    struct JitArtifactKeyPointerHash {
        using is_transparent = void;
        [[nodiscard]] std::size_t operator()(
            const ResidentKey& key) const noexcept
        {
            return key.hash();
        }
        [[nodiscard]] std::size_t operator()(
            const JitArtifactKey* key) const noexcept
        {
            return JitArtifactKeyHash { }(*key);
        }
        [[nodiscard]] std::size_t operator()(
            const JitArtifactKey& key) const noexcept
        {
            return JitArtifactKeyHash { }(key);
        }
    };
    struct JitArtifactKeyPointerEqual {
        using is_transparent = void;
        [[nodiscard]] bool operator()(const JitArtifactKey& left,
            const JitArtifactKey& right) const noexcept
        {
            return left == right;
        }
        [[nodiscard]] bool operator()(const ResidentKey& left,
            const ResidentKey& right) const noexcept
        {
            return left.hash() == right.hash() && (*this)(
                static_cast<const JitArtifactKey*>(left),
                static_cast<const JitArtifactKey*>(right));
        }
        [[nodiscard]] bool operator()(const JitArtifactKey* left,
            const JitArtifactKey* right) const noexcept
        {
            return left == right || *left == *right;
        }
        [[nodiscard]] bool operator()(const JitArtifactKey* left,
            const JitArtifactKey& right) const noexcept
        {
            return *left == right;
        }
        [[nodiscard]] bool operator()(const JitArtifactKey& left,
            const JitArtifactKey* right) const noexcept
        {
            return left == *right;
        }
    };
    // Writers hold mutex_ for the global byte budget, partitioned LRU and
    // catalog. They additionally lock one shard for slot/index mutations.
    // Readers take just that shard, never follow LRU links, and drop it
    // before entering any slow path that can acquire mutex_.
    class ArtifactMap {
        using Index = std::uint32_t;
        static constexpr Index none = UINT32_MAX;
        static constexpr Index shard_count = 128;
        // Keep the record, full hash and LRU links in one cache line.
        struct alignas(64) Entry {
            std::size_t hash;
            ArtifactRecord second;
            // Recency links encode both shard and slot. Free slots reuse newer.
            Index older = none;
            Index newer = none;

            [[nodiscard]] ResidentKey key() const noexcept
            {
                return { &second.artifact->key, hash };
            }
        };
        static_assert(sizeof(std::size_t) != 8 || sizeof(Entry) == 64);
        struct Bucket {
            // Borrow the immutable key so a hit can load it and the slot
            // in parallel. Only the slot owns the artifact.
            const JitArtifactKey* key {};
            // The low bits select the home bucket. The remaining bits
            // filter collisions without loading a resident slot.
            Index tag {};
            Index id = none;
        };
    public:
        struct alignas(64) Shard {
            std::shared_mutex mutex;
            alignas(64) std::vector<Entry> slots;
            std::vector<Bucket> buckets;
            Index free = none;
            [[nodiscard]] static Index tag(std::size_t hash) noexcept
            {
                return static_cast<Index>(hash / shard_count);
            }
            // One bit per hash group, independent of rehashing. Only a
            // clear bit bypasses the shard lock. Writers hold both locks.
            static constexpr Index group_count = 1024;
            alignas(64) std::array<std::atomic<std::uint64_t>, group_count / 64> groups {};
            [[nodiscard]] bool may_contain(std::size_t hash) const noexcept
            {
                const auto group = tag(hash) % group_count;
                return (groups[group / 64].load(std::memory_order_acquire) &
                    (std::uint64_t { 1 } << (group % 64))) != 0;
            }
            void update_group(std::size_t hash, bool present) noexcept;
            void insert_index(Index id) noexcept;
            void erase_index(std::size_t hash, Index id) noexcept;
            [[nodiscard]] Entry* find(const ResidentKey& key) noexcept
            {
                const auto wanted = tag(key.hash());
                const auto mask = buckets.size() - 1U;
                for (auto i = wanted & mask;; i = (i + 1U) & mask) {
                    const auto bucket = buckets[i];
                    if (bucket.id == none)
                        return nullptr;
                    // Compare the immutable key directly from the bucket.
                    // No dependent slot load is needed to validate a hit.
                    if (bucket.tag == wanted && JitArtifactKeyPointerEqual {}(
                            bucket.key, static_cast<const JitArtifactKey*>(key)))
                        return &slots[bucket.id];
                }
            }
        };
        std::array<Shard, shard_count> shards;
        // A worker updates the same line across all shards and stores never
        // share counters. A reused stripe is safe even across live threads.
        struct alignas(64) LookupCounters {
            std::atomic<std::uint64_t> hits {}, misses {};
        };
        std::array<LookupCounters, 64> counters;
        [[nodiscard]] LookupCounters& local_counters() noexcept
        {
            static std::atomic<unsigned> next {};
            static thread_local const auto stripe = next.fetch_add(1, std::memory_order_relaxed);
            return counters[stripe % counters.size()];
        }
        [[nodiscard]] Shard& shard(const ResidentKey& key) noexcept
        {
            return shards[key.hash() % shard_count];
        }
    private:
        Index oldest_ = none;
        Index newest_ = none;
        Index first_boot_ = none;
        std::size_t size_ {};
        std::size_t unpersisted_ {};
        std::size_t unpersisted_boot_ {};

        [[nodiscard]] Index index(const Entry* entry) const noexcept
        {
            const auto stripe = static_cast<Index>(entry->hash % shard_count);
            return static_cast<Index>(entry - shards[stripe].slots.data()) * shard_count + stripe;
        }
        [[nodiscard]] Entry& slot(Index id) noexcept
        {
            return shards[id % shard_count].slots[id / shard_count];
        }
        void unlink(Entry* entry) noexcept;
        void append(Entry* entry) noexcept;
    public:
        using iterator = Entry*;
        ArtifactMap();
        [[nodiscard]] static constexpr iterator end() noexcept { return nullptr; }
        [[nodiscard]] std::size_t size() const noexcept { return size_; }
        [[nodiscard]] bool empty() const noexcept { return !size_; }
        [[nodiscard]] iterator front() noexcept
        {
            return oldest_ == none ? nullptr : &slot(oldest_);
        }
        [[nodiscard]] iterator next(iterator entry) noexcept
        {
            return entry->newer == none ? nullptr : &slot(entry->newer);
        }
        [[nodiscard]] iterator find(const ResidentKey& key) noexcept
        {
            return shard(key).find(key);
        }
        [[nodiscard]] iterator find(const JitArtifactKey& key) noexcept
        {
            return find(ResidentKey { &key });
        }
        [[nodiscard]] iterator find(const JitArtifactKey* key) noexcept
        {
            return find(ResidentKey { key });
        }
        [[nodiscard]] bool contains(const ResidentKey& key) noexcept { return find(key); }
        [[nodiscard]] bool contains(const JitArtifactKey* key) noexcept { return find(key); }
        [[nodiscard]] std::size_t unpersisted() const noexcept { return unpersisted_; }
        [[nodiscard]] std::size_t unpersisted_boot() const noexcept { return unpersisted_boot_; }
        void set_unpersisted(iterator entry, bool value) noexcept;
        iterator insert_absent(ResidentKey key, ArtifactRecord record);
        void erase(iterator entry) noexcept;
        void touch(iterator entry) noexcept;
        bool rotate(iterator entry) noexcept;
        void promote(iterator entry) noexcept;
    };
    using DiskArtifactMap = std::unordered_map<JitArtifactKey,
        DiskArtifactRecord, JitArtifactKeyPointerHash, JitArtifactKeyPointerEqual>;
    using PendingWritebackMap =
        std::unordered_map<const JitArtifactKey*, PendingWriteback,
            JitArtifactKeyPointerHash, JitArtifactKeyPointerEqual>;
    using DiskReadFlightMap = std::unordered_map<JitArtifactKey,
        std::shared_ptr<DiskReadFlight>, JitArtifactKeyHash>;
    enum class AppendResult : std::uint8_t {
        NotApplicable,
        Saved,
        Failed,
    };

    friend class JitCallbacks;
    // Keep the lookup hints off the lines written by per-translation counters.
    bool has_native_pack_records_ {};
#if defined(__ANDROID__)
    std::shared_ptr<JitNativeSessionPool> native_session_pool_;
#endif
    // A negative hint lets a shard miss skip the catalog entirely. Writers
    // publish presence before releasing mutex_ or evicting a queued key.
    mutable std::atomic<bool> has_pending_writebacks_ {};
    mutable std::atomic<bool> has_disk_records_ {};

    // Monotonic filters. Eviction and collisions can only cost an extra probe.
    // Keep successive translations in a 1 KiB code range on one cache line.
    // Mix the range into both the line and the halfword offset so unrelated
    // images with identical alignment don't all set the same bits.
    alignas(64) mutable std::array<std::atomic<std::uint64_t>, 8192> artifact_pcs_ {};
    static constexpr std::uint32_t pc_index(std::uint32_t pc) noexcept
    {
        return (((pc >> 10U) * 0x9e3779b9U) >> 13U) ^ ((pc >> 1U) & 511U);
    }
    // One bit per MiB. Boot probes also promote portable RAM, queued and
    // disk records, even though they never request a disk payload.
    using Regions = std::array<std::atomic<std::uint64_t>, 64>;
    mutable Regions native_regions_ {};
    mutable Regions portable_regions_ {};
    void note_artifact_pc_locked(std::uint32_t pc,
        const JitArtifactData* data = nullptr) const noexcept;
#if defined(__ANDROID__)
    [[nodiscard]] bool has_native_session_records() const noexcept;
#endif
    [[nodiscard]] bool has_external_native_records() const noexcept
    {
#if defined(__ANDROID__)
        return has_native_pack_records_ || has_native_session_records();
#else
        return has_native_pack_records_;
#endif
    }
    [[nodiscard]] bool reject_absent_pc(std::uint32_t pc,
        bool include_portable = true) const noexcept
    {
        if (has_external_native_records())
            return false;
        const auto region = pc >> 20U;
        const auto bit = std::uint64_t { 1 } << (region % 64U);
        if ((native_regions_[region / 64U].load(std::memory_order_acquire) & bit) ||
            (include_portable && (portable_regions_[region / 64U].load(std::memory_order_acquire) & bit))) {
            const auto index = pc_index(pc);
            if (artifact_pcs_[index / 64U].load(std::memory_order_acquire) &
                (std::uint64_t { 1 } << (index % 64U)))
                return false;
        }
        artifacts_.local_counters().misses.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    [[nodiscard]] JitArtifactLookup lookup_hashed(const JitArtifactKey& key,
        std::size_t hash, JitArtifactRetention retention, bool allow_disk_payload,
        const std::shared_ptr<JitArtifactLookupToken>& receipt, bool admit_native_pack) const;
    enum class LookupFallback { Resident, Catalog, Native };
    [[nodiscard]] JitArtifactLookup lookup_slow(const ResidentKey& resident_key,
        JitArtifactRetention retention, bool allow_disk_payload,
        const std::shared_ptr<JitArtifactLookupToken>& receipt, bool admit_native_pack,
        LookupFallback fallback) const;
    void touch_locked(ArtifactMap::iterator iterator) const;
    std::shared_ptr<const BlockArtifact> erase_resident_locked(
        ArtifactMap::iterator iterator) const;
    void admit_transient_native_locked(const JitArtifactLookup& lookup) const noexcept;
    [[nodiscard]] std::uint64_t next_disk_generation_locked() const noexcept;
    [[nodiscard]] std::uint64_t next_benefit_generation_locked() const noexcept;
    void note_artifact_consumed_locked(
        const JitArtifactLookup& lookup) const noexcept;
    void record_first_native_import(
        const JitArtifactLookup& lookup) const noexcept;
    void mark_hotset_dirty_locked() const noexcept;
    [[nodiscard]] std::optional<HotsetSnapshot> hotset_snapshot_locked() const;
    [[nodiscard]] ArtifactMap::iterator promote_retention_locked(
        const ResidentKey& resident_key, JitArtifactRetention retention) const;
    void promote_resident_retention_locked(
        ArtifactMap::iterator iterator) const;
    std::shared_ptr<const BlockArtifact> evict_until_fit_locked(
        std::size_t required_bytes) const;
    // Callers hold mutex_ and have already ruled out a resident entry.
    ArtifactMap::iterator insert_absent_locked(
        std::shared_ptr<const BlockArtifact> artifact, std::size_t key_hash,
        std::size_t serialized_bytes,
        DiskArtifactMap::const_iterator disk, bool loaded_from_disk,
        bool startup_prefetched, JitArtifactRetention retention,
        std::shared_ptr<const BlockArtifact>* deferred_release = nullptr) const;
    // Publication has established that writeback is enabled and the key is new.
    [[nodiscard]] bool enqueue_absent_writeback_locked(
        const std::shared_ptr<const BlockArtifact>& artifact,
        std::size_t serialized_bytes, JitArtifactRetention retention) const;
    void retire_writeback_locked(const JitArtifactKey& key) const;
    void writeback_loop();
    void perform_background_prepare(
        JitArtifactKey key, JitArtifactRetention retention) noexcept;
    [[nodiscard]] bool queue_background_prepare_locked(
        const JitArtifactKey& key, JitArtifactRetention retention) const;
    void refresh_resident_backing_locked() const noexcept;
    void merge_disk_record_locked(
        const JitArtifactKey& key, DiskArtifactRecord record) const;
    [[nodiscard]] bool sync_writer_generation(const std::filesystem::path& path,
        std::optional<std::uint64_t> generation, bool allow_missing) const;
    [[nodiscard]] AppendResult append_journal(
        const std::filesystem::path& path, const std::filesystem::path& append_path,
        std::uint64_t base_size, std::uint64_t configured_limit,
        std::uint64_t journal_size,
        const std::vector<std::shared_ptr<const BlockArtifact>>& artifacts,
        const std::atomic<bool>* cancel) const;
    [[nodiscard]] bool append_writeback_batch(
        const std::vector<std::shared_ptr<const BlockArtifact>>& batch)
        const noexcept;
    [[nodiscard]] bool prepare_portable_persistence() const noexcept;
    [[nodiscard]] bool load_coordinated(
        const std::filesystem::path& path) const noexcept;
    [[nodiscard]] AppendResult append_new_artifacts(
        const std::filesystem::path& path, bool hotset_only) const noexcept;
    [[nodiscard]] bool save_full(
        const std::filesystem::path& path) const noexcept;
    [[nodiscard]] bool save_full(const std::filesystem::path& path,
        const CancellationCheck& cancellation_check) const noexcept;
    [[nodiscard]] bool save_full(const std::filesystem::path& path,
        const CancellationCheck& cancellation_check,
        JitArtifactCompactionResult* compaction_result) const noexcept;

    mutable std::shared_mutex mutex_;
    // Pointer-keyed resident and pending metadata is anchored by the immutable
    // artifact shared_ptr in each value.
    mutable ArtifactMap artifacts_;
    mutable PendingWritebackMap pending_writebacks_;
    mutable std::list<const JitArtifactKey*> writeback_order_;
    mutable DiskReadFlightMap disk_read_flights_;
    mutable DiskArtifactMap disk_artifacts_;
    mutable std::unordered_map<JitArtifactKey, JitArtifactRetention,
        JitArtifactKeyHash>
        background_prepare_pending_;
    mutable std::deque<JitArtifactKey> background_prepare_queue_;
    mutable std::unordered_map<JitArtifactKey, BackgroundPreparedRecord,
        JitArtifactKeyHash>
        background_prepared_;
    mutable std::list<JitArtifactKey> background_prepared_order_;
    // unordered_map rehash preserves element addresses; wholesale index swaps
    // always install the matching pointer order while holding mutex_.
    mutable std::vector<const JitArtifactKey*> disk_order_;
    JitArtifactLimits limits_;
    mutable std::size_t resident_bytes_ { };
    mutable std::size_t pending_writeback_bytes_ { };
    std::filesystem::path persistence_path_;
    mutable std::filesystem::path disk_source_path_;
    mutable std::filesystem::path disk_append_path_;
    mutable std::uint64_t disk_append_valid_bytes_ { };
    mutable bool disk_append_indexed_ { true };
    mutable std::uint64_t disk_index_generation_ { };
    mutable std::uint64_t benefit_generation_ { };
    mutable std::uint64_t external_writer_generation_ { };
    mutable ContentIdentity disk_snapshot_id_;
    mutable bool hotset_dirty_ { };
    mutable std::uint64_t hotset_mutation_generation_ { };
    mutable std::mutex persistence_mutex_;
    mutable std::condition_variable_any writeback_condition_;
    mutable bool writeback_stopping_ { };
    std::atomic<bool> writeback_pressure_ { };
    mutable bool writeback_disabled_ { };
    mutable bool background_worker_started_ { };
    mutable std::atomic<bool> writeback_cancel_requested_ { };
    mutable std::atomic<std::uint64_t> publication_generation_ { };
    mutable std::atomic<std::uint64_t> unique_stage_attempts_ { };
    mutable std::atomic<std::uint64_t> negative_probe_hits_ { };
    mutable std::atomic<std::uint64_t> generation_retries_ { };
    mutable std::atomic<std::uint64_t> transient_retries_ { };
    std::thread writeback_thread_;
    mutable JitArtifactStoreStats stats_;
    mutable std::atomic<std::uint64_t> other_lookups_ { };
    mutable std::atomic<std::uint64_t> other_memory_hits_ { };
    mutable std::atomic<std::uint64_t> misses_ { };
    mutable std::atomic<std::uint64_t> native_pack_lookups_ { };
    mutable std::atomic<std::uint64_t> validation_successes_ { };
    mutable std::atomic<std::uint64_t> native_imported_ { };
    mutable std::atomic<std::uint64_t> already_present_ { };
    mutable std::atomic<std::uint64_t> demand_native_emitted_ { };
    mutable std::atomic<std::uint64_t> demand_emit_failed_ { };
    mutable std::atomic<bool> portable_artifacts_available_ { };
    std::shared_ptr<JitNativeCache> native_persistent_cache_;
    std::filesystem::path native_cache_namespace_;
    mutable std::optional<std::shared_ptr<void>> native_portable_reservation_;
};

// Per-process mutable execution state. CPU registers, AddressSpace and HLE
// tables remain owned by their existing runtime objects; this class only
// supplies context identity and writable link cells for immutable artifacts.
class ExecutionContext {
public:
    std::shared_ptr<SharedImmutableCodeCache> immutable_code_cache;
    ExecutionContext();
    explicit ExecutionContext(std::uint32_t process_id);
    ~ExecutionContext();

    ExecutionContext(const ExecutionContext&) = delete;
    ExecutionContext& operator=(const ExecutionContext&) = delete;

    [[nodiscard]] std::uint64_t context_id() const noexcept
    {
        return context_id_;
    }
    [[nodiscard]] std::uint32_t process_id() const noexcept
    {
        return process_id_.load(std::memory_order_acquire);
    }

    // A CpuExecutionPool is created before the guest task receives its PID.
    // Bind that metadata exactly once without replacing the context or any
    // stable link-cell addresses already handed to executors.
    void bind_process_id(std::uint32_t process_id);
    [[nodiscard]] std::size_t create_link_cell();
    void link(std::size_t cell, std::uint64_t target_token);
    void unlink(std::size_t cell);
    [[nodiscard]] std::atomic<std::uint64_t>* link_cell_address(
        std::size_t cell) const;
    [[nodiscard]] Dynarmic::A32::NativeCodeSlab*
    native_code_slab() const noexcept;
    // All demand and background JIT constructors bind through this gate.
    [[nodiscard]] Dynarmic::A32::NativeCodeSlab* bind_native_code_slab();
    // Swap storage at a stopped execution boundary after all compiler
    // workers have finished and the old executors have detached.
    [[nodiscard]] std::shared_ptr<Dynarmic::A32::NativeCodeSlab>
    replace_native_code_slab(
        std::shared_ptr<Dynarmic::A32::NativeCodeSlab> replacement);

    // Guest address-space changes are published once per process context. The
    // slab owns the actual generation transition; this epoch lets each
    // executor retire its private artifact probes at its next safe boundary.
    [[nodiscard]] std::uint64_t request_cache_clear();
    // Ordered, coalesced ranges. Returns the number of cache requests issued.
    [[nodiscard]] std::size_t request_cache_ranges(
        std::span<const Cpu::CacheInvalidationRange> ranges);
    [[nodiscard]] std::uint64_t cache_invalidation_epoch() const noexcept
    {
        return cache_invalidation_epoch_.load(std::memory_order_acquire);
    }
    // Range invalidations retire only overlapping native blocks. Prediction
    // plans use this narrower epoch so one local executable-page change does
    // not restart a complete process-image scan.
    [[nodiscard]] std::uint64_t cache_clear_epoch() const noexcept
    {
        return cache_clear_epoch_.load(std::memory_order_acquire);
    }
    // Returns true exactly once for each observed post-initial slab generation.
    // Executors may call this concurrently; the shared context owns the
    // observation so metrics are not multiplied by executor count.
    [[nodiscard]] bool observe_slab_generation(
        std::uint64_t generation) noexcept;
    // The last generation observed at a safe executor boundary. Unlike the
    // Dynarmic NativeCodeSlab::generation() query, this snapshot never waits
    // for an outstanding invalidation to finish.
    [[nodiscard]] std::uint64_t observed_slab_generation() const noexcept
    {
        return observed_slab_generation_.load(std::memory_order_acquire);
    }

private:
    std::uint64_t advance_cache_clear_epoch() noexcept;

    struct LinkCell {
        std::atomic<std::uint64_t> target_token { };
    };

    std::uint64_t context_id_ { };
    std::atomic<std::uint32_t> process_id_ { };
    std::shared_ptr<Dynarmic::A32::NativeCodeSlab> native_code_slab_;
    mutable std::mutex mutex_;
    bool process_id_bound_ { };
    std::atomic<std::uint64_t> cache_invalidation_epoch_ { };
    std::atomic<std::uint64_t> cache_clear_epoch_ { };
    std::atomic<std::uint64_t> observed_slab_generation_ { };
    mutable std::mutex invalidation_mutex_;
    bool slab_ever_bound_ { };
    std::vector<std::unique_ptr<LinkCell>> link_cells_;
};

[[nodiscard]] std::string disk_hit_fingerprint_text(const JitArtifactStoreStats& stats);

} // namespace ilemu
