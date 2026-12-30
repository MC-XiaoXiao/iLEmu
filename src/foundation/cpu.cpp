// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Execute guest ARM code through Dynarmic and coordinate translation
// and CPU callbacks.

#include "foundation/cpu.hpp"
#include "foundation/cpu_run_result.hpp"
#include "execution/cooperation.hpp"
#include "cpu_independent_executor.hpp"
#include "../execution/native_a32/include/native_a32/assist_monitor.hpp"
#include "foundation/jit_tiered_execution.hpp"
#include "foundation/guest_execution_coordinator.hpp"
#include "foundation/host_file_pager.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#if defined(__GNUC__) || defined(__clang__)
#include <cpuid.h>
#endif
#if defined(__linux__)
#include <cstdio>
#endif
#endif

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
#include <dynarmic/backend/arm64/a32_jitstate.h>
#include <dynarmic/backend/arm64/fast_dispatch.h>
#else
#include <dynarmic/backend/x64/a32_jitstate.h>
#include <dynarmic/backend/x64/fast_dispatch.h>
#endif
#include <dynarmic/backend/x64/exclusive_monitor_friend.h>
#include <dynarmic/frontend/A32/a32_ir_emitter.h>
#include <dynarmic/interface/A32/coprocessor.h>
#include <dynarmic/interface/A32/native_code_template.h>
#include <dynarmic/ir/basic_block.h>
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include "dynarmic_ir_artifact.hpp"
#include "jit_backend_capabilities.hpp"
#include "foundation/arm_unpredictable_instruction.hpp"
#include "foundation/jit_artifact.hpp"
#include "foundation/jit_code_cache_governor.hpp"
#include "foundation/jit_execution_budget.hpp"
#include "foundation/jit_native_preimport_tracker.hpp"
#include "foundation/jit_translation_profile.hpp"
#include "foundation/jit_work_policy.hpp"
#include "foundation/performance.hpp"

namespace ilemu {
namespace {

    [[nodiscard]] bool jit_env_flag(const char* name) noexcept
    {
        const char* value = std::getenv(name);
        return value != nullptr && value[0] == '1';
    }

    [[nodiscard]] bool jit_native_template_enabled() noexcept
    {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
        // Same-process templates reuse the full artifact identity and live
        // dependencies. Keep a diagnostic opt-out for controlled comparisons.
        static const bool enabled =
            !jit_env_flag("ILEMU_JIT_DISABLE_NATIVE_TEMPLATES");
        return enabled;
#else
        return false;
#endif
    }

    [[nodiscard]] bool jit_demand_disabled() noexcept
    {
        static const bool disabled =
            jit_env_flag("ILEMU_JIT_DISABLE_DEMAND_ARTIFACT");
        return disabled;
    }

    [[nodiscard]] bool jit_sync_preload_disabled() noexcept
    {
        static const bool disabled =
            jit_env_flag("ILEMU_JIT_DISABLE_SYNC_PRELOAD");
        return disabled;
    }

    [[nodiscard]] bool jit_portable_handoff_disabled() noexcept
    {
        static const bool disabled =
            jit_env_flag("ILEMU_JIT_DISABLE_PORTABLE_HANDOFF");
        return disabled;
    }

    [[nodiscard]] bool jit_sync_disk_lookup_enabled() noexcept
    {
        // Guest demand admission is memory/hotset-only by default. A
        // synchronous disk payload is reserved for explicit experiments and
        // background-style acceptance runs; it must never extend the normal CPU
        // slice.
        static const bool enabled =
            jit_env_flag("ILEMU_JIT_ALLOW_SYNC_DISK_LOOKUP") &&
            !jit_env_flag("ILEMU_JIT_MEMORY_ONLY_LOOKUP");
        return enabled;
    }

    [[nodiscard]] std::uint64_t demand_probe_fingerprint(
        const JitArtifactKey& key) noexcept
    {
        // Workspace collision tests can force two deliberately different keys
        // to share the diagnostic filter. The full key comparison below remains
        // the correctness check; this hook is never enabled in normal runs.
        static const bool force_test_collision =
            jit_env_flag("ILEMU_TEST_DEMAND_PROBE_FINGERPRINT_COLLISION");
        if (force_test_collision)
            return 0x9e3779b97f4a7c15ULL;
        return static_cast<std::uint64_t>(JitArtifactKeyHash { }(key));
    }

    [[nodiscard]] bool
    jit_test_ignore_demand_probe_content_generation() noexcept
    {
        static const bool enabled =
            jit_env_flag("ILEMU_TEST_DEMAND_PROBE_IGNORE_CONTENT_GENERATION");
        return enabled;
    }

    [[nodiscard]] Dynarmic::A32::ArchVersion dynarmic_architecture_version(
        ArmArchitectureVersion version)
    {
        switch (version) {
        case ArmArchitectureVersion::Armv6K:
            return Dynarmic::A32::ArchVersion::v6K;
        case ArmArchitectureVersion::Armv7:
            return Dynarmic::A32::ArchVersion::v7;
        case ArmArchitectureVersion::Armv8:
            return Dynarmic::A32::ArchVersion::v8;
        }
        throw std::invalid_argument { "unsupported ARM architecture version" };
    }

    constexpr std::size_t jit_link_cell_count = 10U;
#if defined(__aarch64__) || defined(_M_ARM64)
    using NativeA32JitState = Dynarmic::Backend::Arm64::A32JitState;
    constexpr std::size_t fast_dispatch_table_size =
        Dynarmic::Backend::Arm64::FastDispatchCache::entry_count;
#else
    using NativeA32JitState = Dynarmic::Backend::X64::A32JitState;
    constexpr std::size_t fast_dispatch_table_size =
        Dynarmic::Backend::X64::FastDispatchCache::entry_count;
#endif
    constexpr std::size_t fast_dispatch_entry_bytes =
        sizeof(std::uint64_t) * 2U;
    constexpr std::size_t host_code_page_size = 4096U;

    // Keep timestamps in the counter domain. Only scale differences, so a
    // long host uptime never costs precision in a short execution sample.
    [[nodiscard]] double jit_counter_scale() noexcept
    {
#if defined(__x86_64__) || defined(_M_X64)
#if defined(__GNUC__) || defined(__clang__)
        unsigned eax, ebx, ecx, edx;
        if (!__get_cpuid(0x80000007U, &eax, &ebx, &ecx, &edx) || !(edx & (1U << 8U)))
            return 0; // No invariant TSC.
#endif
#if defined(__linux__)
        // Only trust cross-CPU TSC synchronization when the kernel itself uses TSC.
        std::array<char, 8> clocksource { };
        if (auto* file = std::fopen("/sys/devices/system/clocksource/clocksource0/current_clocksource", "r")) {
            const auto read = std::fread(clocksource.data(), 1, clocksource.size() - 1U, file);
            std::fclose(file);
            if (read < 3U || std::memcmp(clocksource.data(), "tsc", 3U) != 0)
                return 0;
        } else {
            return 0;
        }
#endif
        using Clock = std::chrono::steady_clock;
        // Bracket each clock sample so a preemption between the two
        // reads cannot silently skew every subsequent execution budget.
        const auto sample = [](Clock::time_point& time) -> std::uint64_t {
            for (unsigned i = 0; i < 4U; ++i) {
                const auto before = __rdtsc();
                time = Clock::now();
                const auto span = __rdtsc() - before;
                if (span <= 1024U)
                    return before + span / 2U;
            }
            return 0;
        };
        std::array<double, 3> rates { };
        for (auto& rate : rates) {
            Clock::time_point start, end;
            const auto first = sample(start);
            std::this_thread::sleep_for(std::chrono::microseconds { 500 });
            const auto last = sample(end);
            if (!first || !last || last <= first)
                return 0;
            const auto elapsed = std::chrono::duration<double, std::nano>(end - start).count();
            if (elapsed <= 0.0)
                return 0;
            rate = static_cast<double>(last - first) / elapsed;
            if (rate < 0.1 || rate > 10.0)
                return 0;
        }
        std::sort(rates.begin(), rates.end());
        return 1.0 / rates[1];
#elif defined(__aarch64__)
        std::uint64_t frequency;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
        return frequency ? 1e9 / static_cast<double>(frequency) : 0;
#else
        return 0;
#endif
    }

    const double jit_ns_per_tick = jit_counter_scale();

    [[nodiscard]] inline std::uint64_t jit_now() noexcept
    {
#if defined(__x86_64__) || defined(_M_X64)
        if (jit_ns_per_tick != 0.0) {
            // A worker migrating between cores must never gain slice time.
            static thread_local std::uint64_t last;
            last = std::max<std::uint64_t>(last, __rdtsc());
            return last;
        }
#elif defined(__aarch64__)
        if (jit_ns_per_tick != 0.0) {
            std::uint64_t ticks;
            asm volatile("isb; mrs %0, cntvct_el0" : "=r"(ticks) :: "memory");
            return ticks;
        }
#endif
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    [[nodiscard]] inline std::chrono::nanoseconds jit_elapsed_since(std::uint64_t start) noexcept
    {
        const auto now = jit_now();
        if (jit_ns_per_tick == 0.0)
            return std::chrono::nanoseconds { now >= start ? static_cast<std::int64_t>(now - start) : 0 };
#if defined(__aarch64__)
        const auto delta = (now - start) & ((UINT64_C(1) << 56U) - 1U);
#else
        const auto delta = now >= start ? now - start : 0U;
#endif
        const auto scaled = static_cast<double>(delta) * jit_ns_per_tick;
        constexpr double limit = static_cast<double>(std::numeric_limits<std::int64_t>::max() - 1024);
        return std::chrono::nanoseconds {
            scaled >= limit ? std::numeric_limits<std::int64_t>::max() : static_cast<std::int64_t>(scaled)
        };
    }

    constexpr auto default_host_cooperative_slice_budget =
        std::chrono::milliseconds { 2 };
    constexpr std::uint32_t host_yield_initial_check_interval = 32U;
    constexpr std::uint32_t host_yield_min_check_interval = 4U;
    constexpr std::uint32_t host_yield_max_check_interval = 64U;
    constexpr std::uint64_t host_yield_initial_tick_budget = 2048U;
    constexpr std::uint64_t host_yield_min_tick_budget = 256U;
    constexpr std::uint64_t host_yield_max_tick_budget = 8192U;
    constexpr auto host_yield_urgent_window = std::chrono::microseconds { 250 };
    constexpr std::size_t jit_profile_precompile_batch_size = 16U;
    constexpr std::size_t jit_profile_precompile_target_queue_entry_capacity =
        jit_profile_precompile_batch_size;
    constexpr std::size_t jit_profile_precompile_queue_entry_capacity =
        jit_profile_precompile_target_queue_entry_capacity *
        jit_precompile_target_count;
    // A cache-generation recovery revisits only the most recent interaction
    // tail even though the recorder retains an entire sustained startup.
    constexpr std::size_t jit_profile_recency_recovery_location_capacity =
        32'768U;
    // Catalog warming is an optional background hint. Keep its per-runtime
    // admission bounded so a large catalog cannot turn an explicit experiment
    // into a resident queue of every entry point in the image set.
    constexpr std::size_t jit_catalog_precompile_queue_entry_capacity = 512U;
    constexpr std::size_t jit_completed_precompile_entry_capacity = 2048U;
    static_assert(sizeof(void*) == sizeof(std::uint64_t));

    // Queue memory statistics are published while the queue mutex is held, then
    // read by observers without taking that mutex or walking any queue
    // container. A short seqlock keeps the fixed-size payload coherent while
    // all payload values remain atomic, so readers never race with a
    // state-change publisher.
    class AtomicJitPrecompileMemorySnapshot {
    public:
        static constexpr std::size_t top_value_count = 29U;
        static constexpr std::size_t source_value_count = 18U;

        void publish(const JitPrecompileMemoryStats& current,
            const JitPrecompileMemoryStats& peak) noexcept
        {
            sequence_.fetch_add(1U, std::memory_order_acq_rel);

            const std::array<std::size_t, top_value_count> top_values {
                current.profile_queue_entries,
                current.profile_queue_capacity_entries,
                current.catalog_queue_entries,
                current.generic_queue_entries,
                current.pending_entries,
                current.inflight_entries,
                current.deferred_entries,
                current.completed_entries,
                current.estimated_queue_entry_bytes,
                current.queue_bucket_bytes,
                current.queue_node_bytes,
                current.queue_block_bytes,
                current.profile_recorder_bytes,
                current.native_profile_prediction_bytes,
                current.native_preimport_tracker_bytes,
                peak.profile_queue_entries_peak,
                peak.catalog_queue_entries_peak,
                peak.generic_queue_entries_peak,
                peak.pending_entries_peak,
                peak.inflight_entries_peak,
                peak.deferred_entries_peak,
                peak.completed_entries_peak,
                peak.estimated_queue_entry_bytes_peak,
                peak.queue_bucket_bytes_peak,
                peak.queue_node_bytes_peak,
                peak.queue_block_bytes_peak,
                peak.profile_recorder_bytes_peak,
                peak.native_profile_prediction_bytes_peak,
                peak.native_preimport_tracker_bytes_peak,
            };
            for (std::size_t index = 0; index < top_values.size(); ++index)
                top_[index].store(
                    to_uint64(top_values[index]), std::memory_order_relaxed);

            for (std::size_t source_index = 0;
                source_index < jit_precompile_source_count; ++source_index) {
                const auto& now = current.by_source[source_index];
                const auto& source_peak = peak.by_source[source_index];
                const std::array<std::size_t, source_value_count>
                    source_values {
                        now.queued_entries,
                        now.pending_entries,
                        now.inflight_entries,
                        now.deferred_entries,
                        now.completed_entries,
                        now.estimated_queue_entry_bytes,
                        now.queue_bucket_bytes,
                        now.queue_node_bytes,
                        now.queue_block_bytes,
                        source_peak.queued_entries_peak,
                        source_peak.pending_entries_peak,
                        source_peak.inflight_entries_peak,
                        source_peak.deferred_entries_peak,
                        source_peak.completed_entries_peak,
                        source_peak.estimated_queue_entry_bytes_peak,
                        source_peak.queue_bucket_bytes_peak,
                        source_peak.queue_node_bytes_peak,
                        source_peak.queue_block_bytes_peak,
                    };
                for (std::size_t value_index = 0;
                    value_index < source_values.size(); ++value_index) {
                    by_source_[source_index][value_index].store(
                        to_uint64(source_values[value_index]),
                        std::memory_order_relaxed);
                }
            }

            sequence_.fetch_add(1U, std::memory_order_release);
        }

        [[nodiscard]] JitPrecompileMemoryStats read() const noexcept
        {
            for (;;) {
                const auto before = sequence_.load(std::memory_order_acquire);
                if ((before & 1U) != 0U)
                    continue;

                JitPrecompileMemoryStats result;
                const auto load = [&](const std::atomic<std::uint64_t>& value) {
                    return to_size(value.load(std::memory_order_relaxed));
                };
                result.profile_queue_entries = load(top_[0]);
                result.profile_queue_capacity_entries = load(top_[1]);
                result.catalog_queue_entries = load(top_[2]);
                result.generic_queue_entries = load(top_[3]);
                result.pending_entries = load(top_[4]);
                result.inflight_entries = load(top_[5]);
                result.deferred_entries = load(top_[6]);
                result.completed_entries = load(top_[7]);
                result.estimated_queue_entry_bytes = load(top_[8]);
                result.queue_bucket_bytes = load(top_[9]);
                result.queue_node_bytes = load(top_[10]);
                result.queue_block_bytes = load(top_[11]);
                result.profile_recorder_bytes = load(top_[12]);
                result.native_profile_prediction_bytes = load(top_[13]);
                result.native_preimport_tracker_bytes = load(top_[14]);
                result.profile_queue_entries_peak = load(top_[15]);
                result.catalog_queue_entries_peak = load(top_[16]);
                result.generic_queue_entries_peak = load(top_[17]);
                result.pending_entries_peak = load(top_[18]);
                result.inflight_entries_peak = load(top_[19]);
                result.deferred_entries_peak = load(top_[20]);
                result.completed_entries_peak = load(top_[21]);
                result.estimated_queue_entry_bytes_peak = load(top_[22]);
                result.queue_bucket_bytes_peak = load(top_[23]);
                result.queue_node_bytes_peak = load(top_[24]);
                result.queue_block_bytes_peak = load(top_[25]);
                result.profile_recorder_bytes_peak = load(top_[26]);
                result.native_profile_prediction_bytes_peak = load(top_[27]);
                result.native_preimport_tracker_bytes_peak = load(top_[28]);
                for (std::size_t source_index = 0;
                    source_index < jit_precompile_source_count;
                    ++source_index) {
                    auto& source = result.by_source[source_index];
                    source.queued_entries = load(by_source_[source_index][0]);
                    source.pending_entries = load(by_source_[source_index][1]);
                    source.inflight_entries = load(by_source_[source_index][2]);
                    source.deferred_entries = load(by_source_[source_index][3]);
                    source.completed_entries =
                        load(by_source_[source_index][4]);
                    source.estimated_queue_entry_bytes =
                        load(by_source_[source_index][5]);
                    source.queue_bucket_bytes =
                        load(by_source_[source_index][6]);
                    source.queue_node_bytes = load(by_source_[source_index][7]);
                    source.queue_block_bytes =
                        load(by_source_[source_index][8]);
                    source.queued_entries_peak =
                        load(by_source_[source_index][9]);
                    source.pending_entries_peak =
                        load(by_source_[source_index][10]);
                    source.inflight_entries_peak =
                        load(by_source_[source_index][11]);
                    source.deferred_entries_peak =
                        load(by_source_[source_index][12]);
                    source.completed_entries_peak =
                        load(by_source_[source_index][13]);
                    source.estimated_queue_entry_bytes_peak =
                        load(by_source_[source_index][14]);
                    source.queue_bucket_bytes_peak =
                        load(by_source_[source_index][15]);
                    source.queue_node_bytes_peak =
                        load(by_source_[source_index][16]);
                    source.queue_block_bytes_peak =
                        load(by_source_[source_index][17]);
                }

                const auto after = sequence_.load(std::memory_order_acquire);
                if (before == after)
                    return result;
            }
        }

    private:
        static std::uint64_t to_uint64(std::size_t value) noexcept
        {
            if constexpr (sizeof(std::size_t) > sizeof(std::uint64_t)) {
                return std::min<std::size_t>(
                    value, std::numeric_limits<std::uint64_t>::max());
            } else {
                return static_cast<std::uint64_t>(value);
            }
        }

        static std::size_t to_size(std::uint64_t value) noexcept
        {
            if constexpr (sizeof(std::size_t) < sizeof(std::uint64_t)) {
                return static_cast<std::size_t>(std::min<std::uint64_t>(
                    value, std::numeric_limits<std::size_t>::max()));
            } else {
                return static_cast<std::size_t>(value);
            }
        }

        std::atomic<std::uint64_t> sequence_ { };
        std::array<std::atomic<std::uint64_t>, top_value_count> top_ { };
        std::array<std::array<std::atomic<std::uint64_t>, source_value_count>,
            jit_precompile_source_count>
            by_source_ { };
    };

    class CpuRunPhaseDiagnostics {
    public:
        static constexpr auto first_kind =
            static_cast<std::size_t>(PerfLatencyKind::CpuRunLockWait);
        static constexpr auto last_kind =
            static_cast<std::size_t>(PerfLatencyKind::CpuRunTotal);
        static constexpr auto phase_count = last_kind - first_kind + 1U;

        CpuRunPhaseDiagnostics(std::uint32_t process_id,
            std::uint32_t processor_id, std::uint32_t execution_slot,
            std::uint64_t requested_ticks)
            : process_id_ { process_id }
            , processor_id_ { processor_id }
            , execution_slot_ { execution_slot }
            , requested_ticks_ { requested_ticks }
            , enabled_ {
                performance_counters().cpu_source_diagnostics_enabled()
            }
        {
            if (enabled_) {
                total_started_ = std::chrono::steady_clock::now();
                phase_started_ = total_started_;
            }
        }

        CpuRunPhaseDiagnostics(const CpuRunPhaseDiagnostics&) = delete;
        CpuRunPhaseDiagnostics& operator=(
            const CpuRunPhaseDiagnostics&) = delete;

        ~CpuRunPhaseDiagnostics()
        {
            if (!enabled_)
                return;
            const auto ended = std::chrono::steady_clock::now();
            const auto elapsed = ended - total_started_;
            phase_nanoseconds_.back() = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed)
                    .count());
            performance_counters().record_cpu_run_phases(process_id_,
                processor_id_, execution_slot_, total_started_, ended,
                phase_nanoseconds_, requested_ticks_, consumed_ticks_,
                host_yield_checks_, host_yielded_, svc_calls_, svc_,
                halt_reason_, program_counters_);
        }

        void checkpoint(PerfLatencyKind kind)
        {
            if (!enabled_)
                return;
            const auto ended = std::chrono::steady_clock::now();
            const auto index = static_cast<std::size_t>(kind) - first_kind;
            if (index < phase_nanoseconds_.size() - 1U) {
                phase_nanoseconds_[index] = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        ended - phase_started_)
                        .count());
            }
            phase_started_ = ended;
        }

        void record_entry(const Cpu& cpu)
        {
            if (!enabled_)
                return;
            program_counters_ = { cpu.registers()[15], cpu.registers()[14],
                cpu.cpsr(), cpu.registers()[15], cpu.registers()[14], cpu.cpsr() };
        }

        void record_exit(const Cpu& cpu)
        {
            if (!enabled_)
                return;
            program_counters_[3] = cpu.registers()[15];
            program_counters_[4] = cpu.registers()[14];
            program_counters_[5] = cpu.cpsr();
        }

        void record_result(std::uint64_t consumed_ticks,
            std::uint64_t host_yield_checks, bool host_yielded,
            std::uint64_t svc_calls, std::optional<std::uint32_t> svc,
            Dynarmic::HaltReason halt_reason) noexcept
        {
            consumed_ticks_ = consumed_ticks;
            host_yield_checks_ = host_yield_checks;
            host_yielded_ = host_yielded;
            svc_calls_ = svc_calls;
            svc_ = svc;
            halt_reason_ = static_cast<std::uint32_t>(halt_reason);
        }

    private:
        std::uint32_t process_id_ { };
        std::uint32_t processor_id_ { };
        std::uint32_t execution_slot_ { };
        std::uint64_t requested_ticks_ { };
        std::uint64_t consumed_ticks_ { };
        std::uint64_t host_yield_checks_ { };
        bool host_yielded_ { };
        std::uint64_t svc_calls_ { };
        std::optional<std::uint32_t> svc_;
        std::uint32_t halt_reason_ { };
        std::array<std::uint32_t, 6> program_counters_ { };
        bool enabled_ { };
        std::chrono::steady_clock::time_point total_started_;
        std::chrono::steady_clock::time_point phase_started_;
        std::array<std::uint64_t, phase_count> phase_nanoseconds_ { };
    };

    [[nodiscard]] std::uint64_t logical_committed_code_bytes(
        std::uint64_t used_bytes) noexcept
    {
        // Linux Dynarmic maps the complete slab in one anonymous mapping and
        // does not expose a page-commit counter.  Count the emitted code range
        // rounded to host pages as logical committed code; physical residency
        // remains the separately sampled process RSS.
        if (used_bytes == 0U)
            return 0U;
        const auto remainder = used_bytes % host_code_page_size;
        return used_bytes +
               (remainder == 0U ? 0U : host_code_page_size - remainder);
    }

    constexpr std::uint32_t jit_artifact_hle_abi_version = 1U;
    constexpr std::uint32_t jit_artifact_backend_abi_version = 4U;
    constexpr std::uint64_t jit_artifact_codegen_options = 1U;
    // Layout identity no longer contains host vnode metadata. Keep old records
    // safely unusable even if a caller happens to reconstruct the same key
    // shape.
    constexpr std::uint32_t jit_artifact_format_version = 8U;

#ifndef ILEMU_DYNARMIC_BUILD_FINGERPRINT
#define ILEMU_DYNARMIC_BUILD_FINGERPRINT 0x0ULL
#endif

    constexpr std::uint64_t jit_artifact_dynarmic_build_fingerprint =
        ILEMU_DYNARMIC_BUILD_FINGERPRINT;
    // A zero fingerprint means the dependency producer could not be identified
    // (for example, when Dynarmic is supplied without its Git metadata).  Such
    // a key cannot establish producer compatibility, so it must never authorize
    // a persistent IR import.
    constexpr bool jit_artifact_producer_fingerprint_available =
        jit_artifact_dynarmic_build_fingerprint != 0U;

    [[nodiscard]] ArmCpuModelKind jit_artifact_cpu_model(
        const ArmCpuModel& cpu_model) noexcept
    {
        return cpu_model.kind();
    }

    [[nodiscard]] JitHostIsa jit_artifact_host_isa() noexcept
    {
#if defined(__aarch64__) || defined(_M_ARM64)
        return JitHostIsa::Arm64;
#elif defined(__x86_64__) || defined(_M_X64)
        return JitHostIsa::X86_64;
#else
        return JitHostIsa::Unknown;
#endif
    }

    [[nodiscard]] std::uint64_t jit_artifact_host_feature_mask() noexcept
    {
        static const auto mask = [] {
            std::uint64_t result = 0;
#if (defined(__GNUC__) || defined(__clang__)) &&                               \
    (defined(__x86_64__) || defined(_M_X64))
            // Keep these bit positions aligned with Dynarmic's X64 HostFeature
            // enum. Its emitter selects different instructions for these
            // capabilities, so the portable-IR key must distinguish them even
            // though the artifact itself is not native host code.
            __builtin_cpu_init();
            if (__builtin_cpu_supports("ssse3"))
                result |= std::uint64_t { 1 } << 0U;
            if (__builtin_cpu_supports("sse4.1"))
                result |= std::uint64_t { 1 } << 1U;
            if (__builtin_cpu_supports("sse4.2"))
                result |= std::uint64_t { 1 } << 2U;
            if (__builtin_cpu_supports("avx"))
                result |= std::uint64_t { 1 } << 3U;
            if (__builtin_cpu_supports("avx2"))
                result |= std::uint64_t { 1 } << 4U;
            if (__builtin_cpu_supports("avx512f"))
                result |= std::uint64_t { 1 } << 5U;
            if (__builtin_cpu_supports("avx512cd"))
                result |= std::uint64_t { 1 } << 6U;
            if (__builtin_cpu_supports("avx512vl"))
                result |= std::uint64_t { 1 } << 7U;
            if (__builtin_cpu_supports("avx512bw"))
                result |= std::uint64_t { 1 } << 8U;
            if (__builtin_cpu_supports("avx512dq"))
                result |= std::uint64_t { 1 } << 9U;
            if (__builtin_cpu_supports("avx512bitalg"))
                result |= std::uint64_t { 1 } << 10U;
            if (__builtin_cpu_supports("avx512vbmi"))
                result |= std::uint64_t { 1 } << 11U;
            if (__builtin_cpu_supports("pclmul"))
                result |= std::uint64_t { 1 } << 12U;
            if (__builtin_cpu_supports("f16c"))
                result |= std::uint64_t { 1 } << 13U;
            if (__builtin_cpu_supports("fma"))
                result |= std::uint64_t { 1 } << 14U;
            if (__builtin_cpu_supports("aes"))
                result |= std::uint64_t { 1 } << 15U;
            if (__builtin_cpu_supports("sha"))
                result |= std::uint64_t { 1 } << 16U;
            if (__builtin_cpu_supports("popcnt"))
                result |= std::uint64_t { 1 } << 17U;
            if (__builtin_cpu_supports("bmi"))
                result |= std::uint64_t { 1 } << 18U;
            if (__builtin_cpu_supports("bmi2"))
                result |= std::uint64_t { 1 } << 19U;
            if (__builtin_cpu_supports("lzcnt"))
                result |= std::uint64_t { 1 } << 20U;
            if (__builtin_cpu_supports("gfni"))
                result |= std::uint64_t { 1 } << 21U;
#endif
            return result;
        }();
        return mask;
    }

    [[nodiscard]] constexpr bool portable_artifact_import_supported() noexcept
    {
        return JitBackendCapabilities::portable_ir;
    }

} // namespace

class JitCallbacks final : public Dynarmic::A32::UserCallbacks
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
    , public Dynarmic::A32::ImmutableCodeClient
#endif
{
public:
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
    bool single_stepping{};
    const SharedImmutableCodeCache* bound_immutable_cache{};

    State ObserveState() const noexcept override
    {
        const auto* guard = memory_.immutable_guard();
        if (!guard)
            return {};
        return { !single_stepping && !memory_.immutable_debug_disabled() &&
                     !guard->revoked.load() && guard->domain->page_count != 0,
            guard->domain->domain_id, guard->epoch.load() };
    }

    bool DescriptorEligible(std::uint64_t descriptor) const noexcept override
    {
        return !single_stepping && !(descriptor & (1ULL << 33)) &&
            memory_.immutable_domain_contains(static_cast<std::uint32_t>(descriptor));
    }

    bool IsValidatedSharedEntryFast(std::uint64_t descriptor) const noexcept override
    {
        if (single_stepping || (descriptor & (1ULL << 33)))
            return false;
        const auto* guard = memory_.immutable_guard();
        if (!guard || guard->revoked.load(std::memory_order_acquire) ||
            !guard->domain_verified.load(std::memory_order_acquire) ||
            memory_.immutable_debug_disabled())
            return false;
        const auto* page = guard->domain->page(static_cast<std::uint32_t>(descriptor));
        return page && !guard->test(guard->excluded_pages, page->bit) &&
            !guard->cache.is_globally_excluded(page->bit);
    }

    bool ValidateSharedEntry(std::uint64_t descriptor) noexcept override
    {
        if (IsValidatedSharedEntryFast(descriptor))
            return true;
        try {
            return DescriptorEligible(descriptor) && memory_.verify_canonical_immutable_domain() &&
                IsValidatedSharedEntryFast(descriptor);
        } catch (...) {
            return false;
        }
    }

    void NoteSharedHit(std::uint64_t) noexcept override {}

    // A page-end Thumb decode may read four bytes. Only an explicit proof
    // covering both halves can justify importing such a native template.
    static bool native_entry_covered(std::uint32_t pc, const JitArtifactData& data) noexcept
    {
        constexpr auto page_size = AddressSpace::page_size;
        if ((pc & (page_size - 1U)) <= page_size - 4U)
            return true;
        if (data.implicit_native_page_dependency || pc > UINT32_MAX - 3U)
            return false;
        unsigned covered = 0;
        for (const auto& dep : data.code_dependencies) {
            const auto end = std::uint64_t{dep.address} + dep.size;
            if (!dep.size || end > (1ULL << 32))
                return false;
            for (unsigned i = 0; i < 4; ++i) {
                if (dep.address <= pc + i && pc + i < end)
                    covered |= 1U << i;
            }
        }
        return covered == 0xFU;
    }

    bool CertifyCurrentTemplate(std::uint64_t descriptor) const noexcept override
    {
        if (certify_current_template(descriptor))
            return true;
        if (const auto* guard = memory_.immutable_guard())
            guard->cache.cert_failed_count.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

#if defined(__x86_64__) || defined(_M_X64)
    bool CertifyCurrentTranslation(std::uint64_t descriptor) const noexcept override
    {
        if (FilePageFaultScope::suspended() ||
            compilation_mode_ == JitCompilationMode::Baseline ||
            !translation_block_ || constant_dependency_failed_ ||
            !DescriptorEligible(descriptor))
            return false;
        const auto pc = static_cast<std::uint32_t>(descriptor);
        constexpr auto page_size = AddressSpace::page_size;
        if (translation_code_page_ != (pc & ~(page_size - 1U)) ||
            (pc & (page_size - 1U)) > page_size - 4U)
            return false;
        try {
            if (!memory_.verify_canonical_immutable_domain())
                return false;
            const auto* guard = memory_.immutable_guard();
            if (!guard)
                return false;
            const auto visit = [&](bool publish) {
                const auto check_range = [&](std::uint32_t address, std::uint32_t size) {
                    const auto end = std::uint64_t{address} + size;
                    if (!size || end > (1ULL << 32))
                        return false;
                    for (std::uint64_t base = address & ~(page_size - 1U);
                         base < end; base += page_size) {
                        const auto* page = guard->domain->page(static_cast<std::uint32_t>(base));
                        if (!page || guard->test(guard->excluded_pages, page->bit) ||
                            guard->cache.is_globally_excluded(page->bit))
                            return false;
                        if (publish && !guard->cache.publish(page->bit))
                            return false;
                    }
                    return true;
                };
                if (!check_range(translation_code_page_, page_size))
                    return false;
                for (const auto& dep : translation_constant_dependencies_) {
                    if (!check_range(dep.address, dep.size))
                        return false;
                }
                return true;
            };
            return visit(false) &&
                translation_vm_generation_ == memory_.executable_content_generation() &&
                visit(true) && IsValidatedSharedEntryFast(descriptor) &&
                translation_vm_generation_ == memory_.executable_content_generation();
        } catch (...) {
            return false;
        }
    }
#endif

    bool certify_current_template(std::uint64_t descriptor) const noexcept
    {
        const auto& artifact = native_template_lookup_.artifact;
        if (!DescriptorEligible(descriptor) || !artifact ||
            artifact->key.location_descriptor != descriptor)
            return false;
        const auto& data = artifact->data;
        if (!data.native_only() || data.native_template->IsBaseline() ||
            (!data.implicit_native_page_dependency && data.code_dependencies.empty()))
            return false;
        const auto pc = static_cast<std::uint32_t>(descriptor);
        constexpr auto page_size = AddressSpace::page_size;
        if (!native_entry_covered(pc, data))
            return false;
        try {
            if (!memory_.verify_canonical_immutable_domain())
                return false;
            const auto* guard = memory_.immutable_guard();
            if (!guard)
                return false;
            // Preflight the entire template before reserving any page. Repeat
            // the walk without allocating a page list on the import path.
            const auto visit = [&](bool publish) {
                const auto check_range = [&](std::uint32_t address, std::uint32_t size,
                                             const ContentIdentity* identity) {
                    const auto end = std::uint64_t{address} + size;
                    if (!size || end > (1ULL << 32))
                        return false;
                    for (std::uint64_t base = address & ~(page_size - 1U);
                         base < end; base += page_size) {
                        const auto* page = guard->domain->page(static_cast<std::uint32_t>(base));
                        if (!page || guard->test(guard->excluded_pages, page->bit) ||
                            guard->cache.is_globally_excluded(page->bit))
                            return false;
                        // ExecutableIdentityCache hashes the source file digest.
                        const auto& interval = guard->domain->intervals[page->interval - 1];
                        if (identity && interval.executable_identity != *identity)
                            return false;
                        if (publish && !guard->cache.publish(page->bit))
                            return false;
                    }
                    return true;
                };
                if (!check_range(pc, 1, &artifact->key.content_identity))
                    return false;
                for (const auto& dep : data.code_dependencies) {
                    if (!check_range(dep.address, dep.size, &dep.content_identity))
                        return false;
                }
                // NativeCodeTemplateLookup already checked the exact live values.
                for (const auto& dep : data.constant_dependencies) {
                    if (!check_range(dep.address, dep.size, nullptr))
                        return false;
                }
                return true;
            };
            return visit(false) &&
                native_template_vm_generation_ == memory_.executable_content_generation() &&
                visit(true) && IsValidatedSharedEntryFast(descriptor) &&
                native_template_vm_generation_ == memory_.executable_content_generation();
        } catch (...) {
            return false;
        }
    }
#endif
    void set_compilation_mode(JitCompilationMode mode) noexcept
    {
        if (mode != compilation_mode_)
            native_page_key_valid_ = false;
        compilation_mode_ = mode;
        artifact_key_base_.codegen_options = jit_artifact_codegen_options |
            (mode == JitCompilationMode::Baseline ? 2U << 8U : 0U) |
            (static_cast<std::uint64_t>(jit_compilation_block_limit(mode)) << 32U);
    }
    [[nodiscard]] JitCompilationMode compilation_mode() const noexcept
    {
        return compilation_mode_;
    }

    struct ValidatedArtifactBlock {
        Dynarmic::IR::Block block;
        JitArtifactLookup lookup;
    };

    enum class ArtifactImportOutcome : std::uint8_t {
        Unavailable,
        Imported,
        AlreadyPresent,
        Failed,
    };

    enum class DemandArtifactState : std::uint8_t {
        Empty,
        Staged,
        HandedOff,
        NativeEmitted,
    };

    JitCallbacks(AddressSpace& memory, const ArmCpuModel& cpu_model,
        ExecutionContext* execution_context, std::shared_ptr<JitArtifactStore> artifact_store,
        std::shared_ptr<JitNativePreimportTracker> native_preimport_tracker)
        : memory_ { memory }
        , execution_context_ { execution_context }
        , cpu_model_ { cpu_model }
        , artifact_store_ { std::move(artifact_store) }
        , native_preimport_tracker_ { std::move(native_preimport_tracker) }
    {
        fixed_artifact_model_ = artifact_store_ && cpu_model_.compilation_identity();
        if (fixed_artifact_model_) {
            artifact_key_base_.architecture = cpu_model_.architecture_version();
            artifact_key_base_.cpu_model = jit_artifact_cpu_model(cpu_model_);
            artifact_key_base_.guest_ticks_per_second = cpu_model_.ticks_per_second();
        }
        artifact_key_base_.timing_model_version = 1U;
        artifact_key_base_.hle_abi_version = jit_artifact_hle_abi_version;
        artifact_key_base_.backend_abi_version = jit_artifact_backend_abi_version;
        artifact_key_base_.dynarmic_build_fingerprint = jit_artifact_dynarmic_build_fingerprint;
        artifact_key_base_.host_isa = jit_artifact_host_isa();
        artifact_key_base_.host_feature_mask = jit_artifact_host_feature_mask();
        artifact_key_base_.artifact_format_version = jit_artifact_format_version;
    }

    // Established after lease activation and unwound before lease teardown,
    // including exceptions and early returns from Dynarmic.
    class MemoryScope {
    public:
        explicit MemoryScope(JitCallbacks& callbacks) noexcept
            : context_ { callbacks.memory_ }
            , active_ { callbacks.memory_context_ }
            , previous_ { std::exchange(active_, &context_) }
        {
        }
        ~MemoryScope() { active_ = previous_; }
    private:
        AddressSpace::ExecutionMemoryContext context_;
        const AddressSpace::ExecutionMemoryContext*& active_;
        const AddressSpace::ExecutionMemoryContext* previous_;
    };

    bool tiered_execution = false;
    std::function<bool(Dynarmic::IR::Block&, std::uint64_t, std::uint64_t)> deferred_emission;
    bool DeferCodeEmission(Dynarmic::IR::Block& block,
        std::uint64_t generation, std::uint64_t revision) override
    {
        return deferred_emission && deferred_emission(block, generation, revision);
    }
    bool DeferCodeTranslation(std::uint64_t descriptor) noexcept override
    {
        const Dynarmic::A32::LocationDescriptor location{Dynarmic::IR::LocationDescriptor{descriptor}};
        const auto pc = location.PC() & ~3U;
        return tiered_execution && !location.SingleStepping() &&
            memory_.translation_profile_stable(pc, 4) &&
            !memory_.accessible(pc, 4, MemoryPermission::Write);
    }

    void attach(Cpu* owner, Dynarmic::A32::Jit* jit)
    {
        owner_ = owner;
        jit_ = jit;
    }

    void set_process_id(std::uint32_t process_id) noexcept
    {
        process_id_ = process_id;
    }

    bool PreCodeReadHook(bool thumb, Dynarmic::A32::VAddr address,
        Dynarmic::A32::IREmitter& ir) override
    {
        const auto page = address & ~(AddressSpace::page_size - 1U);
        if (ir.block.CycleCount() != 0) {
            if (page == translation_code_page_ &&
                !(thumb && address % AddressSpace::page_size == AddressSpace::page_size - 2))
                return true;
            // Do not fault a following page before earlier instructions run.
            ir.SetTerm(Dynarmic::IR::Term::LinkBlockFast { ir.current_location });
            return false;
        }

        // Only the first instruction can establish a new block page. Later
        // instructions on another page terminate the block above.
        performance_counters().record_translation_block();
        translation_code_page_ = page;
#if defined(__x86_64__) || defined(_M_X64)
        // Only x64 emits newly translated blocks directly into a bound slab.
        const bool direct = bound_immutable_cache != nullptr;
        if (direct)
            translation_vm_generation_ = memory_.executable_content_generation();
#else
        constexpr bool direct = false;
#endif
        // The first Thumb instruction can itself straddle the page. Later
        // instructions already stop at the boundary above. Never publish a
        // one-page artifact for a potentially two-page decode.
        const bool crosses = thumb && address % AddressSpace::page_size == AddressSpace::page_size - 2;
        translation_block_ = !crosses && (direct || portable_generation_location_ ||
            explicit_artifact_publication_ || native_template_reuse_enabled())
            ? &ir.block
            : nullptr;
        translation_constant_dependencies_.clear();
        constant_dependency_failed_ = false;
        produced_native_template_.reset();
        // This fork's translator continues normal decoding when the hook
        // returns true. Returning false is reserved for a hook that already
        // emitted an IR terminal. (The comment in UserCallbacks currently says
        // the opposite.)
        return true;
    }

    void CodeTranslationCompleted(std::uint64_t location_descriptor,
        std::uint64_t translation_nanoseconds,
        const Dynarmic::IR::Block& block) noexcept override
    {
        translation_completed(
            location_descriptor, translation_nanoseconds, block);
    }

    [[nodiscard]] bool native_template_reuse_enabled() const noexcept
    {
        return artifact_store_ && jit_artifact_producer_fingerprint_available &&
               jit_native_template_enabled();
    }

    void NativeCodeTemplateProduced(
        std::shared_ptr<const Dynarmic::A32::NativeCodeTemplate> native_template)
        noexcept override
    {
        produced_native_template_ = std::move(native_template);
    }

    std::shared_ptr<const Dynarmic::A32::NativeCodeTemplate>
    NativeCodeTemplateLookup(
        std::uint64_t location_descriptor) noexcept override
    {
        const auto miss = [&]() noexcept -> std::shared_ptr<const Dynarmic::A32::NativeCodeTemplate> {
            // Avoid starting an expensive cold IR+ARM64 translation when a
            // cooperative slice (such as a throttled background daemon) has
            // already exhausted its host budget or been preempted. Require at
            // least some forward progress in this slice to prevent livelock.
            if (cooperative_execution_ && !host_yield_requested_ &&
                !portable_generation_location_ && !explicit_artifact_publication_ &&
                (consumed_ != 0U || translated_code_)) {
                maybe_check_host_yield(0U, true);
            }
            return {};
        };
        const auto diagnostics = performance_counters().cpu_source_diagnostics_enabled();
        PerformanceLatencyScope latency {
            PerfLatencyKind::JitNativeTemplateLookup, diagnostics };
        native_template_import_started_ = {};
        native_template_lookup_ = {};
        if (!artifact_store_ || !jit_artifact_producer_fingerprint_available)
            return miss();
        bool admit_native_pack = true;
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
        if (bound_immutable_cache && !bound_immutable_cache->slab->immutable_sealed() &&
            DescriptorEligible(location_descriptor)) {
            admit_native_pack = false;
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__ANDROID__)
            // x64 can emit directly into the immutable slab. A prior fallback
            // translation may still have published a reusable RAM template.
            if (!artifact_store_->has_persistent_native_cache() &&
                !artifact_store_->may_have_native_template(static_cast<std::uint32_t>(location_descriptor)))
                return miss();
#endif
        }
#endif
        if (artifact_store_->reject_absent_pc(static_cast<std::uint32_t>(location_descriptor)))
            return miss();
        try {
            const auto* key = native_artifact_key(location_descriptor);
            if (!key)
                return miss();
            const auto hash = JitArtifactKeyHash::with_location(native_page_prefix_, location_descriptor);
            auto lookup = artifact_store_->lookup_hashed(*key, hash, artifact_retention_, false,
                native_template_lookup_receipt_, admit_native_pack);
            if (!lookup || !lookup.artifact->data.native_template ||
                lookup.artifact->data.native_template->LocationDescriptor() !=
                    location_descriptor)
                return miss();
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
            if (!native_entry_covered(key->guest_pc, lookup.artifact->data))
                return miss();
            native_template_vm_generation_ = memory_.executable_content_generation();
#endif
            if (!dependencies_match(*lookup.artifact)) {
                // A new VM can name this immutable page before its first code
                // read makes it resident. Perform only the demand translator's
                // first aligned read, preserving its async fault/retry boundary,
                // then revalidate the complete live dependency before import.
                // Explicit preparation must never fault pages through this path.
                if (!lookup.artifact->data.implicit_native_page_dependency ||
                    !FilePageFaultScope::enabled() ||
                    FilePageFaultScope::suspended() ||
                    portable_generation_location_ ||
                    explicit_artifact_publication_ ||
                    !MemoryReadCode(
                        static_cast<std::uint32_t>(location_descriptor) & ~3U) ||
                    !dependencies_match(*lookup.artifact))
                    return miss();
            }
            native_template_lookup_ = std::move(lookup);
            if (diagnostics)
                native_template_import_started_ = std::chrono::steady_clock::now();
            return native_template_lookup_.artifact->data.native_template;
        } catch (...) {
            return miss();
        }
    }

    void NativeCodeTemplateCompleted(std::uint64_t location_descriptor,
        bool imported, bool newly_emitted) noexcept override
    {
        if (native_template_import_started_ != std::chrono::steady_clock::time_point {}) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - native_template_import_started_).count();
            performance_counters().record_latency(
                PerfLatencyKind::JitNativeTemplateImport, static_cast<std::uint64_t>(elapsed));
            native_template_import_started_ = {};
        }
        if (imported && newly_emitted) {
            // Copying/linking native code is cold-path work, not a sample of
            // steady-state guest throughput for the execution policy.
            translated_code_ = true;
            if (translation_recorder_) {
                static_cast<void>(
                    translation_recorder_->record(location_descriptor));
            }
        }
        if (native_template_lookup_ && artifact_store_) {
            bool immutable_resident = false;
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
            immutable_resident = imported && bound_immutable_cache &&
                native_template_lookup_.artifact->key.location_descriptor == location_descriptor &&
                IsValidatedSharedEntryFast(location_descriptor) &&
                bound_immutable_cache->contains_block(location_descriptor);
#endif
            artifact_store_->record_native_template_completed(
                native_template_lookup_, imported, newly_emitted, immutable_resident);
        }
        native_template_lookup_ = {};
        maybe_check_host_yield(0U, true);
    }

    [[nodiscard]] ArtifactImportOutcome import_artifact(Dynarmic::A32::Jit& jit,
        std::uint64_t location_descriptor) const noexcept
    {
        if constexpr (!JitBackendCapabilities::portable_ir)
            return ArtifactImportOutcome::Unavailable;
        auto validated = validated_artifact_block(location_descriptor);
        if (!validated)
            return ArtifactImportOutcome::Unavailable;
        try {
            const auto emitted =
                jit.PrecompileWithResult(std::move(validated->block));
            if (artifact_store_) {
                if (emitted ==
                    Dynarmic::A32::Jit::PortableIREmitOutcome::NativeEmitted) {
                    artifact_store_->record_native_imported(validated->lookup);
                } else if (emitted ==
                           Dynarmic::A32::Jit::PortableIREmitOutcome::
                               AlreadyPresent) {
                    artifact_store_->record_already_present(validated->lookup);
                }
            }
            switch (emitted) {
            case Dynarmic::A32::Jit::PortableIREmitOutcome::NativeEmitted:
                return ArtifactImportOutcome::Imported;
            case Dynarmic::A32::Jit::PortableIREmitOutcome::AlreadyPresent:
                return ArtifactImportOutcome::AlreadyPresent;
            case Dynarmic::A32::Jit::PortableIREmitOutcome::EmitFailed:
                return ArtifactImportOutcome::Failed;
            }
            return ArtifactImportOutcome::Failed;
        } catch (...) {
            return ArtifactImportOutcome::Failed;
        }
    }

    [[nodiscard]] bool artifact_available(
        std::uint64_t location_descriptor) const noexcept
    {
        return validated_artifact_block(location_descriptor).has_value();
    }

    [[nodiscard]] bool generate_portable_artifact(
        Dynarmic::A32::Jit& jit, std::uint64_t location_descriptor) noexcept
    {
        if constexpr (!JitBackendCapabilities::portable_ir)
            return false;
        if (!artifact_store_ || !jit_artifact_producer_fingerprint_available) {
            return false;
        }
        try {
            portable_generation_location_ = location_descriptor;
            portable_generation_published_ = false;
            jit.GeneratePortableIR(location_descriptor);
            portable_generation_location_.reset();
            return portable_generation_published_;
        } catch (...) {
            portable_generation_location_.reset();
            portable_generation_published_ = false;
            return false;
        }
    }

    void set_explicit_artifact_publication(bool enabled) noexcept
    {
        explicit_artifact_publication_ = enabled;
    }

    [[nodiscard]] JitArtifactLookup find_artifact(
        std::uint64_t location_descriptor) const noexcept
    {
        if (!artifact_store_)
            return { };
        const auto key = make_artifact_key(location_descriptor);
        return key ? artifact_store_->lookup(*key, artifact_retention_)
                   : JitArtifactLookup { };
    }

    [[nodiscard]] std::optional<JitArtifactKey> artifact_key(
        std::uint64_t location_descriptor) const noexcept
    {
        return make_artifact_key(location_descriptor);
    }

    [[nodiscard]] std::uint64_t artifact_publication_generation() const noexcept
    {
        return artifact_store_ ? artifact_store_->publication_generation() : 0U;
    }

    [[nodiscard]] bool demand_artifact_catalog_nonempty() const noexcept
    {
        return artifact_store_ && artifact_store_->has_portable_artifacts();
    }

    // Preparation is deliberately separate from the Dynarmic miss callback:
    // store lookup, dependency validation, and IR deserialization all happen
    // before Jit::Run. The miss callback only consumes this executor-local
    // slot after NativeCodeSlab::find_block has failed.
    JitDemandArtifactStageResult stage_demand_artifact(
        std::uint64_t location_descriptor, std::uint64_t slab_generation,
        const JitArtifactKey& key)
    {
        try {
            if (demand_artifact_location_ == location_descriptor &&
                demand_artifact_slab_generation_ == slab_generation &&
                demand_artifact_ &&
                demand_artifact_state_ == DemandArtifactState::Staged) {
                return JitDemandArtifactStageResult::Staged;
            }
            discard_demand_artifact();

            ArtifactValidationResult validated;
            std::uint64_t background_prepare_nanoseconds { };
            if (jit_sync_disk_lookup_enabled()) {
                validated = validate_artifact_block(location_descriptor, &key);
            } else if (!artifact_store_) {
                return JitDemandArtifactStageResult::ExactMiss;
            } else if (auto prepared =
                           artifact_store_->take_background_prepared(key)) {
                background_prepare_nanoseconds =
                    prepared->preparation_nanoseconds;
                if (!*prepared) {
                    artifact_store_->record_validation_rejection(
                        prepared->rejection);
                    return prepared->result;
                }
                if (prepared->block->Location().Value() !=
                    location_descriptor) {
                    artifact_store_->record_validation_rejection(
                        JitArtifactValidationRejection::DescriptorMismatch);
                    return JitDemandArtifactStageResult::
                        PermanentValidationFailure;
                }
                if (!dependencies_match(*prepared->lookup.artifact)) {
                    artifact_store_->record_validation_rejection(
                        JitArtifactValidationRejection::DependencyMismatch);
                    return JitDemandArtifactStageResult::
                        PermanentValidationFailure;
                }
                artifact_store_->record_validation_success();
                validated = { JitDemandArtifactStageResult::Staged,
                    ValidatedArtifactBlock { std::move(*prepared->block),
                        std::move(prepared->lookup) } };
            } else {
                switch (artifact_store_->request_background_prepare(
                    key, artifact_retention_)) {
                case JitArtifactBackgroundPrepareResult::ExactMiss:
                    return JitDemandArtifactStageResult::ExactMiss;
                case JitArtifactBackgroundPrepareResult::Queued:
                case JitArtifactBackgroundPrepareResult::Pending:
                case JitArtifactBackgroundPrepareResult::Ready:
                case JitArtifactBackgroundPrepareResult::Unavailable:
                    return JitDemandArtifactStageResult::TransientFailure;
                }
                return JitDemandArtifactStageResult::TransientFailure;
            }
            if (!validated.block) {
                return validated.result;
            }
            {
                const auto& artifact = *validated.block->lookup.artifact;
                const auto ir_bytes = artifact.data.normalized_ir.size();
                constexpr std::uint64_t base_load_nanoseconds = 35'000U;
                constexpr std::uint64_t bytes_cost_divisor = 2U;
                auto estimated_load = background_prepare_nanoseconds;
                if (estimated_load == 0U) {
                    estimated_load = base_load_nanoseconds;
                    const auto size_cost = static_cast<std::uint64_t>(
                        std::min<std::size_t>(ir_bytes / bytes_cost_divisor,
                            std::numeric_limits<std::uint64_t>::max() -
                                base_load_nanoseconds));
                    estimated_load += size_cost;
                    switch (validated.block->lookup.provenance) {
                    case JitArtifactLookupProvenance::DiskDemand:
                        estimated_load += 150'000U;
                        break;
                    case JitArtifactLookupProvenance::DiskPrefetched:
                        estimated_load += 45'000U;
                        break;
                    case JitArtifactLookupProvenance::NativePack:
                    case JitArtifactLookupProvenance::MemoryPublished:
                        break;
                    }
                }
                const auto estimated_saved =
                    artifact.data.translation_nanoseconds;
                const auto confidence =
                    artifact.data.translation_nanoseconds != 0U &&
                            artifact.data.code_dependency_count() != 0U
                        ? static_cast<std::uint8_t>(100U)
                        : static_cast<std::uint8_t>(0U);
                if (!artifact_store_->admit_demand_artifact(
                        estimated_load, estimated_saved, confidence)) {
                    return JitDemandArtifactStageResult::ExactMiss;
                }
            }
            demand_artifact_key_ = key;
            demand_artifact_location_ = location_descriptor;
            demand_artifact_slab_generation_ = slab_generation;
            demand_artifact_lookup_ = validated.block->lookup;
            demand_artifact_.emplace(std::move(validated.block->block));
            demand_artifact_state_ = DemandArtifactState::Staged;
            artifact_store_->record_staged(demand_artifact_lookup_);
            if (translation_profile_) {
                translation_profile_->note_demand_artifact_staged();
            }
            return JitDemandArtifactStageResult::Staged;
        } catch (...) {
            discard_demand_artifact();
            return JitDemandArtifactStageResult::TransientFailure;
        }
    }

    void record_demand_stage_attempt() const noexcept
    {
        if (artifact_store_)
            artifact_store_->record_demand_stage_attempt();
    }

    void record_demand_negative_probe_hit() const noexcept
    {
        if (artifact_store_)
            artifact_store_->record_demand_negative_probe_hit();
    }

    void record_demand_generation_retry() const noexcept
    {
        if (artifact_store_)
            artifact_store_->record_demand_generation_retry();
    }

    void record_demand_transient_retry() const noexcept
    {
        if (artifact_store_)
            artifact_store_->record_demand_transient_retry();
    }

    void record_demand_probe_fingerprint_hit() const noexcept
    {
        if (artifact_store_)
            artifact_store_->record_demand_probe_fingerprint_hit();
    }

    void record_demand_probe_fingerprint_collision() const noexcept
    {
        if (artifact_store_)
            artifact_store_->record_demand_probe_fingerprint_collision();
    }

    void record_demand_probe_eviction() const noexcept
    {
        if (artifact_store_)
            artifact_store_->record_demand_probe_eviction();
    }

    void record_demand_probe_size(std::size_t entries) const noexcept
    {
        if (artifact_store_)
            artifact_store_->record_demand_probe_size(entries);
    }

    [[nodiscard]] bool demand_artifact_staged(std::uint64_t location_descriptor,
        std::uint64_t slab_generation) const noexcept
    {
        return demand_artifact_location_ == location_descriptor &&
               demand_artifact_slab_generation_ == slab_generation &&
               demand_artifact_.has_value() &&
               demand_artifact_state_ == DemandArtifactState::Staged;
    }

    [[nodiscard]] bool demand_artifact_native_ready(
        std::uint64_t location_descriptor,
        std::uint64_t slab_generation) const noexcept
    {
        return demand_artifact_location_ == location_descriptor &&
               demand_artifact_slab_generation_ == slab_generation &&
               demand_artifact_state_ == DemandArtifactState::NativeEmitted;
    }

    void clear_demand_artifact() noexcept
    {
        demand_artifact_.reset();
        demand_artifact_lookup_ = { };
        demand_artifact_key_ = { };
        demand_artifact_location_ = 0;
        demand_artifact_slab_generation_ = 0;
        demand_artifact_state_ = DemandArtifactState::Empty;
    }

    void discard_demand_artifact() noexcept
    {
        if (demand_artifact_state_ != DemandArtifactState::Empty &&
            translation_profile_) {
            translation_profile_->note_demand_artifact_stage_unused();
        }
        if (demand_artifact_state_ != DemandArtifactState::Empty &&
            artifact_store_) {
            artifact_store_->record_staged_unused(demand_artifact_lookup_);
        }
        clear_demand_artifact();
    }

    void finish_demand_artifact(std::uint64_t location_descriptor) noexcept
    {
        if (demand_artifact_location_ != location_descriptor)
            return;
        if (demand_artifact_state_ == DemandArtifactState::NativeEmitted) {
            if (artifact_store_) {
                artifact_store_->record_demand_consumed(
                    demand_artifact_lookup_);
            }
            if (translation_profile_) {
                translation_profile_->note_demand_artifact_consumed();
                if (!translation_profile_->consume_profile_portable_artifact(
                        location_descriptor)) {
                    translation_profile_
                        ->note_ordinary_demand_artifact_consumed();
                }
            }
            clear_demand_artifact();
            return;
        }
        discard_demand_artifact();
    }

    [[nodiscard]] bool complete_demand_artifact_emit(
        std::uint64_t location_descriptor, std::uint64_t slab_generation,
        Dynarmic::A32::Jit::PortableIREmitOutcome outcome) noexcept
    {
        if (demand_artifact_state_ != DemandArtifactState::HandedOff ||
            demand_artifact_location_ != location_descriptor ||
            demand_artifact_slab_generation_ != slab_generation) {
            return false;
        }
        demand_artifact_.reset();
        switch (outcome) {
        case Dynarmic::A32::Jit::PortableIREmitOutcome::NativeEmitted:
            demand_artifact_state_ = DemandArtifactState::NativeEmitted;
            // Reusing IR still spends host time emitting native code. Keep
            // that work out of steady-state throughput samples and service
            // the cooperative deadline before entering the emitted block.
            translated_code_ = true;
            maybe_check_host_yield(0U, true);
            if (artifact_store_) {
                artifact_store_->record_demand_native_emitted();
            }
            return false;
        case Dynarmic::A32::Jit::PortableIREmitOutcome::AlreadyPresent:
            if (artifact_store_) {
                artifact_store_->record_already_present(
                    demand_artifact_lookup_);
            }
            discard_demand_artifact();
            return false;
        case Dynarmic::A32::Jit::PortableIREmitOutcome::EmitFailed:
            if (artifact_store_) {
                artifact_store_->record_demand_emit_failed();
            }
            discard_demand_artifact();
            return true;
        }
        return true;
    }

    // Called by Dynarmic only after its native code cache misses. This
    // function does not access the store and does not allocate or lock.
    [[nodiscard]] Dynarmic::IR::Block* take_demand_artifact(
        std::uint64_t location_descriptor,
        std::uint64_t slab_generation) noexcept
    {
        const bool hit =
            demand_artifact_ &&
            demand_artifact_state_ == DemandArtifactState::Staged &&
            demand_artifact_location_ == location_descriptor &&
            demand_artifact_slab_generation_ == slab_generation &&
            demand_artifact_key_.location_descriptor == location_descriptor &&
            demand_artifact_->Location().Value() == location_descriptor;
        performance_counters().record_jit_demand_artifact_probe(hit);
        if (!hit)
            return nullptr;
        demand_artifact_state_ = DemandArtifactState::HandedOff;
        return &*demand_artifact_;
    }

    void discard_translation_location(
        std::uint64_t location_descriptor) noexcept
    {
        if (translation_profile_) {
            translation_profile_->discard(location_descriptor);
        }
    }

private:
    struct ArtifactValidationResult {
        JitDemandArtifactStageResult result {
            JitDemandArtifactStageResult::TransientFailure
        };
        std::optional<ValidatedArtifactBlock> block;
    };

    [[nodiscard]] ArtifactValidationResult validate_artifact_block(
        std::uint64_t location_descriptor,
        const JitArtifactKey* known_key = nullptr) const noexcept
    {
        if (!artifact_store_ || !portable_artifact_import_supported() ||
            !jit_artifact_producer_fingerprint_available) {
            if (artifact_store_) {
                artifact_store_->record_validation_rejection(
                    JitArtifactValidationRejection::Unavailable);
            }
            return { JitDemandArtifactStageResult::PermanentValidationFailure,
                std::nullopt };
        }
        try {
            const auto lookup = known_key ? artifact_store_->lookup(*known_key,
                                                artifact_retention_,
                                                jit_sync_disk_lookup_enabled())
                                          : find_artifact(location_descriptor);
            if (!lookup) {
                if (lookup.transient_failure) {
                    artifact_store_->record_validation_rejection(
                        JitArtifactValidationRejection::Exception);
                    return { JitDemandArtifactStageResult::TransientFailure,
                        std::nullopt };
                }
                artifact_store_->record_validation_rejection(
                    JitArtifactValidationRejection::NoExactArtifact);
                return { JitDemandArtifactStageResult::ExactMiss,
                    std::nullopt };
            }
            const auto& artifact = *lookup.artifact;
            if (artifact.data.normalized_ir.empty()) {
                artifact_store_->record_validation_rejection(
                    JitArtifactValidationRejection::EmptyIr);
                return {
                    JitDemandArtifactStageResult::PermanentValidationFailure,
                    std::nullopt
                };
            }
            if (!dependencies_match(artifact)) {
                artifact_store_->record_validation_rejection(
                    JitArtifactValidationRejection::DependencyMismatch);
                return {
                    JitDemandArtifactStageResult::PermanentValidationFailure,
                    std::nullopt
                };
            }
            auto block = deserialize_dynarmic_ir(artifact.data.normalized_ir);
            if (!block) {
                artifact_store_->record_validation_rejection(
                    JitArtifactValidationRejection::DeserializeFailed);
                return {
                    JitDemandArtifactStageResult::PermanentValidationFailure,
                    std::nullopt
                };
            }
            if (block->Location().Value() != location_descriptor) {
                artifact_store_->record_validation_rejection(
                    JitArtifactValidationRejection::DescriptorMismatch);
                return {
                    JitDemandArtifactStageResult::PermanentValidationFailure,
                    std::nullopt
                };
            }
            artifact_store_->record_validation_success();
            return { JitDemandArtifactStageResult::Staged,
                ValidatedArtifactBlock { std::move(*block), lookup } };
        } catch (...) {
            artifact_store_->record_validation_rejection(
                JitArtifactValidationRejection::Exception);
            return { JitDemandArtifactStageResult::TransientFailure,
                std::nullopt };
        }
    }

    [[nodiscard]] std::optional<ValidatedArtifactBlock>
    validated_artifact_block(std::uint64_t location_descriptor) const noexcept
    {
        return validate_artifact_block(location_descriptor).block;
    }

    void record_constant_dependency(
        std::uint32_t address, std::uint32_t size, std::uint64_t value)
    {
        if (translation_block_ == nullptr || constant_dependency_failed_) {
            return;
        }
        const auto identity =
            executable_backing_identity(address, size);
        if (!identity) {
            constant_dependency_failed_ = true;
            return;
        }
        for (const auto& existing : translation_constant_dependencies_) {
            if (existing.address == address && existing.size == size) {
                if (existing.value != value ||
                    existing.content_identity != identity->content ||
                    existing.layout_identity != identity->layout) {
                    constant_dependency_failed_ = true;
                }
                return;
            }
        }
        try {
            translation_constant_dependencies_.push_back(JitConstantDependency {
                address, size, value, identity->content, identity->layout });
        } catch (...) {
            constant_dependency_failed_ = true;
        }
    }

    [[nodiscard]] bool dependencies_match(
        const BlockArtifact& artifact) const noexcept
    {
        if (artifact.data.implicit_native_page_dependency) {
            const auto page = artifact.key.guest_pc & ~(AddressSpace::page_size - 1U);
            // Revalidate the entire live page; a key lookup is not proof of
            // current residency, permissions, COW state or mapping identity.
            if (immutable_code_page_ && immutable_code_page_->identity &&
                immutable_code_page_->covers_identity(memory_, page, AddressSpace::page_size)) {
                const auto& current = *immutable_code_page_->identity;
                if (current.content != artifact.key.content_identity ||
                    current.layout != artifact.key.layout_identity)
                    return false;
            } else {
                const auto current = executable_backing_identity(
                    page, AddressSpace::page_size, ExecutableBackingResidency::Resident);
                if (!current || current->content != artifact.key.content_identity ||
                    current->layout != artifact.key.layout_identity)
                    return false;
            }
        } else if (artifact.data.code_dependencies.empty()) {
            return false;
        }
        for (const auto& dependency : artifact.data.code_dependencies) {
            const auto current = executable_backing_identity(
                dependency.address, dependency.size,
                ExecutableBackingResidency::Resident);
            if (!current || current->content != dependency.content_identity ||
                current->layout != dependency.layout_identity) {
                return false;
            }
        }
        for (const auto& constant : artifact.data.constant_dependencies) {
            const auto current = executable_backing_identity(
                constant.address, constant.size);
            if (!current || current->content != constant.content_identity ||
                current->layout != constant.layout_identity) {
                return false;
            }
            std::optional<std::uint64_t> value;
            switch (constant.size) {
            case 1U: {
                const auto read =
                    memory_.read8(constant.address, MemoryPermission::Read);
                if (read)
                    value = *read;
                break;
            }
            case 2U: {
                const auto read =
                    memory_.read16(constant.address, MemoryPermission::Read);
                if (read)
                    value = *read;
                break;
            }
            case 4U: {
                const auto read =
                    memory_.read32(constant.address, MemoryPermission::Read);
                if (read)
                    value = *read;
                break;
            }
            case 8U: {
                const auto read =
                    memory_.read64(constant.address, MemoryPermission::Read);
                if (read)
                    value = *read;
                break;
            }
            default:
                return false;
            }
            if (!value || *value != constant.value)
                return false;
        }
        return true;
    }

    void translation_completed(std::uint64_t location_descriptor,
        std::uint64_t translation_nanoseconds,
        const Dynarmic::IR::Block& optimized_block) noexcept
    {
        translated_code_ = true;
        // Translation does not consume guest ticks. Even individually short
        // compilations can exhaust a host slice before the execution probes
        // reach their count threshold, so check at every translation boundary.
        maybe_check_host_yield(0U, true);
        // A suspended code read emits a temporary no-execute block. Its
        // dependencies omit the unread bytes, so it cannot become an artifact.
        if (FilePageFaultScope::suspended()) {
            produced_native_template_.reset();
            return;
        }
        // Ordinary translations retain their demand counters even when they
        // publish an optional process-local native template. No IR serialization
        // or disk work is performed by that transient publication.
        if (!portable_generation_location_ && !explicit_artifact_publication_) {
            if (translation_recorder_) {
                static_cast<void>(
                    translation_recorder_->record(location_descriptor));
            }
            performance_counters().record_jit_demand_translation(
                process_id_, translation_nanoseconds);
            if (produced_native_template_) {
                static_cast<void>(publish_artifact(location_descriptor,
                    translation_nanoseconds, nullptr));
            }
            return;
        }
        const auto published = publish_artifact(
            location_descriptor, translation_nanoseconds, &optimized_block);
        if (portable_generation_location_ == location_descriptor) {
            portable_generation_published_ = published;
        }
    }

public:
    void raise_memory_fault(
        std::uint32_t address, std::size_t size, MemoryPermission access)
    {
        memory_fault(address, size, access);
    }

    std::optional<std::uint32_t> MemoryReadCode(std::uint32_t address) override
    {
        if (immutable_code_page_) {
            if (const auto value = immutable_code_page_->read32(memory_, address))
                return value;
            native_page_key_valid_ = false;
        }
        // A successful pin already proves residency. Only the checked
        // fallback needs the pager's page walk and VM observation scope.
        immutable_code_page_ = memory_.pin_immutable_executable_page(address, false, memory_context_);
        if (immutable_code_page_) {
            if (const auto value = immutable_code_page_->read32(memory_, address))
                return value;
        }
        const TaskVmEvents::Scope observation { nullptr };
        if (!prepare_file_access(address, 4, MemoryPermission::Execute)) {
            // A missing code word translates to a NoExecuteFault block. Fence
            // its publication now: another slot can see the file page through
            // an alias before the faulting slot processes its completion.
            // Include the first halfword of a straddling Thumb instruction.
            if constexpr (JitBackendCapabilities::shared_native_cache) {
                const auto overlap = std::min(address, std::uint32_t { 2 });
                if (owner_)
                    owner_->invalidate_cache_range(address - overlap, 4U + overlap);
            }
            return std::nullopt;
        }
        return memory_.read32(address, MemoryPermission::Execute);
    }

    bool InstructionFetch(std::uint32_t address, std::size_t size) override
    {
        const TaskVmEvents::Scope execution { memory_.task_vm_events() };
        if (!prepare_file_access(address, size, MemoryPermission::Execute))
            return false;
        if (memory_.prepare_instruction_fetch(address, size))
            return true;
        memory_fault(address, size, MemoryPermission::Execute);
        return false;
    }

    std::uint8_t MemoryRead8(std::uint32_t address) override
    {
        return read<std::uint8_t>(address, &AddressSpace::read8);
    }

    std::uint16_t MemoryRead16(std::uint32_t address) override
    {
        return read<std::uint16_t>(address, &AddressSpace::read16);
    }

    std::uint32_t MemoryRead32(std::uint32_t address) override
    {
        return read<std::uint32_t>(address, &AddressSpace::read32);
    }

    std::uint64_t MemoryRead64(std::uint32_t address) override
    {
        return read<std::uint64_t>(address, &AddressSpace::read64);
    }

    std::uint64_t MemoryReadConstant(std::uint32_t address,
        std::size_t width) override
    {
        switch (width) {
        case 1: return read<std::uint8_t>(address, &AddressSpace::read8, false);
        case 2: return read<std::uint16_t>(address, &AddressSpace::read16, false);
        case 4: return read<std::uint32_t>(address, &AddressSpace::read32, false);
        default: return read<std::uint64_t>(address, &AddressSpace::read64, false);
        }
    }

    void MemoryWrite8(std::uint32_t address, std::uint8_t value) override
    {
        write(address, value, &AddressSpace::write8);
    }
    void MemoryWrite16(std::uint32_t address, std::uint16_t value) override
    {
        write(address, value, &AddressSpace::write16);
    }
    void MemoryWrite32(std::uint32_t address, std::uint32_t value) override
    {
        write(address, value, &AddressSpace::write32);
    }
    void MemoryWrite64(std::uint32_t address, std::uint64_t value) override
    {
        write(address, value, &AddressSpace::write64);
    }

    void MemoryReadExclusive(std::uint32_t address, std::size_t size) override
    {
        memory_.track_exclusive_access(address, size, memory_context_);
    }

    std::uint8_t MemorySwap8(std::uint32_t address, std::uint8_t value) override
    {
        return swap(address, value, &AddressSpace::exchange8);
    }
    std::uint32_t MemorySwap32(
        std::uint32_t address, std::uint32_t value) override
    {
        return swap(address, value, &AddressSpace::exchange32);
    }

    void MemoryExecutionSuspend() override
    {
        if (jit_)
            jit_->ClearFastExclusiveState();
        memory_.suspend_parallel_access(memory_context_);
    }
    void MemoryExecutionResume() override { memory_.resume_parallel_access(memory_context_); }

    bool MemoryWriteExclusive8(std::uint32_t address, std::uint8_t value,
        std::uint8_t expected) override
    {
        return write_exclusive(
            address, value, expected, &AddressSpace::compare_exchange8);
    }
    bool MemoryWriteExclusive16(std::uint32_t address, std::uint16_t value,
        std::uint16_t expected) override
    {
        return write_exclusive(
            address, value, expected, &AddressSpace::compare_exchange16);
    }
    bool MemoryWriteExclusive32(std::uint32_t address, std::uint32_t value,
        std::uint32_t expected) override
    {
        return write_exclusive(
            address, value, expected, &AddressSpace::compare_exchange32);
    }
    bool MemoryWriteExclusive64(std::uint32_t address, std::uint64_t value,
        std::uint64_t expected) override
    {
        return write_exclusive(
            address, value, expected, &AddressSpace::compare_exchange64);
    }

    bool IsReadOnlyMemory(std::uint32_t address) override
    {
        return memory_.is_read_only_executable(address, sizeof(std::uint32_t));
    }

    void InterpreterFallback(std::uint32_t pc, std::size_t count) override
    {
        std::ostringstream message;
        message << "Dynarmic interpreter fallback at 0x" << std::hex << pc
                << " for " << std::dec << count << " instruction(s)";
        exception_ = message.str();
        jit_->HaltExecution(Dynarmic::HaltReason::UserDefined3);
    }

    void CallSVC(std::uint32_t immediate) override
    {
        if (jit_)
            jit_->ClearFastExclusiveState();
        performance_counters().record_svc();
        ++svc_calls_;
        svc_ = immediate;
        struct MemoryPause {
            AddressSpace& memory;
            explicit MemoryPause(AddressSpace& value) : memory(value)
            { memory.suspend_parallel_access(); }
            ~MemoryPause() { memory.resume_parallel_access(); }
        };
        if (owner_->svc_dispatch_mode_ == SvcDispatchMode::Deferred) {
            if (const auto callback = owner_->parallel_svc_handler_; callback.fn && !FilePageFaultScope::suspended()) {
                // While bound, Cpu::registers()/cpsr() alias the live JIT state
                // in both directions. Save the post-SVC frame for serial retry.
                const auto registers = jit_->Regs();
                const auto cpsr = jit_->Cpsr();
                const auto number = registers[12];
                const bool filesystem = number == 6U || number == 33U || number == 338U ||
                    number == 339U || number == 340U || number == 399U;
                const auto try_fast = [&] {
                    // A speculative copyin miss belongs to serial dispatch,
                    // not the enclosing instruction's page-fault retry.
                    FilePageFaultScope faults;
                    std::optional<MemoryPause> pause;
                    if (!memory_.owns_exclusive_access() && GuestExecutionCoordinator::in_execution_channel())
                        pause.emplace(memory_);
                    return callback.fn(callback.ctx, *owner_, immediate) &&
                        !FilePageFaultScope::suspended();
                };
                const auto exec_gen = memory_.executable_code_generation();
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
                const auto before = ObserveState();
#endif
                const bool handled = try_fast();
                const bool code_changed = memory_.executable_code_generation() != exec_gen;
                if (code_changed) {
                    // Publish the clear to all executors, but never re-enter
                    // Jit::ClearCache while a translated block is on the stack.
                    static_cast<void>(execution_context_->request_cache_clear());
                    jit_->HaltExecution(Dynarmic::HaltReason::CacheInvalidation);
                }
                if (handled) {
                    svc_.reset();
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
                    const auto after = ObserveState();
                    if (before.enabled != after.enabled || before.domain_id != after.domain_id ||
                        before.process_epoch != after.process_epoch)
                        jit_->HaltExecution(Dynarmic::HaltReason::CacheInvalidation);
#endif
                    // Cancellation is cheap to sample on every trap. Bound the
                    // clock probes for short syscalls, but always time long HLEs.
                    if (immediate != 0x80U || filesystem ||
                        execution::GuestCooperationScope::requested(std::memory_order_relaxed) ||
                        (++fast_syscalls_ & 15U) == 0U)
                        maybe_check_host_yield(0, true);
                    return;
                }
                jit_->Regs() = registers;
                jit_->SetCpsr(cpsr);
            }
            jit_->HaltExecution(Dynarmic::HaltReason::UserDefined2);
            return;
        }
        if (owner_->svc_handler_) {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
            const auto before = ObserveState();
#endif
            if (GuestExecutionCoordinator::in_execution_channel()) {
                const MemoryPause pause { memory_ };
                owner_->svc_handler_(*owner_, immediate);
            } else {
                owner_->svc_handler_(*owner_, immediate);
            }
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
            const auto after = ObserveState();
            if (before.enabled != after.enabled || before.domain_id != after.domain_id ||
                before.process_epoch != after.process_epoch)
                jit_->HaltExecution(Dynarmic::HaltReason::CacheInvalidation);
#endif
            // Immediate HLE executes inside Dynarmic's callback and can spend
            // far longer in host wall time than the surrounding Guest block
            // accounts in instruction ticks.  Re-check the existing host-only
            // cooperation deadline at this safe syscall boundary so the outer
            // scheduler can service an equal-priority runnable peer.
            maybe_check_host_yield(0, true);
        } else {
            jit_->HaltExecution(Dynarmic::HaltReason::UserDefined2);
        }
    }

    void ExceptionRaised(
        std::uint32_t pc, Dynarmic::A32::Exception exception) override
    {
        if (jit_)
            jit_->ClearFastExclusiveState();
        if (exception == Dynarmic::A32::Exception::Yield) {
            // ARM YIELD is a scheduler hint, not a guest fault.  The
            // translator has already advanced the guest PC before invoking
            // this callback, so route it through the existing explicit guest
            // yield boundary and let XNU choose the next runnable thread.
            jit_->HaltExecution(Dynarmic::HaltReason::UserDefined8);
            return;
        }
        if (exception == Dynarmic::A32::Exception::Breakpoint &&
            owner_->debug_breakpoints_enabled_) {
            breakpoint_ = pc;
            owner_->registers()[15] = pc;
            jit_->HaltExecution(Dynarmic::HaltReason::UserDefined7);
            return;
        }
        if (exception == Dynarmic::A32::Exception::UnpredictableInstruction) {
            const auto thumb = (jit_->Cpsr() & (1U << 5U)) != 0U;
            std::optional<std::uint32_t> instruction;
            if (thumb) {
                const auto first =
                    memory_.read16(pc, MemoryPermission::Execute);
                const auto second =
                    memory_.read16(pc + 2U, MemoryPermission::Execute);
                if (first && second) {
                    instruction =
                        (static_cast<std::uint32_t>(*first) << 16U) | *second;
                }
            } else {
                instruction = memory_.read32(pc, MemoryPermission::Execute);
            }
            if (instruction &&
                emulate_arm_unpredictable_instruction(
                    cpu_model_.unpredictable_instruction_policy(), thumb,
                    *instruction, jit_->ExtRegs())) {
                return;
            }
        }
        using Exception = Dynarmic::A32::Exception;
        using Kind = CpuException::Kind;
        switch (exception) {
        case Exception::UndefinedInstruction:
            architectural_exception_ = CpuException { Kind::UndefinedInstruction, pc };
            break;
        case Exception::UnpredictableInstruction:
            architectural_exception_ = CpuException { Kind::UnpredictableInstruction, pc };
            break;
        case Exception::Breakpoint:
            architectural_exception_ = CpuException { Kind::Breakpoint, pc };
            break;
        case Exception::NoExecuteFault:
            // A cached no-execute block need not call MemoryReadCode again.
            // Preserve the execute-fault category and address on every run.
            if (!fault_) {
                std::size_t size = sizeof(std::uint32_t);
                if ((jit_->Cpsr() & 0x20U) != 0) {
                    const TaskVmEvents::Scope observation { nullptr };
                    const auto first = memory_.read16(pc, MemoryPermission::Execute);
                    size = first && (*first & 0xf800U) >= 0xe800U ? 4U : 2U;
                }
                // A Thumb-32 decode can stop before its second halfword. The
                // entry guard then covers only the first page; fault the rest
                // here, at execution time, without counting that page twice.
                if (InstructionFetch(pc, size))
                    memory_fault(pc, size, MemoryPermission::Execute);
            }
            owner_->registers()[15] = pc;
            return;
        default:
            break; // Decode errors and unsupported JIT operations stay diagnostic.
        }
        if (architectural_exception_) {
            // Dynarmic advances PC before this callback. Exception state must
            // identify the faulting instruction for a debugger or guest handler.
            owner_->registers()[15] = pc;
        }
        std::ostringstream message;
        message << "ARM exception " << static_cast<unsigned>(exception)
                << " at 0x" << std::hex << pc;
        exception_ = message.str();
        jit_->HaltExecution(Dynarmic::HaltReason::UserDefined3);
    }

    void AddTicks(std::uint64_t ticks) override
    {
        consumed_ += ticks;
        ticks_remaining_ =
            ticks >= ticks_remaining_ ? 0 : ticks_remaining_ - ticks;
        if (!cooperative_execution_ || host_yield_requested_) {
            return;
        }
        maybe_check_host_yield(ticks, ticks_remaining_ == 0U);
    }
    std::uint64_t GetTicksRemaining() override
    {
        // AddTicks is called at SVC/Run boundaries, not at every block. Reuse
        // the native cycle countdown for periodic clock probes as Guest
        // execution cost changes, without a whole-Run throughput prediction.
        return cooperative_execution_ &&
                JitBackendCapabilities::cycle_budget_replenishment
            ? std::min<std::uint64_t>(ticks_remaining_,
                  std::max(host_yield_initial_tick_budget, host_yield_tick_budget_))
            : ticks_remaining_;
    }
    std::uint64_t GetTicksForCode(bool is_thumb, Dynarmic::A32::VAddr address,
        std::uint32_t instruction) override
    {
        return cpu_model_.ticks_for_instruction(is_thumb, address, instruction);
    }

    void begin(std::uint64_t ticks, bool cooperative_execution = false,
        std::chrono::nanoseconds host_slice_budget =
            default_host_cooperative_slice_budget)
    {
        // A slice boundary doesn't revoke a pin. Reads and key reuse check
        // the live generation and shared-write tracking on every access.
        ticks_remaining_ = ticks;
        consumed_ = 0;
        translated_code_ = false;
        svc_.reset();
        svc_calls_ = 0;
        fault_.reset();
        breakpoint_.reset();
        architectural_exception_.reset();
        exception_.clear();
        cooperative_execution_ = cooperative_execution && ticks != 0U;
        host_yield_requested_ = false;
        host_yield_probe_count_ = 0;
        host_yield_tick_accumulator_ = 0;
        host_yield_checks_ = 0;
        host_yield_check_interval_ = host_yield_initial_check_interval;
        host_yield_tick_budget_ = host_yield_initial_tick_budget;
        if (cooperative_execution_) {
            host_slice_started_ = jit_now();
            host_slice_budget_ = host_slice_budget;
        }
    }

    [[nodiscard]] bool can_resume_after_memory_pause(
        std::uint64_t ticks) const noexcept
    {
        return svc_calls_ == 0U && !host_yield_requested_ && consumed_ < ticks;
    }

    [[nodiscard]] std::uint64_t ticks_consumed() const noexcept { return consumed_; }

    CpuRunResult result(Dynarmic::HaltReason reason) const
    {
        return CpuRunResult { reason, consumed_, svc_, svc_calls_, fault_,
            breakpoint_, exception_, host_yield_requested_,
            host_yield_checks_, 0U, translated_code_, architectural_exception_, false, {} };
    }

    [[nodiscard]] const ArmCpuModel& cpu_model() const { return cpu_model_; }
    [[nodiscard]] Cpu* current_cpu() const { return owner_; }
    [[nodiscard]] std::uint8_t** jit_read_page_table()
    {
        return memory_.jit_read_page_table();
    }
    [[nodiscard]] std::uint8_t** jit_instruction_page_table()
    {
        return memory_.jit_instruction_page_table();
    }
    [[nodiscard]] std::uint8_t** jit_write_page_table()
    {
        return memory_.jit_write_page_table();
    }
    [[nodiscard]] const std::uint8_t* jit_private_exclusive_bitmap()
    {
        return memory_.jit_private_exclusive_bitmap();
    }
    void set_translation_profile(std::shared_ptr<JitTranslationProfile> profile,
        bool record,
        std::shared_ptr<JitNativePreimportTracker> native_preimport_tracker)
    {
        flush_translation_profile_recorder();
        translation_profile_ = std::move(profile);
        native_preimport_tracker_ = std::move(native_preimport_tracker);
        record_translation_profile_ = record;
        if (!record) {
            translation_recorder_.reset();
            translation_recorder_allocated_.store(
                false, std::memory_order_relaxed);
        }
    }

    void prepare_translation_profile_recorder()
    {
        // Reserve the recorder before entering Dynarmic so callbacks remain
        // allocation-free and unused execution slots keep no recorder.
        if (record_translation_profile_ && !translation_recorder_) {
            translation_recorder_ =
                std::make_unique<JitTranslationProfileRecorder>();
            translation_recorder_->set_work_signal(jit_work_signal_);
            translation_recorder_allocated_.store(
                true, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] bool has_translation_profile_recorder() const noexcept
    {
        return translation_recorder_allocated_.load(std::memory_order_relaxed);
    }

    void set_jit_work_signal(
        std::shared_ptr<JitWorkObservationSignal> signal) noexcept
    {
        jit_work_signal_ = std::move(signal);
        if (translation_recorder_)
            translation_recorder_->set_work_signal(jit_work_signal_);
    }

    // Drain only after Dynarmic has returned to a host safe point. The hot
    // callback records raw descriptors into fixed executor-local storage.
    // Validation and merging are deliberately kept here rather than in the
    // translation callback. Cpu::run does not drain this recorder; an explicit
    // idle refresh, image transition, or executor destruction supplies the
    // safe point and keeps mutable code out of persistent profiles without
    // charging every interactive slice.
    void flush_translation_profile_recorder() noexcept
    {
        if (!translation_recorder_)
            return;
        try {
            const auto recorded = translation_recorder_->snapshot();
            if (recorded.empty() && translation_recorder_->deduplicated() == 0U &&
                translation_recorder_->dropped_capacity() == 0U) {
                return;
            }
            std::vector<std::uint64_t> stable_locations;
            stable_locations.reserve(recorded.size());
            const auto recorded_prefix_size = translation_recorder_->prefix_size();
            std::size_t stable_prefix_size { };
            std::unordered_map<std::uint32_t, bool> stable_pages;
            stable_pages.reserve(recorded.size() / 8U);
            std::uint64_t unstable_count { };
            for (std::size_t index = 0; index < recorded.size(); ++index) {
                const auto location_descriptor = recorded[index];
                if (native_preimport_tracker_) {
                    native_preimport_tracker_->mark_demand_seen(
                        location_descriptor);
                }
                const auto code_address =
                    static_cast<std::uint32_t>(location_descriptor) &
                    ~std::uint32_t { 3 };
                const auto page_address =
                    code_address & ~(AddressSpace::page_size - 1U);
                auto page = stable_pages.find(page_address);
                if (page == stable_pages.end()) {
                    const bool stable =
                        memory_.translation_profile_stable(
                            page_address, AddressSpace::page_size) &&
                        memory_.is_read_only_executable(
                            page_address, AddressSpace::page_size);
                    page = stable_pages.emplace(page_address, stable).first;
                }
                if (page->second) {
                    stable_locations.push_back(location_descriptor);
                    if (index < recorded_prefix_size)
                        ++stable_prefix_size;
                } else {
                    ++unstable_count;
                }
            }
            if (translation_profile_) {
                translation_profile_->merge(stable_locations,
                    translation_recorder_->deduplicated(),
                    translation_recorder_->dropped_capacity() + unstable_count,
                    stable_prefix_size);
                translation_profile_->note_unstable_dropped(unstable_count);
            }
        } catch (const std::exception&) {
            // Snapshot allocation or a memory lock can fail. Drop this batch.
        }
        translation_recorder_->reset();
    }

    [[nodiscard]] bool demand_location_seen(
        std::uint64_t location_descriptor) const noexcept
    {
        return native_preimport_tracker_ &&
               native_preimport_tracker_->demand_seen(location_descriptor);
    }

    void clear_demand_locations() noexcept
    {
        if (native_preimport_tracker_) {
            native_preimport_tracker_->clear_demand_locations();
        }
    }

    void note_profile_portable_existence_hit() noexcept
    {
        if (translation_profile_) {
            translation_profile_->note_portable_existence_hit();
        }
    }
    void note_profile_portable_generated() noexcept
    {
        if (translation_profile_) {
            translation_profile_->note_profile_portable_generated();
        }
    }
    void note_profile_native_attempted() noexcept
    {
        if (translation_profile_) {
            translation_profile_->note_profile_native_attempted();
        }
    }
    void note_profile_native_executed() noexcept
    {
        if (translation_profile_) {
            translation_profile_->note_profile_native_executed();
        }
    }
    void note_profile_portable_attempted() noexcept
    {
        if (translation_profile_) {
            translation_profile_->note_profile_portable_attempted();
        }
    }
    void note_profile_portable_executed() noexcept
    {
        if (translation_profile_) {
            translation_profile_->note_profile_portable_executed();
        }
    }
    void note_native_preimport_attempted() noexcept
    {
        if (translation_profile_) {
            translation_profile_->note_native_preimport_attempted();
        }
    }
    void note_native_preimport_imported() noexcept
    {
        if (translation_profile_) {
            translation_profile_->note_native_preimport_imported();
        }
    }
    void note_native_preimport_already_present() noexcept
    {
        if (translation_profile_) {
            translation_profile_->note_native_preimport_already_present();
        }
    }
    void note_native_preimport_before_first_demand() noexcept
    {
        if (translation_profile_) {
            translation_profile_->note_native_preimport_before_first_demand();
        }
    }
    void note_profile_imported_before_first_run() noexcept
    {
        if (translation_profile_) {
            translation_profile_->note_profile_imported_before_first_run();
        }
    }
    void note_native_preimport_used(
        std::uint64_t first_use_distance = 0U) noexcept
    {
        if (translation_profile_) {
            translation_profile_->note_native_preimport_used(
                first_use_distance);
        }
    }

    void set_artifact_retention(JitArtifactRetention retention) noexcept
    {
        artifact_retention_ = retention;
    }

private:
    void maybe_check_host_yield(
        std::uint64_t ticks, bool force_clock_check) noexcept
    {
        if (!cooperative_execution_ || host_yield_requested_ ||
            (!force_clock_check && ticks_remaining_ == 0U)) {
            return;
        }
        host_yield_tick_accumulator_ = std::min(
            host_yield_max_tick_budget, host_yield_tick_accumulator_ + ticks);
        const auto probe_count = ++host_yield_probe_count_;
        if (!force_clock_check && probe_count < host_yield_check_interval_ &&
            host_yield_tick_accumulator_ < host_yield_tick_budget_ &&
            !execution::GuestCooperationScope::requested(std::memory_order_relaxed)) {
            return;
        }
        host_yield_probe_count_ = 0;
        host_yield_tick_accumulator_ = 0;
        ++host_yield_checks_;
        const auto elapsed = jit_elapsed_since(host_slice_started_);
        if (elapsed >= host_slice_budget_ || execution::GuestCooperationScope::requested()) {
            request_host_yield();
            return;
        }

        const auto remaining = host_slice_budget_ - elapsed;
        if (remaining <= host_yield_urgent_window) {
            host_yield_check_interval_ = host_yield_min_check_interval;
            host_yield_tick_budget_ = host_yield_min_tick_budget;
        } else if (remaining <= std::chrono::milliseconds { 1 }) {
            host_yield_check_interval_ =
                (host_yield_min_check_interval +
                    host_yield_initial_check_interval) /
                2U;
            host_yield_tick_budget_ = host_yield_initial_tick_budget / 2U;
        } else {
            host_yield_check_interval_ = std::min(host_yield_max_check_interval,
                host_yield_check_interval_ + host_yield_min_check_interval);
            host_yield_tick_budget_ = std::min(
                host_yield_max_tick_budget, host_yield_tick_budget_ * 2U);
        }
    }

    [[nodiscard]] std::optional<ExecutableBackingIdentity> executable_backing_identity(
        std::uint32_t address, std::size_t size,
        ExecutableBackingResidency residency = ExecutableBackingResidency::Mapped,
        bool pin_on_lookup = false) const
    {
        if (immutable_code_page_) {
            if (const auto identity =
                    immutable_code_page_->backing_identity(memory_, address, size))
                return identity;
        }
        // Demand imports validate resident dependencies before installing code.
        // Pin only already resident immutable pages; cold pages retain the
        // original code-read fault/retry boundary and checked fallback.
        if ((pin_on_lookup || residency == ExecutableBackingResidency::Resident) && size != 0 &&
            size <= AddressSpace::page_size &&
            address % AddressSpace::page_size <= AddressSpace::page_size - size) {
            auto page = memory_.pin_immutable_executable_page(address, true, memory_context_);
            if (page && page->identity && page->covers_identity(memory_, address, size)) {
                native_page_key_valid_ = false;
                immutable_code_page_ = std::move(page);
                return immutable_code_page_->identity;
            }
        }
        return memory_.executable_backing_identity(address, size, residency);
    }

    enum class ArtifactKeyUse { Lookup, NativeLookup, Capture };

    // This key belongs to the current immutable_code_page_ pin. Replacing
    // the pin or changing codegen options discards the cached prefix. A cold
    // mapped-only identity, overlay or mutable CPU model is never reused.
    [[nodiscard]] const JitArtifactKey* native_artifact_key(std::uint64_t descriptor) noexcept
    {
        const auto pc = static_cast<std::uint32_t>(descriptor);
        if (native_page_key_valid_ && immutable_code_page_ &&
            immutable_code_page_->covers_identity(memory_, pc, sizeof(std::uint32_t))) {
            native_page_key_.location_descriptor = descriptor;
            native_page_key_.guest_pc = pc;
            native_page_key_.thumb = ((descriptor >> 32U) & 1U) != 0;
        } else {
            const auto key = make_artifact_key(descriptor, ArtifactKeyUse::NativeLookup);
            if (!key)
                return nullptr;
            native_page_key_ = *key;
            native_page_prefix_ = JitArtifactKeyHash::prefix(*key);
            native_page_key_valid_ = fixed_artifact_model_ && immutable_code_page_ &&
                immutable_code_page_->identity &&
                immutable_code_page_->covers_identity(memory_, pc, sizeof(std::uint32_t));
        }
        return &native_page_key_;
    }

    [[nodiscard]] std::optional<JitArtifactKey> make_artifact_key(
        std::uint64_t location_descriptor, ArtifactKeyUse use = ArtifactKeyUse::Lookup) const noexcept
    {
        try {
            const auto pc = static_cast<std::uint32_t>(location_descriptor);
            if ((pc & (AddressSpace::page_size - 1U)) > AddressSpace::page_size - 4U) {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
                // Native lookup checks explicit coverage before handing off the template.
                if (use != ArtifactKeyUse::NativeLookup || !DescriptorEligible(location_descriptor))
#endif
                    return std::nullopt;
            }
            const bool full_primary_page = use == ArtifactKeyUse::Capture;
            const auto backing = executable_backing_identity(
                full_primary_page ? pc & ~(AddressSpace::page_size - 1U)
                                  : pc & ~std::uint32_t { 3 },
                full_primary_page ? AddressSpace::page_size : sizeof(std::uint32_t),
                ExecutableBackingResidency::Mapped, use == ArtifactKeyUse::NativeLookup);
            if (!backing)
                return std::nullopt;

            // The effective mapping (including slide) is in layout_identity.
            auto key = artifact_key_base_;
            if (!fixed_artifact_model_) {
                // Custom models may change their timing between translations.
                key.architecture = cpu_model_.architecture_version();
                key.cpu_model = jit_artifact_cpu_model(cpu_model_);
                key.guest_ticks_per_second = cpu_model_.ticks_per_second();
            }
            key.content_identity = backing->content;
            key.layout_identity = backing->layout;
            key.guest_pc = pc;
            key.thumb = ((location_descriptor >> 32U) & 1U) != 0;
            key.location_descriptor = location_descriptor;
            return key;
        } catch (...) {
            return std::nullopt;
        }
    }

    [[nodiscard]] bool publish_artifact(std::uint64_t location_descriptor,
        std::uint64_t translation_nanoseconds,
        const Dynarmic::IR::Block* optimized_block) noexcept
    {
        if (!artifact_store_)
            return false;
        try {
            const auto* translation_block = translation_block_;
            translation_block_ = nullptr;
            if (!translation_block)
                return false;
            if (constant_dependency_failed_)
                return false;

            const bool native_capture = !portable_generation_location_ &&
                !explicit_artifact_publication_ && produced_native_template_ &&
                produced_native_template_->LocationDescriptor() == location_descriptor;
            if (translation_code_page_ !=
                (static_cast<std::uint32_t>(location_descriptor) &
                    ~(AddressSpace::page_size - 1U)))
                return false;
            const bool compact_primary_page = native_capture &&
                translation_constant_dependencies_.empty();
            // A single-page identity has the same digest for the aligned PC
            // word and the full page. Query the complete dependency once here;
            // imports still revalidate the entire live resident page.
            auto key = make_artifact_key(location_descriptor, ArtifactKeyUse::Capture);
            if (!key)
                return false;
            JitArtifactData data;
            if (compact_primary_page) {
                data.implicit_native_page_dependency = true;
            } else {
                data.code_dependencies.push_back(
                    JitCodeDependency { translation_code_page_, AddressSpace::page_size,
                        key->content_identity, key->layout_identity });
            }
            data.constant_dependencies = translation_constant_dependencies_;
            if (native_capture) {
                data.native_template = std::move(produced_native_template_);
            } else if (optimized_block != nullptr) {
                const auto serialized = serialize_dynarmic_ir(*optimized_block);
                if (!serialized)
                    return false;
                if (portable_generation_location_ == location_descriptor) {
                    const auto validated = deserialize_dynarmic_ir(*serialized);
                    if (!validated ||
                        validated->Location().Value() != location_descriptor) {
                        return false;
                    }
                }
                data.normalized_ir = *serialized;
            } else {
                return false;
            }
            data.translation_nanoseconds = translation_nanoseconds;
            return artifact_store_->publish(std::move(*key), std::move(data),
                       artifact_retention_) != nullptr;
        } catch (...) {
            // Artifact persistence must never make guest execution fail.
            return false;
        }
    }

    template <typename T, typename Member>
    T read(std::uint32_t address, Member member, bool executing = true)
    {
        const auto* context = executing ? memory_context_ : nullptr;
        std::optional<TaskVmEvents::Scope> actor;
        if (!context)
            actor.emplace(executing ? memory_.task_vm_events() : nullptr);
        if (!prepare_file_access(address, sizeof(T), MemoryPermission::Read))
            return 0;
        const auto value = (memory_.*member)(address, MemoryPermission::Read, context);
        if (!value) {
            memory_fault(address, sizeof(T), MemoryPermission::Read);
            return 0;
        }
        if (!executing)
            record_constant_dependency(address, sizeof(T), *value);
        return *value;
    }

    template <typename Member, typename... Args>
    auto guest_memory(Member member, Args... args)
    {
        if (memory_context_)
            return (memory_.*member)(args..., memory_context_);
        const TaskVmEvents::Scope actor { memory_.task_vm_events() };
        return (memory_.*member)(args..., nullptr);
    }

    template <typename T, typename Member>
    void write(std::uint32_t address, T value, Member member)
    {
        if (jit_)
            jit_->ClearFastExclusiveState();
        if (!prepare_file_access(address, sizeof(T), MemoryPermission::Write))
            return;
        if (!guest_memory(member, address, value)) {
            memory_fault(address, sizeof(T), MemoryPermission::Write);
        } else {
            notify_memory_write(address, sizeof(T), value);
        }
    }

    template <typename T, typename Member>
    T swap(std::uint32_t address, T value, Member member)
    {
        if (jit_)
            jit_->ClearFastExclusiveState();
        if (!prepare_file_access(address, sizeof(T),
                MemoryPermission::Read | MemoryPermission::Write))
            return 0;
        const auto previous = guest_memory(member, address, value);
        if (!previous) {
            memory_fault(address, sizeof(T),
                MemoryPermission::Read | MemoryPermission::Write);
            return 0;
        }
        notify_memory_write(address, sizeof(T), value);
        return *previous;
    }

    template <typename T, typename Member>
    bool write_exclusive(
        std::uint32_t address, T value, T expected, Member member)
    {
        if (!prepare_file_access(address, sizeof(T), MemoryPermission::Write))
            return false;
        const auto written = guest_memory(member, address, expected, value);
        if (written)
            notify_memory_write(address, sizeof(T), value);
        return written;
    }

    void notify_memory_write(
        std::uint32_t address, std::size_t size, std::uint64_t value)
    {
        if (!owner_->memory_write_watch_address_ ||
            !owner_->memory_write_handler_) {
            return;
        }
        const auto write_begin = static_cast<std::uint64_t>(address);
        const auto write_end = write_begin + size;
        const auto watched =
            static_cast<std::uint64_t>(*owner_->memory_write_watch_address_);
        if (watched >= write_begin && watched < write_end) {
            owner_->memory_write_handler_(*owner_, address, size, value);
        }
    }

    bool prepare_file_access(std::uint32_t address, std::size_t size,
        MemoryPermission access)
    {
        // The execution scope has already sampled the fault policy. Outside
        // a run, preparation must still consult the current thread's scope.
        if (memory_context_ && !memory_context_->file_faults_enabled())
            return true;
        if (memory_.prepare_file_access(address, size, access, memory_context_))
            return true;
        // Dynarmic's checked-memory abort preserves the faulting PC and
        // suppresses retirement of the failed access. No C++ unwind crosses JIT.
        jit_->HaltExecution(Dynarmic::HaltReason::MemoryAbort);
        return false;
    }

    void memory_fault(
        std::uint32_t address, std::size_t size, MemoryPermission access)
    {
        performance_counters().record_page_fault();
        fault_ = MemoryFault { address, size, access,
            "unmapped address or protection failure" };
        if (jit_ != nullptr) {
            jit_->HaltExecution(Dynarmic::HaltReason::MemoryAbort);
        }
    }

    void request_host_yield() noexcept
    {
        host_yield_requested_ = true;
        ticks_remaining_ = 0;
        if (jit_ != nullptr) {
            // UserDefined2 is the existing scheduler AST boundary. It keeps
            // the current XNU quantum and therefore does not model a guest
            // yield or alter any kernel-visible ABI state.
            jit_->HaltExecution(Dynarmic::HaltReason::UserDefined2);
        }
    }

    JitCompilationMode compilation_mode_ { JitCompilationMode::Optimized };
    JitArtifactKey artifact_key_base_;
    JitArtifactKey native_page_key_;
    std::size_t native_page_prefix_ {};
    mutable bool native_page_key_valid_ {};
    bool fixed_artifact_model_ {};
    AddressSpace& memory_;
    ExecutionContext* const execution_context_;
    const AddressSpace::ExecutionMemoryContext* memory_context_ { };
    mutable std::optional<AddressSpace::ImmutableExecutablePage> immutable_code_page_;
    const ArmCpuModel& cpu_model_;
    Cpu* owner_ { };
    std::uint32_t process_id_ { };
    Dynarmic::A32::Jit* jit_ { };
    std::uint64_t ticks_remaining_ { };
    std::uint64_t consumed_ { };
    std::optional<std::uint32_t> svc_;
    std::uint32_t fast_syscalls_ {};
    std::uint64_t svc_calls_ { };
    std::optional<MemoryFault> fault_;
    std::optional<std::uint32_t> breakpoint_;
    std::optional<CpuException> architectural_exception_;
    std::string exception_;
    std::shared_ptr<JitTranslationProfile> translation_profile_;
    std::shared_ptr<JitArtifactStore> artifact_store_;
    JitArtifactRetention artifact_retention_ { JitArtifactRetention::Normal };
    bool explicit_artifact_publication_ { };
    std::shared_ptr<const Dynarmic::A32::NativeCodeTemplate> produced_native_template_;
    JitArtifactLookup native_template_lookup_;
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
    std::uint64_t native_template_vm_generation_{};
#endif
    // Only this executor consumes the synchronous lookup/completion pair.
    // An alias with no owning control block keeps the public receipt API
    // without a heap allocation or shared reference traffic on each hit.
    JitArtifactLookupToken native_receipt_storage_;
    const std::shared_ptr<JitArtifactLookupToken> native_template_lookup_receipt_ {
        std::shared_ptr<void> {}, &native_receipt_storage_ };
    std::chrono::steady_clock::time_point native_template_import_started_;
    std::optional<std::uint64_t> portable_generation_location_;
    bool portable_generation_published_ { };
    Dynarmic::IR::Block* translation_block_ { };
    std::uint32_t translation_code_page_ { };
#if defined(__x86_64__) || defined(_M_X64)
    std::uint64_t translation_vm_generation_ { };
#endif
    std::vector<JitConstantDependency> translation_constant_dependencies_;
    bool constant_dependency_failed_ { };
    std::optional<Dynarmic::IR::Block> demand_artifact_;
    JitArtifactLookup demand_artifact_lookup_;
    JitArtifactKey demand_artifact_key_ { };
    std::uint64_t demand_artifact_location_ { };
    std::uint64_t demand_artifact_slab_generation_ { };
    DemandArtifactState demand_artifact_state_ { DemandArtifactState::Empty };
    bool cooperative_execution_ { };
    bool host_yield_requested_ { };
    std::uint32_t host_yield_probe_count_ { };
    std::uint32_t host_yield_check_interval_ { };
    std::uint64_t host_yield_tick_accumulator_ { };
    std::uint64_t host_yield_tick_budget_ { };
    std::uint64_t host_yield_checks_ { };
    bool translated_code_ { };
    std::uint64_t host_slice_started_ { };
    std::chrono::nanoseconds host_slice_budget_ { };
    bool record_translation_profile_ { };
    std::atomic<bool> translation_recorder_allocated_ { };
    std::unique_ptr<JitTranslationProfileRecorder> translation_recorder_;
    std::shared_ptr<JitWorkObservationSignal> jit_work_signal_;
    std::shared_ptr<JitNativePreimportTracker> native_preimport_tracker_;
};

// The iPhone ARM user ABI uses CP15 thread-pointer registers in addition to
// the older cthread_self fast trap. Dynarmic deliberately leaves CP15 to its
// client, so model only the architecturally visible user-thread and barrier
// subset here. Memory is coherent in AddressSpace; cache/barrier operations
// therefore need no host-side work, but must remain legal instructions.
class ArmSystemControlCoprocessor final : public Dynarmic::A32::Coprocessor {
public:
    using CoprocReg = Dynarmic::A32::CoprocReg;
    using Callback = Dynarmic::A32::Coprocessor::Callback;
    using CallbackOrAccessOneWord =
        Dynarmic::A32::Coprocessor::CallbackOrAccessOneWord;
    using CallbackOrAccessTwoWords =
        Dynarmic::A32::Coprocessor::CallbackOrAccessTwoWords;

    explicit ArmSystemControlCoprocessor(JitCallbacks& callbacks)
        : callbacks_ { callbacks }
    {
    }

    std::optional<Callback> CompileInternalOperation(
        bool, unsigned, CoprocReg, CoprocReg, CoprocReg, unsigned) override
    {
        return std::nullopt;
    }

    CallbackOrAccessOneWord CompileSendOneWord(bool two, unsigned opc1,
        CoprocReg CRn, CoprocReg CRm, unsigned opc2) override
    {
        if (two || opc1 != 0) {
            return std::monostate { };
        }

        // The guest ARM cache maintenance instructions are no-ops for the
        // coherent host-backed memory model.  Keeping them as callbacks also
        // avoids Dynarmic compiling an illegal-instruction assertion.
        if (CRn == CoprocReg::C7 || CRn == CoprocReg::C8) {
            return Callback { &noop, nullptr };
        }

        // TPIDRURW/TPIDRPRW are the writable per-thread pointers used by the
        // Darwin ARM pthread ABI.  The simulator keeps one logical pointer,
        // shared with the legacy cthread_self fast trap, so old and new
        // firmware observe the same thread context.
        if (CRn == CoprocReg::C13 && CRm == CoprocReg::C0 &&
            (opc2 == 2 || opc2 == 7)) {
            return Callback { &write_thread_pointer, &callbacks_ };
        }

        return std::monostate { };
    }

    CallbackOrAccessTwoWords CompileSendTwoWords(
        bool, unsigned, CoprocReg) override
    {
        return std::monostate { };
    }

    CallbackOrAccessOneWord CompileGetOneWord(bool two, unsigned opc1,
        CoprocReg CRn, CoprocReg CRm, unsigned opc2) override
    {
        if (!two && opc1 == 0 && CRn == CoprocReg::C13 &&
            CRm == CoprocReg::C0 && (opc2 == 2 || opc2 == 3 || opc2 == 7)) {
            return ThreadPointer { };
        }
        return std::monostate { };
    }

    CallbackOrAccessTwoWords CompileGetTwoWords(
        bool, unsigned, CoprocReg) override
    {
        return std::monostate { };
    }

    std::optional<Callback> CompileLoadWords(
        bool, bool, CoprocReg, std::optional<std::uint8_t>) override
    {
        return std::nullopt;
    }

    std::optional<Callback> CompileStoreWords(
        bool, bool, CoprocReg, std::optional<std::uint8_t>) override
    {
        return std::nullopt;
    }

private:
    static std::uint64_t noop(void*, std::uint32_t, std::uint32_t) { return 0; }

    static std::uint64_t write_thread_pointer(
        void* user_arg, std::uint32_t value, std::uint32_t)
    {
        const auto& callbacks = *reinterpret_cast<JitCallbacks*>(user_arg);
        if (auto* cpu = callbacks.current_cpu(); cpu != nullptr) {
            cpu->set_cthread_self(value);
        }
        return 0;
    }

    JitCallbacks& callbacks_;
};

class JitExecutor {
public:
    enum class PrecompileDisposition : std::uint8_t {
        NativeCompiled,
        PortableGenerated,
        PortableArtifactHit,
        ArtifactImported,
        ArtifactProbeHit,
        SharedSlabHit,
        Deferred,
        Unstable,
        CacheFull,
        Failed,
    };

    JitExecutor(std::size_t processor_id, std::size_t execution_slot,
        AddressSpace& memory, Dynarmic::ExclusiveMonitor& monitor,
        const ArmCpuModel& cpu_model,
        std::shared_ptr<JitArtifactStore> artifact_store,
        std::shared_ptr<ExecutionContext> execution_context,
        std::shared_ptr<JitNativePreimportTracker> native_preimport_tracker,
        JitCompilationMode compilation_mode = JitCompilationMode::Optimized)
        : processor_id_ { processor_id }
        , execution_slot_ { execution_slot }
        , memory_ { memory }
        , monitor_ { monitor }
        , callbacks_ { std::make_unique<JitCallbacks>(memory, cpu_model,
              execution_context.get(), std::move(artifact_store), native_preimport_tracker) }
        , cp15_ { std::make_unique<ArmSystemControlCoprocessor>(*callbacks_) }
        , execution_context_ { std::move(execution_context) }
        , native_preimport_tracker_ { std::move(native_preimport_tracker) }
    {
        if (!execution_context_) {
            throw std::invalid_argument {
                "JIT executor requires execution state"
            };
        }
        callbacks_->set_compilation_mode(compilation_mode);
        runtime_link_cell_ = execution_context_->create_link_cell();
        execution_context_->link(runtime_link_cell_,
            static_cast<std::uint64_t>(
                reinterpret_cast<std::uintptr_t>(callbacks_.get())));
        runtime_link_cell_address_ =
            execution_context_->link_cell_address(runtime_link_cell_);
        lookup_link_cell_ = execution_context_->create_link_cell();
        execution_context_->link(lookup_link_cell_, 0);
        lookup_link_cell_address_ =
            execution_context_->link_cell_address(lookup_link_cell_);
        runtime_config_link_cell_ = execution_context_->create_link_cell();
        execution_context_->link(runtime_config_link_cell_, 0);
        runtime_config_link_cell_address_ =
            execution_context_->link_cell_address(runtime_config_link_cell_);
        fast_dispatch_table_link_cell_ = execution_context_->create_link_cell();
        execution_context_->link(fast_dispatch_table_link_cell_, 0);
        fast_dispatch_table_link_cell_address_ =
            execution_context_->link_cell_address(
                fast_dispatch_table_link_cell_);
        page_table_link_cell_ = execution_context_->create_link_cell();
        execution_context_->link(page_table_link_cell_, 0);
        page_table_link_cell_address_ =
            execution_context_->link_cell_address(page_table_link_cell_);
        read_page_table_link_cell_ = execution_context_->create_link_cell();
        execution_context_->link(read_page_table_link_cell_, 0);
        read_page_table_link_cell_address_ =
            execution_context_->link_cell_address(read_page_table_link_cell_);
        exclusive_monitor_lock_link_cell_ =
            execution_context_->create_link_cell();
        execution_context_->link(exclusive_monitor_lock_link_cell_,
            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
                Dynarmic::GetExclusiveMonitorLockPointer(&monitor_))));
        exclusive_monitor_lock_link_cell_address_ =
            execution_context_->link_cell_address(
                exclusive_monitor_lock_link_cell_);
        exclusive_monitor_addresses_link_cell_ =
            execution_context_->create_link_cell();
        execution_context_->link(exclusive_monitor_addresses_link_cell_,
            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
                Dynarmic::GetExclusiveMonitorAddressPointer(&monitor_, 0))));
        exclusive_monitor_addresses_link_cell_address_ =
            execution_context_->link_cell_address(
                exclusive_monitor_addresses_link_cell_);
        exclusive_monitor_values_link_cell_ =
            execution_context_->create_link_cell();
        execution_context_->link(exclusive_monitor_values_link_cell_,
            static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(
                Dynarmic::GetExclusiveMonitorValuePointer(&monitor_, 0))));
        exclusive_monitor_values_link_cell_address_ =
            execution_context_->link_cell_address(
                exclusive_monitor_values_link_cell_);
        fast_exclusive_bitmap_link_cell_ =
            execution_context_->create_link_cell();
        execution_context_->link(fast_exclusive_bitmap_link_cell_, 0);
        fast_exclusive_bitmap_link_cell_address_ =
            execution_context_->link_cell_address(
                fast_exclusive_bitmap_link_cell_);
    }

    ~JitExecutor()
    {
        // Deregister the executor from the shared slab before invalidating
        // link cells that retired native code could otherwise still read.
        callbacks_->flush_translation_profile_recorder();
        const bool had_jit = static_cast<bool>(jit_);
        jit_.reset();
        execution_context_->unlink(runtime_link_cell_);
        execution_context_->unlink(lookup_link_cell_);
        execution_context_->unlink(runtime_config_link_cell_);
        execution_context_->unlink(fast_dispatch_table_link_cell_);
        execution_context_->unlink(page_table_link_cell_);
        execution_context_->unlink(read_page_table_link_cell_);
        execution_context_->unlink(exclusive_monitor_lock_link_cell_);
        execution_context_->unlink(exclusive_monitor_addresses_link_cell_);
        execution_context_->unlink(exclusive_monitor_values_link_cell_);
        execution_context_->unlink(fast_exclusive_bitmap_link_cell_);
        performance_counters().record_jit_executor_memory_usage(
            execution_context_->context_id(), process_id_,
            static_cast<std::uint32_t>(execution_slot_), 0);
        if (had_jit) {
            performance_counters().record_jit_destroyed();
        }
    }

    CpuRunResult run(Cpu& cpu, std::uint64_t ticks, bool single_step,
        bool cooperative_execution,
        std::chrono::nanoseconds host_slice_budget =
            default_host_cooperative_slice_budget)
    {
        CpuRunPhaseDiagnostics diagnostics { process_id_,
            static_cast<std::uint32_t>(cpu.processor_id()),
            static_cast<std::uint32_t>(execution_slot_),
            single_step ? 1U : ticks };
        const std::unique_lock lock { execution_mutex_ };
        host_checkpoint_requested_ = false;
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
        callbacks_->single_stepping = single_step;
        // dyld can install its first shared region long after this executor
        // was prepared. Rebind once at a stopped boundary, keeping the
        // process slab and all of its translations alive.
        if (jit_ && !immutable_bound_ && !immutable_binding_rejected_ &&
            execution_context_->immutable_code_cache &&
            callbacks_->ObserveState().enabled)
            release_code_cache_locked();
#endif
        diagnostics.checkpoint(PerfLatencyKind::CpuRunLockWait);
        memory_.synchronize_shared_write_tracking();
        diagnostics.checkpoint(PerfLatencyKind::CpuRunSharedWriteSync);
        ensure_jit();
        if (!demand_artifact_enabled_ &&
            callbacks_->demand_artifact_catalog_nonempty()) {
            demand_artifact_enabled_ = true;
        }
        diagnostics.checkpoint(PerfLatencyKind::CpuRunEnsureJit);
        service_pending_local_clear();
        service_pending_shared_invalidation();
        observe_shared_invalidation_epoch();
        diagnostics.checkpoint(PerfLatencyKind::CpuRunInvalidation);
        const bool allow_fast_exclusive =
            !single_step && ticks >= 64U && !cpu.memory_write_watch_address_;
        load_state(cpu, allow_fast_exclusive);
        diagnostics.record_entry(cpu);
        diagnostics.checkpoint(PerfLatencyKind::CpuRunLoadState);
        const auto effective_host_slice_budget =
            std::max(host_slice_budget, std::chrono::nanoseconds::zero());
        // Native replenishment bounds wall time directly. Keep the throughput
        // prediction only for backends that must return from each whole Run.
        auto native_ticks = !JitBackendCapabilities::cycle_budget_replenishment &&
                cooperative_execution && !single_step &&
                effective_host_slice_budget > std::chrono::nanoseconds::zero()
            ? std::min<std::uint64_t>(ticks,
                  host_execution_budget_.next(effective_host_slice_budget))
            : (single_step ? 1U : ticks);
        callbacks_->begin(native_ticks,
            cooperative_execution && !single_step, effective_host_slice_budget);
        diagnostics.checkpoint(PerfLatencyKind::CpuRunCallbacksBegin);
        try {
            const auto entry_location =
                single_step ? 0U : current_location_descriptor();
            bool portable_demand_provider_enabled { };
            if (!single_step && demand_artifact_enabled_ &&
                !jit_demand_disabled() && !jit_portable_handoff_disabled() &&
                !jit_sync_preload_disabled()) {
                portable_demand_provider_enabled =
                    preload_current_artifact(entry_location);
                set_portable_demand_provider(portable_demand_provider_enabled);
            }
            diagnostics.checkpoint(PerfLatencyKind::CpuRunArtifactPreload);
            std::optional<AddressSpace::ParallelAccess> parallel_access;
            if (JitBackendCapabilities::parallel_memory_leases &&
                cpu.parallel_memory_allowed_ && cooperative_execution &&
                GuestExecutionCoordinator::in_execution_channel() &&
                !single_step && !cpu.memory_write_watch_address_) {
                parallel_access.emplace(
                    memory_, execution_slot_, cpu.processor_id());
                bind_memory_tables(false);
                jit_->PrepareRun();
            }
            memory_yield_requested_.store(false, std::memory_order_relaxed);
            if (parallel_access)
                parallel_access->activate([](void* context) noexcept {
                    auto& executor = *static_cast<JitExecutor*>(context);
                    executor.memory_yield_requested_.store(
                        true, std::memory_order_relaxed);
                    executor.jit_->HaltExecution(Dynarmic::HaltReason::UserDefined2);
                }, this);
            memory_execution_scope_active_ = parallel_access.has_value();
            const auto jit_started = jit_now();
            Dynarmic::HaltReason reason { };
            bool memory_pause_seen { };
            for (JitCallbacks::MemoryScope memory_scope { *callbacks_ };;) {
                memory_yield_requested_.store(false, std::memory_order_relaxed);
                reason = single_step ? jit_->Step() : jit_->Run();
                service_pending_local_clear();
                if (host_checkpoint_requested_ ||
                    !memory_yield_requested_.load(std::memory_order_relaxed) ||
                    reason != Dynarmic::HaltReason::UserDefined2 ||
                    !callbacks_->can_resume_after_memory_pause(native_ticks) ||
                    guest_preemption_requested_ ||
                    cpu.requested_halt_reason_ != Dynarmic::HaltReason { } ||
                    execution_context_->cache_invalidation_epoch() !=
                        observed_invalidation_epoch_ ||
                    jit_elapsed_since(jit_started) >= effective_host_slice_budget)
                    break;
                // The native boundary has released the lease. Resume the
                // saved PC after pending writers publish their changes, within
                // the same Guest slice. No instruction or syscall is replayed.
                // Ending the worker batch here would strand a producer whose
                // consumer still needs to finish this slice.
                memory_pause_seen = true;
            }
            parallel_access.reset();
            memory_execution_scope_active_ = false;
            const auto jit_elapsed = jit_elapsed_since(jit_started);
            if (portable_demand_provider_enabled)
                set_portable_demand_provider(false);
            diagnostics.checkpoint(PerfLatencyKind::CpuRunExecute);
            record_dispatch_counters();
            auto result = callbacks_->result(reason);
            result.backend_switch = Dynarmic::Has(reason, Dynarmic::HaltReason::CodeCacheMiss);
            if (result.backend_switch)
                result.reason = static_cast<Dynarmic::HaltReason>(
                    static_cast<std::uint32_t>(result.reason) &
                    ~static_cast<std::uint32_t>(Dynarmic::HaltReason::CodeCacheMiss));
            result.host_execution_ns = static_cast<std::uint64_t>(
                std::max<std::int64_t>(0, jit_elapsed.count()));
            result.host_yielded = result.host_yielded ||
                (host_checkpoint_requested_ && !guest_preemption_requested_) ||
                memory_yield_requested_.load(std::memory_order_relaxed);
            const bool native_budget_exhausted =
                native_ticks != 0U && native_ticks < ticks &&
                result.ticks_consumed >= native_ticks;
            if (native_budget_exhausted) {
                ++result.host_yield_checks;
                result.host_yielded = true;
            }
            if (!JitBackendCapabilities::cycle_budget_replenishment &&
                cooperative_execution && !single_step && native_ticks != 0U &&
                result.ticks_consumed >= native_ticks && result.svc_calls == 0U &&
                !memory_pause_seen &&
                !memory_yield_requested_.load(std::memory_order_relaxed)) {
                // An overrun detected by AddTicks is precisely a sample that
                // must tighten the next budget; do not discard it as a yield.
                host_execution_budget_.observe(result.ticks_consumed, jit_elapsed);
            }
            if (entry_location != 0U && result.ticks_consumed != 0U) {
                mark_native_preimport_used(entry_location);
                callbacks_->finish_demand_artifact(entry_location);
            }
            if (guest_preemption_requested_) {
                performance_counters().record_scheduler_preemption_return();
                if (guest_preemption_requested_at_) {
                    const auto elapsed =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() -
                            *guest_preemption_requested_at_)
                            .count();
                    performance_counters().record_latency(
                        PerfLatencyKind::SchedulerPreemptionRequestToReturn,
                        static_cast<std::uint64_t>(
                            std::max<std::int64_t>(0, elapsed)));
                }
                guest_preemption_requested_ = false;
                guest_preemption_requested_at_.reset();
            }
            diagnostics.record_result(result.ticks_consumed,
                result.host_yield_checks, result.host_yielded, result.svc_calls,
                result.svc, result.reason);
            performance_counters().record_jit_host_yield(
                result.host_yield_checks, result.host_yielded);
            if (cooperative_execution && !single_step) {
                performance_counters().record_jit_host_slice_budget(
                    static_cast<std::uint64_t>(
                        effective_host_slice_budget.count()));
            }
            diagnostics.checkpoint(PerfLatencyKind::CpuRunResult);
            save_state(cpu);
            diagnostics.record_exit(cpu);
            diagnostics.checkpoint(PerfLatencyKind::CpuRunSaveState);
            record_code_cache_usage();
            performance_counters().record_cpu_execution(result.ticks_consumed);
            // Profile validation and merging never run in an executing Guest
            // slice. The fixed recorder spans a complete profile and is
            // drained only by an explicit quiet/image-transition safe point.
            diagnostics.checkpoint(PerfLatencyKind::CpuRunCacheAccounting);
            return result;
        } catch (...) {
            memory_execution_scope_active_ = false;
            set_portable_demand_provider(false);
            guest_preemption_requested_ = false;
            guest_preemption_requested_at_.reset();
            record_dispatch_counters();
            save_state(cpu);
            diagnostics.record_exit(cpu);
            record_code_cache_usage();
            throw;
        }
    }

    void set_tiered_execution(bool enabled) { callbacks_->tiered_execution = enabled; }
    void set_native_code_versions(bool baseline,
        decltype(JitCallbacks::deferred_emission) emission = {})
    {
        native_code_versions_ = true;
        callbacks_->set_compilation_mode(baseline
            ? JitCompilationMode::Baseline : JitCompilationMode::Optimized);
        callbacks_->deferred_emission = std::move(emission);
    }
    bool emit_prepared_block(Dynarmic::IR::Block block,
        std::uint64_t generation, std::uint64_t revision, JitCompilationMode mode)
    {
        const std::lock_guard lock{execution_mutex_};
        ensure_jit();
        return jit_->EmitPreparedBlock(std::move(block), generation, revision,
                   mode == JitCompilationMode::Baseline) ==
            Dynarmic::A32::Jit::PortableIREmitOutcome::NativeEmitted;
    }
    bool can_interpret(const CpuThreadState& state) const
    {
        return callbacks_->DeferCodeTranslation(state.registers[15]);
    }
    bool immutable_ready(std::uint64_t descriptor)
    {
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
        const auto& cache = execution_context_->immutable_code_cache;
        if (jit_ ? !immutable_bound_ : immutable_binding_rejected_)
            return false;
        if (cache && callbacks_->DescriptorEligible(descriptor) && cache->contains_block(descriptor))
            return callbacks_->ValidateSharedEntry(descriptor);
#else
        static_cast<void>(descriptor);
#endif
        return false;
    }

    bool native_ready(const CpuThreadState& state)
    {
        const std::lock_guard lock{execution_mutex_};
        const Dynarmic::A32::LocationDescriptor location{state.registers[15],
            Dynarmic::A32::PSR{state.cpsr}, Dynarmic::A32::FPSCR{state.fpscr}};
        const auto descriptor =
            static_cast<Dynarmic::IR::LocationDescriptor>(location).Value();
        if (immutable_ready(descriptor))
            return true;
        if (jit_)
            return jit_->LookupCodeCache(descriptor).present;
        if constexpr (JitBackendCapabilities::shared_native_cache) {
            // The compilation lane may have published code before this
            // execution slot entered the JIT. A pending invalidation is a miss.
            const auto* slab = execution_context_->native_code_slab();
            Dynarmic::A32::NativeCodeSlab::BlockDescriptor block;
            return slab->find_block(
                descriptor, slab->generation_snapshot(), block);
        }
        return false;
    }

    [[nodiscard]] std::uint64_t code_cache_used()
    {
        const std::lock_guard lock { execution_mutex_ };
        return jit_ ? jit_->CodeCacheUsed() : 0U;
    }

    void release_code_cache()
    {
        const std::lock_guard lock { execution_mutex_ };
        release_code_cache_locked();
    }

    void release_code_cache_locked()
    {
        if (!jit_)
            return;
        clear_exclusive_state();
        callbacks_->attach(nullptr, nullptr);
        jit_.reset();
        execution_context_->unlink(lookup_link_cell_);
        execution_context_->unlink(runtime_config_link_cell_);
        execution_context_->unlink(fast_dispatch_table_link_cell_);
        clear_artifact_probes();
        portable_demand_provider_installed_ = false;
        observed_slab_generation_ = 0U;
        recorded_shared_memory_ = false;
        recorded_executor_local_bytes_ = 0U;
        performance_counters().record_jit_executor_memory_usage(
            execution_context_->context_id(), process_id_,
            static_cast<std::uint32_t>(execution_slot_), 0U);
        performance_counters().record_jit_destroyed();
    }

    void clear_halt()
    {
        // Clearing Dynarmic's AST must also retire the matching request
        // bookkeeping. Otherwise a wake that is consumed while servicing a
        // Mach event can leave the next run looking like a continuation of
        // the old preemption request.
        guest_preemption_requested_ = false;
        guest_preemption_requested_at_.reset();
        if (jit_) {
            // IPC completion can resume the guest inside an SVC callback.
            // Keep an outstanding cache invalidation armed: the slab cannot
            // retire code until this native execution reaches its boundary.
            jit_->ClearHalt(guest_halt_reasons());
        }
    }

    void request_local_cache_clear()
    {
        observed_clear_epoch_ = execution_context_->cache_clear_epoch();
        if (jit_)
            jit_->ClearCache();
    }

    void service_pending_local_clear()
    {
        // The full-clear epoch is a pending flag for each local cache,
        // including peers that were idle when the syscall changed code.
        if constexpr (!JitBackendCapabilities::shared_native_cache) {
            if (observed_clear_epoch_ != execution_context_->cache_clear_epoch())
                request_local_cache_clear();
        }
    }

    void request_local_cache_range(std::uint32_t address, std::size_t length)
    {
        if (jit_)
            jit_->InvalidateCacheRange(address, length);
    }

    void halt(Dynarmic::HaltReason reason)
    {
        if (jit_) {
            jit_->HaltExecution(reason);
        }
    }

    void request_guest_preemption()
    {
        if (!guest_preemption_requested_) {
            guest_preemption_requested_ = true;
            if (performance_counters().cpu_source_diagnostics_enabled()) {
                guest_preemption_requested_at_ =
                    std::chrono::steady_clock::now();
            }
        }
        halt(Dynarmic::HaltReason::UserDefined2);
    }

    void request_host_checkpoint() noexcept
    {
        host_checkpoint_requested_ = true;
        halt(Dynarmic::HaltReason::UserDefined2);
    }

    [[nodiscard]] bool guest_preemption_requested() const noexcept
    {
        return guest_preemption_requested_;
    }

    [[nodiscard]] std::uint64_t ticks_consumed() const noexcept
    {
        return callbacks_->ticks_consumed();
    }

    void raise_memory_fault(
        std::uint32_t address, std::size_t size, MemoryPermission access)
    {
        if (jit_ != nullptr) {
            callbacks_->raise_memory_fault(address, size, access);
        }
    }

    void clear_exclusive_state()
    {
        if (jit_)
            jit_->ClearExclusiveState();
        monitor_.ClearProcessor(processor_id_);
    }

    void set_translation_profile(std::shared_ptr<JitTranslationProfile> profile,
        bool record,
        std::shared_ptr<JitNativePreimportTracker> native_preimport_tracker)
    {
        const std::lock_guard execution_lock { execution_mutex_ };
        native_prediction_baseline_bytes_.reset();
        native_preimport_tracker_ = std::move(native_preimport_tracker);
        callbacks_->set_translation_profile(
            std::move(profile), record, native_preimport_tracker_);
    }

    void set_jit_work_signal(std::shared_ptr<JitWorkObservationSignal> signal)
    {
        const std::lock_guard execution_lock { execution_mutex_ };
        callbacks_->set_jit_work_signal(std::move(signal));
    }

    void set_artifact_retention(JitArtifactRetention retention)
    {
        const std::lock_guard execution_lock { execution_mutex_ };
        callbacks_->set_artifact_retention(retention);
    }

    void flush_translation_profile()
    {
        const std::lock_guard execution_lock { execution_mutex_ };
        callbacks_->flush_translation_profile_recorder();
    }

    [[nodiscard]] bool has_translation_profile_recorder() const noexcept
    {
        return callbacks_->has_translation_profile_recorder();
    }

    PrecompileDisposition precompile_descriptor(std::uint64_t descriptor,
        JitPrecompileTarget target, bool profile_derived, bool execution_demand = false,
        bool optimize = false)
    {
        if constexpr (!JitBackendCapabilities::precompile)
            return PrecompileDisposition::Failed;
        // A preparation lane's local native code cannot serve another
        // execution slot. Such backends prepare reusable IR only.
        if constexpr (!JitBackendCapabilities::shared_native_cache) {
            if (target == JitPrecompileTarget::NativeCode)
                return PrecompileDisposition::Failed;
        }
        const std::lock_guard execution_lock { execution_mutex_ };
        memory_.synchronize_shared_write_tracking();
        service_pending_shared_invalidation();
        observe_shared_cache_state();
        if (target == JitPrecompileTarget::NativeCode && immutable_ready(descriptor))
            return PrecompileDisposition::SharedSlabHit;
        if (target == JitPrecompileTarget::NativeCode && !execution_demand && !optimize) {
            const auto policy =
                JitWorkPolicy::native_prediction_policy(code_cache_size_);
            const auto demand_floor =
                JitCodeCacheGovernor::minimum_demand_working_set_bytes;
            const auto speculative_capacity =
                code_cache_size_ > demand_floor
                    ? std::min(policy.maximum_code_bytes,
                          code_cache_size_ - demand_floor)
                    : std::size_t { 0U };
            const auto used =
                execution_context_->native_code_slab()->code_cache_used();
            if (!native_prediction_baseline_bytes_ ||
                used < *native_prediction_baseline_bytes_) {
                native_prediction_baseline_bytes_ = used;
            }
            if (speculative_capacity == 0U ||
                used - *native_prediction_baseline_bytes_ >=
                    speculative_capacity ||
                used >= code_cache_size_ ||
                code_cache_size_ - used < host_code_page_size) {
                return PrecompileDisposition::CacheFull;
            }
        }
        const auto pc = static_cast<std::uint32_t>(descriptor);
        const auto code_address = pc & ~std::uint32_t { 3 };
        if (!memory_.accessible(code_address, sizeof(std::uint32_t),
                MemoryPermission::Execute)) {
            return PrecompileDisposition::Deferred;
        }
        if (!memory_.translation_profile_stable(
                code_address, sizeof(std::uint32_t)) ||
            ((execution_demand || optimize) && memory_.accessible(code_address, 4, MemoryPermission::Write))) {
            callbacks_->discard_translation_location(descriptor);
            return PrecompileDisposition::Unstable;
        }
        if (target == JitPrecompileTarget::NativeCode) {
            // The process may already have compiled this prediction on demand.
            // Reuse its validated native block before preparing optional IR;
            // a pending invalidation or changed generation remains a miss.
            auto* const slab = execution_context_->native_code_slab();
            Dynarmic::A32::NativeCodeSlab::BlockDescriptor block;
            if (slab->find_block(
                    descriptor, slab->generation_snapshot(), block) &&
                (!optimize || !block.baseline)) {
                return PrecompileDisposition::SharedSlabHit;
            }
        }
        if (optimize) {
            ensure_jit();
            if (jit_->CodeCacheUsed() >= code_cache_size_ - code_cache_size_ / 8U)
                return PrecompileDisposition::CacheFull;
            const auto started = std::chrono::steady_clock::now();
            callbacks_->begin(0);
            const bool emitted = jit_->OptimizeBlock(descriptor);
            performance_counters().record_jit_block_compile(
                static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - started).count()));
            return emitted ? PrecompileDisposition::NativeCompiled
                           : PrecompileDisposition::SharedSlabHit;
        }
        const auto key = callbacks_->artifact_key(descriptor);
        const auto probe =
            key ? artifact_probes_.find(descriptor) : artifact_probes_.end();
        if (target == JitPrecompileTarget::NativeCode && key &&
            probe != artifact_probes_.end() && probe->second.matches(*key)) {
            return PrecompileDisposition::ArtifactProbeHit;
        }
        if (target == JitPrecompileTarget::PortableIr) {
            if (callbacks_->artifact_available(descriptor)) {
                if (profile_derived) {
                    callbacks_->note_profile_portable_existence_hit();
                }
                return PrecompileDisposition::PortableArtifactHit;
            }
            ensure_jit();
            callbacks_->begin(0);
            const auto available =
                callbacks_->generate_portable_artifact(*jit_, descriptor);
            record_code_cache_usage();
            if (profile_derived && available) {
                callbacks_->note_profile_portable_generated();
            }
            return available ? PrecompileDisposition::PortableGenerated
                             : PrecompileDisposition::Failed;
        }
        ensure_jit();
        const bool before_first_demand =
            !callbacks_->demand_location_seen(descriptor);
        if (profile_derived) {
            callbacks_->note_native_preimport_attempted();
        }
        const auto imported = callbacks_->import_artifact(*jit_, descriptor);
        if (imported == JitCallbacks::ArtifactImportOutcome::Imported) {
            if (profile_derived) {
                callbacks_->note_native_preimport_imported();
                if (before_first_demand) {
                    callbacks_->note_native_preimport_before_first_demand();
                    callbacks_->note_profile_imported_before_first_run();
                }
            }
            if (key) {
                artifact_probes_[descriptor] =
                    ArtifactProbe { key->content_identity, key->layout_identity,
                        true, callbacks_->artifact_publication_generation() };
            }
            if (profile_derived && before_first_demand) {
                mark_native_preimported(descriptor);
            }
            record_code_cache_usage();
            return PrecompileDisposition::ArtifactImported;
        }
        if (imported == JitCallbacks::ArtifactImportOutcome::AlreadyPresent) {
            if (profile_derived) {
                callbacks_->note_native_preimport_already_present();
            }
            if (key) {
                artifact_probes_[descriptor] =
                    ArtifactProbe { key->content_identity, key->layout_identity,
                        true, callbacks_->artifact_publication_generation() };
            }
            record_code_cache_usage();
            return PrecompileDisposition::SharedSlabHit;
        }
        bool newly_emitted { };
        try {
            const auto block_started = std::chrono::steady_clock::now();
            callbacks_->set_explicit_artifact_publication(true);
            callbacks_->begin(0);
            newly_emitted = jit_->Precompile(descriptor);
            callbacks_->set_explicit_artifact_publication(false);
            performance_counters().record_jit_block_compile(
                static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - block_started)
                        .count()));
        } catch (...) {
            callbacks_->set_explicit_artifact_publication(false);
            return PrecompileDisposition::Failed;
        }
        if (key) {
            artifact_probes_[descriptor] =
                ArtifactProbe { key->content_identity, key->layout_identity,
                    false,
                    callbacks_->artifact_publication_generation() };
        }
        record_code_cache_usage();
        return newly_emitted ? PrecompileDisposition::NativeCompiled
                             : PrecompileDisposition::SharedSlabHit;
    }

    void reset_live_state()
    {
        ensure_jit();
        set_portable_demand_provider(false);
        guest_preemption_requested_ = false;
        guest_preemption_requested_at_.reset();
        callbacks_->discard_demand_artifact();
        clear_demand_artifact_probes();
        if (native_preimport_tracker_)
            native_preimport_tracker_->clear();
        callbacks_->clear_demand_locations();
        jit_->Reset();
    }

    [[nodiscard]] std::array<std::uint32_t, 16>& registers()
    {
        return jit_->Regs();
    }

    [[nodiscard]] const std::array<std::uint32_t, 16>& registers() const
    {
        return jit_->Regs();
    }

    [[nodiscard]] std::array<std::uint32_t, 64>& extension_registers()
    {
        return jit_->ExtRegs();
    }

    [[nodiscard]] const std::array<std::uint32_t, 64>&
    extension_registers() const
    {
        return jit_->ExtRegs();
    }

    [[nodiscard]] std::uint32_t cpsr() const { return jit_->Cpsr(); }

    void set_cpsr(std::uint32_t value) { jit_->SetCpsr(value); }

    [[nodiscard]] std::uint32_t fpscr() const { return jit_->Fpscr(); }

    void set_fpscr(std::uint32_t value) { jit_->SetFpscr(value); }
    void set_thread_pointer(std::uint32_t value) { if (jit_) jit_->SetThreadPointer(value); }

private:
    static void native_code_block_lookup(
        void* user_arg, std::uint64_t location_descriptor) noexcept
    {
        static_cast<JitExecutor*>(user_arg)->mark_native_preimport_used(
            location_descriptor);
    }

    static Dynarmic::IR::Block* portable_ir_demand_provider(void* user_arg,
        std::uint64_t location_descriptor,
        std::uint64_t slab_generation) noexcept
    {
        auto& executor = *static_cast<JitExecutor*>(user_arg);
        // An empty native-code intersection no longer stops every executor.
        // The staged IR still belongs to the epoch observed before preloading.
        if (executor.execution_context_->cache_invalidation_epoch() !=
            executor.observed_invalidation_epoch_)
            return nullptr;
        if constexpr (JitBackendCapabilities::shared_native_cache) {
            if (executor.portable_demand_revision_ !=
                executor.execution_context_->native_code_slab()->compilation_revision())
                return nullptr;
        }
        return executor.callbacks_->take_demand_artifact(
            location_descriptor, slab_generation);
    }

    static void portable_ir_emit_completion(void* user_arg,
        std::uint64_t location_descriptor, std::uint64_t slab_generation,
        Dynarmic::A32::Jit::PortableIREmitOutcome outcome) noexcept
    {
        auto& executor = *static_cast<JitExecutor*>(user_arg);
        if (!executor.callbacks_->complete_demand_artifact_emit(
                location_descriptor, slab_generation, outcome)) {
            return;
        }
        const auto probe =
            executor.demand_artifact_probes_.find(location_descriptor);
        if (probe == executor.demand_artifact_probes_.end() ||
            probe->second.slab_generation != slab_generation) {
            return;
        }
        probe->second.result = JitDemandArtifactStageResult::TransientFailure;
        probe->second.transient_backoff.record_failure(
            executor.demand_artifact_attempt_generation_);
    }

    struct ArtifactProbe {
        ContentIdentity content_identity;
        ContentIdentity layout_identity;
        bool imported { };
        std::uint64_t publication_generation { };

        [[nodiscard]] bool matches(const JitArtifactKey& key) const noexcept
        {
            return imported && content_identity == key.content_identity &&
                   layout_identity == key.layout_identity;
        }
    };

    struct DemandArtifactProbe {
        // The cheap tuple is a validity stamp, not an artifact identity. A
        // RX mapping's content/layout can change independently of this pool's
        // invalidation request, so the address-space content stamp is part of
        // the cheap validity tuple. The complete key is still compared before
        // a probe is accepted; the fingerprint below is diagnostic only and
        // never participates in that decision.
        JitArtifactKey key;
        std::uint64_t key_fingerprint { };
        std::uint64_t publication_generation { };
        std::uint64_t slab_generation { };
        std::uint64_t invalidation_epoch { };
        std::uint64_t executable_content_generation { };
        JitDemandArtifactStageResult result {
            JitDemandArtifactStageResult::ExactMiss
        };
        JitDemandArtifactTransientBackoff transient_backoff;

        [[nodiscard]] bool cheap_matches(
            std::uint64_t candidate_publication_generation,
            std::uint64_t candidate_slab_generation,
            std::uint64_t candidate_invalidation_epoch,
            std::uint64_t candidate_executable_content_generation)
            const noexcept
        {
            return publication_generation == candidate_publication_generation &&
                   slab_generation == candidate_slab_generation &&
                   invalidation_epoch == candidate_invalidation_epoch &&
                   (executable_content_generation ==
                           candidate_executable_content_generation ||
                       jit_test_ignore_demand_probe_content_generation());
        }

        [[nodiscard]] bool matches(const JitArtifactKey& candidate,
            std::uint64_t candidate_publication_generation,
            std::uint64_t candidate_slab_generation,
            std::uint64_t candidate_invalidation_epoch,
            std::uint64_t candidate_executable_content_generation)
            const noexcept
        {
            return key == candidate &&
                   publication_generation == candidate_publication_generation &&
                   slab_generation == candidate_slab_generation &&
                   invalidation_epoch == candidate_invalidation_epoch &&
                   executable_content_generation ==
                       candidate_executable_content_generation;
        }

        [[nodiscard]] bool fingerprint_matches(
            const JitArtifactKey& candidate) const noexcept
        {
            return key_fingerprint == demand_probe_fingerprint(candidate);
        }
    };

    void mark_native_preimported(std::uint64_t location_descriptor) noexcept
    {
        if (!native_preimport_tracker_) {
            return;
        }
        native_preimport_tracker_->mark(
            location_descriptor, native_lookup_sequence_);
    }

    void mark_native_preimport_used(std::uint64_t location_descriptor) noexcept
    {
        if (!native_preimport_tracker_) {
            return;
        }
        if (native_lookup_sequence_ !=
            std::numeric_limits<std::uint64_t>::max()) {
            ++native_lookup_sequence_;
        }
        std::uint64_t first_use_distance { };
        if (native_preimport_tracker_->has_ready() &&
            native_preimport_tracker_->consume(location_descriptor,
                native_lookup_sequence_, &first_use_distance)) {
            callbacks_->note_native_preimport_used(first_use_distance);
        }
    }

    [[nodiscard]] std::uint64_t current_location_descriptor() const
    {
        const Dynarmic::A32::LocationDescriptor descriptor { jit_->Regs()[15],
            Dynarmic::A32::PSR { jit_->Cpsr() },
            Dynarmic::A32::FPSCR { jit_->Fpscr() } };
        return static_cast<Dynarmic::IR::LocationDescriptor>(descriptor)
            .Value();
    }

    [[nodiscard]] bool preload_current_artifact(std::uint64_t location)
    {
        if constexpr (!JitBackendCapabilities::portable_ir)
            return false;
        const auto compilation_revision = JitBackendCapabilities::shared_native_cache
            ? execution_context_->native_code_slab()->compilation_revision() : 0U;
        if (demand_artifact_attempt_generation_ !=
            std::numeric_limits<std::uint64_t>::max()) {
            ++demand_artifact_attempt_generation_;
        }
        // Retire requested native changes before choosing an IR handoff stamp.
        // A live native block needs no optional artifact preparation; Run will
        // still revalidate any invalidation arriving after this stopped probe.
        const auto native = jit_->LookupCodeCache(location);
        if (native.present || immutable_ready(location))
            return false;
        const auto slab_generation = native.generation;
        if (callbacks_->demand_artifact_staged(location, slab_generation))
            return true;
        if (callbacks_->demand_artifact_native_ready(location, slab_generation))
            return false;
        const auto publication_generation =
            callbacks_->artifact_publication_generation();
        const auto invalidation_epoch =
            execution_context_->cache_invalidation_epoch();
        const auto executable_content_generation =
            memory_.executable_content_generation();
        const auto probe = demand_artifact_probes_.find(location);
        JitDemandArtifactTransientBackoff transient_backoff;
        if (probe != demand_artifact_probes_.end()) {
            const auto cheap_match = probe->second.cheap_matches(
                publication_generation, slab_generation, invalidation_epoch,
                executable_content_generation);
            if (cheap_match &&
                !jit_test_ignore_demand_probe_content_generation()) {
                if (probe->second.result !=
                        JitDemandArtifactStageResult::TransientFailure ||
                    !probe->second.transient_backoff.retry_due(
                        demand_artifact_attempt_generation_)) {
                    callbacks_->record_demand_negative_probe_hit();
                    return false;
                }
                transient_backoff = probe->second.transient_backoff;
                callbacks_->record_demand_transient_retry();
            } else if (!cheap_match) {
                callbacks_->record_demand_generation_retry();
            }
        }
        const auto key = callbacks_->artifact_key(location);
        if (!key)
            return false;
        if (probe != demand_artifact_probes_.end()) {
            if (probe->second.fingerprint_matches(*key)) {
                callbacks_->record_demand_probe_fingerprint_hit();
            }
        }
        if (probe != demand_artifact_probes_.end() &&
            probe->second.cheap_matches(publication_generation, slab_generation,
                invalidation_epoch, executable_content_generation) &&
            !probe->second.matches(*key, publication_generation,
                slab_generation, invalidation_epoch,
                executable_content_generation)) {
            if (probe->second.fingerprint_matches(*key)) {
                callbacks_->record_demand_probe_fingerprint_collision();
            }
            callbacks_->record_demand_generation_retry();
        }
        callbacks_->record_demand_stage_attempt();
        const auto result =
            callbacks_->stage_demand_artifact(location, slab_generation, *key);
        if (result == JitDemandArtifactStageResult::Staged) {
            portable_demand_revision_ = compilation_revision;
            transient_backoff.reset();
        } else {
            // The former always-installed Dynarmic provider reported a miss
            // for every translated block. Preserve one demand-attempt miss at
            // the preparation boundary without putting that callback back on
            // the ordinary translation path.
            performance_counters().record_jit_demand_artifact_probe(false);
        }
        if (result == JitDemandArtifactStageResult::TransientFailure) {
            transient_backoff.record_failure(
                demand_artifact_attempt_generation_);
        }
        constexpr std::size_t maximum_demand_artifact_probes = 4096U;
        if (probe == demand_artifact_probes_.end()) {
            // Keep a bounded FIFO/clock-like admission order. Unlike the old
            // whole-table clear, this preserves useful negative probes while
            // evicting one entry in O(1) when the cap is reached.
            if (demand_artifact_probes_.size() >=
                maximum_demand_artifact_probes) {
                const auto victim = demand_artifact_probe_order_.front();
                demand_artifact_probe_order_.pop_front();
                demand_artifact_probes_.erase(victim);
                callbacks_->record_demand_probe_eviction();
            }
            demand_artifact_probe_order_.push_back(location);
        }
        const auto key_fingerprint = demand_probe_fingerprint(*key);
        demand_artifact_probes_.insert_or_assign(location,
            DemandArtifactProbe { *key, key_fingerprint, publication_generation,
                slab_generation, invalidation_epoch,
                executable_content_generation, result, transient_backoff });
        callbacks_->record_demand_probe_size(demand_artifact_probes_.size());
        return result == JitDemandArtifactStageResult::Staged;
    }

    void set_portable_demand_provider(bool enabled) noexcept
    {
        if constexpr (!JitBackendCapabilities::portable_ir)
            return;
        if (!jit_ || portable_demand_provider_installed_ == enabled)
            return;
        jit_->SetPortableIRDemandProvider(
            enabled ? &JitExecutor::portable_ir_demand_provider : nullptr,
            enabled ? this : nullptr);
        jit_->SetPortableIREmitCompletion(
            enabled ? &JitExecutor::portable_ir_emit_completion : nullptr,
            enabled ? this : nullptr);
        portable_demand_provider_installed_ = enabled;
    }

    void clear_demand_artifact_probes()
    {
        demand_artifact_probes_.clear();
        demand_artifact_probe_order_.clear();
        callbacks_->record_demand_probe_size(0U);
    }

    void clear_artifact_probes()
    {
        artifact_probes_.clear();
        clear_demand_artifact_probes();
        callbacks_->clear_demand_locations();
        callbacks_->discard_demand_artifact();
    }

    void observe_shared_invalidation_epoch()
    {
        const auto invalidation_epoch =
            execution_context_->cache_invalidation_epoch();
        if (invalidation_epoch == observed_invalidation_epoch_)
            return;
        clear_artifact_probes();
        observed_invalidation_epoch_ = invalidation_epoch;
    }

    void service_pending_shared_invalidation()
    {
        if constexpr (!JitBackendCapabilities::shared_native_cache)
            return;
        if (execution_context_->cache_invalidation_epoch() ==
            observed_invalidation_epoch_) {
            return;
        }
        execution_context_->native_code_slab()->service_pending_invalidation();
        const auto slab_generation =
            execution_context_->native_code_slab()->generation();
        if (execution_context_->observe_slab_generation(slab_generation)) {
            performance_counters().record_jit_slab_generation_transition(
                execution_context_->process_id());
        }
    }

    void observe_shared_cache_state()
    {
        observe_shared_invalidation_epoch();
        if constexpr (!JitBackendCapabilities::shared_native_cache)
            return;
        const auto slab_generation =
            execution_context_->native_code_slab()->generation();
        // Publish the safe-boundary snapshot without taking the slab mutex
        // from the precompile queue. This also covers internal slab
        // generation transitions that are not guest invalidation events.
        if (execution_context_->observe_slab_generation(slab_generation)) {
            performance_counters().record_jit_slab_generation_transition(
                execution_context_->process_id());
        }
        if (observed_slab_generation_ == 0U) {
            // The slab starts at generation one. Each executor observes the
            // shared slab lazily, so its first observation is initialization,
            // not an invalidation. Clearing the pool-wide preimport tracker
            // here would erase valid imports made by an earlier executor.
            observed_slab_generation_ = slab_generation;
            return;
        }
        if (slab_generation == observed_slab_generation_)
            return;
        // Capacity transitions are internal to the shared slab and do not
        // publish a guest invalidation epoch. Retire probes when a
        // precompile operation reaches this slower, serialized boundary.
        artifact_probes_.clear();
        clear_demand_artifact_probes();
        if (native_preimport_tracker_)
            native_preimport_tracker_->clear();
        callbacks_->clear_demand_locations();
        callbacks_->discard_demand_artifact();
        observed_slab_generation_ = slab_generation;
    }

    [[nodiscard]] static constexpr Dynarmic::HaltReason guest_halt_reasons()
    {
        return Dynarmic::HaltReason::MemoryAbort |
               Dynarmic::HaltReason::UserDefined1 |
               Dynarmic::HaltReason::UserDefined2 |
               Dynarmic::HaltReason::UserDefined3 |
               Dynarmic::HaltReason::UserDefined4 |
               Dynarmic::HaltReason::UserDefined5 |
               Dynarmic::HaltReason::UserDefined6 |
               Dynarmic::HaltReason::UserDefined7 |
               Dynarmic::HaltReason::UserDefined8 |
               Dynarmic::HaltReason::CodeCacheMiss;
    }

    void ensure_jit()
    {
        callbacks_->prepare_translation_profile_recorder();
        if (jit_) {
            return;
        }
        if (runtime_link_cell_address_->load(std::memory_order_acquire) !=
            static_cast<std::uint64_t>(
                reinterpret_cast<std::uintptr_t>(callbacks_.get()))) {
            throw std::logic_error { "JIT runtime callback link is not bound" };
        }
        Dynarmic::A32::UserConfig config { callbacks_.get() };
        config.fast_compilation =
            callbacks_->compilation_mode() == JitCompilationMode::Baseline;
        config.tiered_compilation = native_code_versions_;
        config.maximum_block_instructions =
            jit_compilation_block_limit(callbacks_->compilation_mode());
        config.native_code_slab = execution_context_->bind_native_code_slab();
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
        if (const auto& cache = execution_context_->immutable_code_cache;
            cache && callbacks_->ObserveState().enabled) {
            config.immutable_code_slab = cache->slab.get();
            config.immutable_code_client = callbacks_.get();
            config.immutable_code_slab_size = SharedImmutableCodeCache::capacity;
        }
#endif
        config.enable_native_code_templates = native_code_versions_ || callbacks_->native_template_reuse_enabled();
        config.callbacks_link = runtime_link_cell_address_;
        if (performance_counters().native_lookup_diagnostics_enabled()) {
            config.native_code_block_lookup_callback =
                &JitExecutor::native_code_block_lookup;
            config.native_code_block_lookup_callback_arg = this;
        }
        config.lookup_link = lookup_link_cell_address_;
        config.memory_execution_scope_active = &memory_execution_scope_active_;
        config.runtime_config_link = runtime_config_link_cell_address_;
        config.fast_dispatch_table_link =
            fast_dispatch_table_link_cell_address_;
        config.page_table_link = page_table_link_cell_address_;
        config.read_page_table_link = read_page_table_link_cell_address_;
        config.coprocessor_user_arg_link = runtime_link_cell_address_;
        config.exclusive_monitor_lock_link =
            exclusive_monitor_lock_link_cell_address_;
        config.exclusive_monitor_addresses_link =
            exclusive_monitor_addresses_link_cell_address_;
        config.exclusive_monitor_values_link =
            exclusive_monitor_values_link_cell_address_;
        config.fast_exclusive_bitmap_link =
            fast_exclusive_bitmap_link_cell_address_;
        config.processor_id = processor_id_;
        config.global_monitor = &monitor_;
        config.arch_version = dynarmic_architecture_version(
            callbacks_->cpu_model().architecture_version());
        config.always_little_endian = true;
        config.enable_cycle_counting = true;
        config.enable_cycle_budget_replenishment =
            JitBackendCapabilities::cycle_budget_replenishment;
        // Reuse the cycle countdown for host cooperation instead of charging
        // every translated block for a second mutable countdown.
        config.enable_host_execution_block_budget = false;
        config.check_halt_on_memory_access = true;
        config.code_cache_size = code_cache_size_;
        config.coprocessors[15] = cp15_;
        using DynarmicPageTable = std::array<std::uint8_t*,
            Dynarmic::A32::UserConfig::NUM_PAGE_TABLE_ENTRIES>;
        static_assert(AddressSpace::page_count ==
                      Dynarmic::A32::UserConfig::NUM_PAGE_TABLE_ENTRIES);
        config.instruction_page_table = reinterpret_cast<DynarmicPageTable*>(
            callbacks_->jit_instruction_page_table());
        auto** read_table = callbacks_->jit_read_page_table();
        auto** write_table = callbacks_->jit_write_page_table();
        if (read_table || write_table) {
            execution_context_->link(read_page_table_link_cell_,
                static_cast<std::uint64_t>(
                    reinterpret_cast<std::uintptr_t>(read_table)));
            execution_context_->link(page_table_link_cell_,
                static_cast<std::uint64_t>(
                    reinterpret_cast<std::uintptr_t>(write_table)));
            config.read_page_table =
                reinterpret_cast<DynarmicPageTable*>(read_table);
            config.page_table =
                reinterpret_cast<DynarmicPageTable*>(write_table);
            // Binding only publishes non-null replacements, and teardown
            // deregisters this executor before unlinking either cell.
            config.page_table_links_are_bound = read_table && write_table;
            config.absolute_offset_page_table =
                sizeof(std::uintptr_t) >= sizeof(std::uint64_t);
            config.detect_misaligned_access_via_page_table =
                static_cast<std::uint8_t>(8U | 16U | 32U | 64U);
            config.only_detect_misalignment_via_page_table_on_page_boundary =
                true;
        }
        const auto measure = performance_counters().enabled();
        const auto started = measure
                                 ? std::chrono::steady_clock::now()
                                 : std::chrono::steady_clock::time_point { };
        jit_ = std::make_unique<Dynarmic::A32::Jit>(config);
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
        immutable_bound_ = jit_->ImmutableSlabBound();
        callbacks_->bound_immutable_cache = immutable_bound_
            ? execution_context_->immutable_code_cache.get() : nullptr;
        if (config.immutable_code_slab)
            immutable_binding_rejected_ = !immutable_bound_;
#endif
        demand_artifact_enabled_ =
            callbacks_->demand_artifact_catalog_nonempty();
        recorded_dispatch_counters_ = { };
        recorded_shared_cache_state_ = false;
        recorded_slab_stats_version_ = 0;
        recorded_shared_range_count_ = 0;
        recorded_shared_descriptor_count_ = 0;
        recorded_invalidated_descriptors_ = 0;
        recorded_retired_code_bytes_ = 0;
        recorded_segment_recycles_ = 0;
        recorded_recycled_descriptors_ = 0;
        recorded_recycled_code_bytes_ = 0;
        recorded_full_generation_clears_ = 0;
        recorded_empty_range_invalidations_ = 0;
        recorded_avoided_executor_halts_ = 0;
        const auto elapsed =
            measure ? static_cast<std::uint64_t>(
                          std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now() - started)
                              .count())
                    : 0;
        performance_counters().record_jit(elapsed);
        performance_counters().record_latency(
            PerfLatencyKind::JitColdPath, elapsed);
        record_code_cache_usage();
    }

    void bind_memory_tables(bool allow_fast_exclusive = true)
    {
        // Select serial, leased parallel, or checked views at entry. Reuse
        // emitted code; the memory gate protects view revocation and backing
        // lifetime while a parallel native slice is executing.
        if (auto** read_table = callbacks_->jit_read_page_table()) {
            read_page_table_link_cell_address_->store(
                reinterpret_cast<std::uintptr_t>(read_table), std::memory_order_release);
        }
        if (auto** write_table = callbacks_->jit_write_page_table()) {
            page_table_link_cell_address_->store(
                reinterpret_cast<std::uintptr_t>(write_table), std::memory_order_release);
        }
        const auto* exclusive_bitmap = allow_fast_exclusive
            ? callbacks_->jit_private_exclusive_bitmap() : nullptr;
        fast_exclusive_bitmap_link_cell_address_->store(
            reinterpret_cast<std::uintptr_t>(exclusive_bitmap), std::memory_order_release);
    }

    void load_state(Cpu& cpu, bool allow_fast_exclusive = true)
    {
        // A slot's local monitor and saved exclusive value belong to its last
        // owner. Clear both on a new owner or migration, including a return to
        // an older slot whose last owner happens to be this same thread.
        // Repeated slices on the same binding must retain LDREX/STREX progress.
        if (callbacks_->current_cpu() != &cpu ||
            cpu.last_native_execution_slot_ != execution_slot_)
            clear_exclusive_state();
        cpu.last_native_execution_slot_ = execution_slot_;
        bind_memory_tables(allow_fast_exclusive);
        clear_halt();
        jit_->Regs() = cpu.state_.registers;
        jit_->ExtRegs() = cpu.state_.extension_registers;
        jit_->SetCpsr(cpu.state_.cpsr);
        jit_->SetFpscr(cpu.state_.fpscr);
        jit_->SetThreadPointer(cpu.state_.cthread_self.value_or(0));
        cpu.active_executor_ = this;
        callbacks_->attach(&cpu, jit_.get());
        if (static_cast<std::uint32_t>(cpu.requested_halt_reason_) != 0) {
            jit_->HaltExecution(cpu.requested_halt_reason_);
        }
    }

    void save_state(Cpu& cpu)
    {
        cpu.state_.registers = jit_->Regs();
        cpu.state_.extension_registers = jit_->ExtRegs();
        cpu.state_.cpsr = jit_->Cpsr();
        cpu.state_.fpscr = jit_->Fpscr();
        cpu.active_executor_ = nullptr;
    }

    void record_code_cache_usage()
    {
        if (!jit_ || !performance_counters().enabled()) {
            return;
        }
        if constexpr (!JitBackendCapabilities::shared_native_cache) {
            performance_counters().record_jit_executor_memory_usage(
                execution_context_->context_id(), process_id_,
                static_cast<std::uint32_t>(execution_slot_),
                executor_local_memory_bytes());
            return;
        }
        const auto executor_local = executor_local_memory_bytes();
#if defined(__x86_64__) || defined(_M_X64)
        // Only the x64 backend advances stats_version on block emission
        // and segment recycling. ARM64 needs the live counters below.
        const auto slab_stats_version =
            execution_context_->native_code_slab()->stats_version();
        if (slab_stats_version != 0U && recorded_shared_memory_ &&
            recorded_shared_cache_state_ &&
            recorded_slab_stats_version_ == slab_stats_version &&
            recorded_executor_local_bytes_ == executor_local) {
            return;
        }
        recorded_slab_stats_version_ = slab_stats_version;
#endif
        const auto current = jit_->CodeCacheUsed();
        const auto committed = logical_committed_code_bytes(current);
        if (!recorded_shared_memory_ ||
            recorded_shared_used_bytes_ != current ||
            recorded_shared_committed_bytes_ != committed) {
            performance_counters().record_jit_shared_slab_usage(
                execution_context_->context_id(), code_cache_size_, committed,
                current);
            recorded_shared_memory_ = true;
            recorded_shared_used_bytes_ = current;
            recorded_shared_committed_bytes_ = committed;
        }
        const auto cache_stats =
            execution_context_->native_code_slab()->GetCacheStats();
        if (!recorded_shared_cache_state_ ||
            recorded_shared_range_count_ != cache_stats.range_count ||
            recorded_shared_descriptor_count_ != cache_stats.descriptor_count ||
            recorded_invalidated_descriptors_ !=
                cache_stats.invalidated_descriptors ||
            recorded_retired_code_bytes_ != cache_stats.retired_code_bytes ||
            recorded_segment_recycles_ != cache_stats.segment_recycles ||
            recorded_recycled_descriptors_ !=
                cache_stats.recycled_descriptors ||
            recorded_recycled_code_bytes_ != cache_stats.recycled_code_bytes ||
            recorded_full_generation_clears_ !=
                cache_stats.full_generation_clears ||
            recorded_empty_range_invalidations_ !=
                cache_stats.empty_range_invalidations ||
            recorded_avoided_executor_halts_ !=
                cache_stats.avoided_executor_halts) {
            performance_counters().record_jit_shared_cache_state(
                execution_context_->context_id(),
                execution_context_->process_id(),
                static_cast<std::uint64_t>(cache_stats.range_count),
                static_cast<std::uint64_t>(cache_stats.descriptor_count),
                cache_stats.invalidated_descriptors,
                cache_stats.retired_code_bytes, cache_stats.segment_recycles,
                cache_stats.recycled_descriptors,
                cache_stats.recycled_code_bytes,
                cache_stats.full_generation_clears,
                cache_stats.empty_range_invalidations,
                cache_stats.avoided_executor_halts);
            recorded_shared_cache_state_ = true;
            recorded_shared_range_count_ = cache_stats.range_count;
            recorded_shared_descriptor_count_ = cache_stats.descriptor_count;
            recorded_invalidated_descriptors_ =
                cache_stats.invalidated_descriptors;
            recorded_retired_code_bytes_ = cache_stats.retired_code_bytes;
            recorded_segment_recycles_ = cache_stats.segment_recycles;
            recorded_recycled_descriptors_ = cache_stats.recycled_descriptors;
            recorded_recycled_code_bytes_ = cache_stats.recycled_code_bytes;
            recorded_full_generation_clears_ =
                cache_stats.full_generation_clears;
            recorded_empty_range_invalidations_ =
                cache_stats.empty_range_invalidations;
            recorded_avoided_executor_halts_ =
                cache_stats.avoided_executor_halts;
        }
        if (executor_local != recorded_executor_local_bytes_) {
            performance_counters().record_jit_executor_memory_usage(
                execution_context_->context_id(), process_id_,
                static_cast<std::uint32_t>(execution_slot_), executor_local);
            recorded_executor_local_bytes_ = executor_local;
        }
    }

    void record_dispatch_counters()
    {
        if constexpr (!JitBackendCapabilities::dispatch_counters)
            return;
        if (!jit_)
            return;
        const auto current = jit_->GetDispatchCounters();
        if (!performance_counters().enabled()) {
            recorded_dispatch_counters_ = current;
            return;
        }
        const auto delta = [](std::uint64_t value, std::uint64_t& recorded) {
            const auto result =
                value >= recorded ? value - recorded : value;
            recorded = value;
            return result;
        };
        performance_counters().record_jit_dispatch(
            delta(current.fast_link_hits,
                recorded_dispatch_counters_.fast_link_hits),
            delta(current.fast_link_misses,
                recorded_dispatch_counters_.fast_link_misses),
            delta(current.stable_table_probes,
                recorded_dispatch_counters_.stable_table_probes),
            delta(current.stable_table_collisions,
                recorded_dispatch_counters_.stable_table_collisions),
            delta(current.rsb_hits, recorded_dispatch_counters_.rsb_hits),
            delta(current.rsb_misses, recorded_dispatch_counters_.rsb_misses));
    }

    [[nodiscard]] std::uint64_t executor_local_memory_bytes() const noexcept
    {
        constexpr auto link_cell_bytes =
            jit_link_cell_count * sizeof(std::atomic<std::uint64_t>);
        if (!jit_)
            return link_cell_bytes;
        if constexpr (!JitBackendCapabilities::shared_native_cache)
            return link_cell_bytes + code_cache_size_;
        constexpr auto fast_dispatch_table_bytes =
            fast_dispatch_table_size * fast_dispatch_entry_bytes;
        // A32JitState includes the executor's RSB arrays.  The link cells are
        // allocated by the shared ExecutionContext but their payload is still
        // executor-local mutable state and is counted here exactly once.
        return link_cell_bytes + sizeof(NativeA32JitState) +
               fast_dispatch_table_bytes;
    }

public:
    void prepare(const std::function<bool()>& cancelled)
    {
        const std::lock_guard lock { execution_mutex_ };
        // A queued warmup may outlive the image it was scheduled for. Avoid
        // building a slab and its backend prelude for a retired image.
        if (cancelled && cancelled())
            return;
        memory_.synchronize_shared_write_tracking();
        ensure_jit();
    }

    void set_process_id(std::uint32_t process_id)
    {
        process_id_ = process_id;
        callbacks_->set_process_id(process_id);
    }

    void set_code_cache_size(std::size_t bytes)
    {
        std::lock_guard lock { execution_mutex_ };
        if (jit_) {
            throw std::logic_error {
                "cannot resize a live Dynarmic code cache"
            };
        }
        code_cache_size_ = bytes;
    }

private:
    std::size_t processor_id_ { };
    std::size_t execution_slot_ { };
    std::uint32_t process_id_ { };
    AddressSpace& memory_;
    Dynarmic::ExclusiveMonitor& monitor_;
    std::unique_ptr<JitCallbacks> callbacks_;
    std::shared_ptr<ArmSystemControlCoprocessor> cp15_;
    std::shared_ptr<ExecutionContext> execution_context_;
    std::size_t runtime_link_cell_ { };
    const std::atomic<std::uint64_t>* runtime_link_cell_address_ { };
    std::size_t lookup_link_cell_ { };
    std::atomic<std::uint64_t>* lookup_link_cell_address_ { };
    std::size_t runtime_config_link_cell_ { };
    std::atomic<std::uint64_t>* runtime_config_link_cell_address_ { };
    std::size_t fast_dispatch_table_link_cell_ { };
    std::atomic<std::uint64_t>* fast_dispatch_table_link_cell_address_ { };
    std::size_t page_table_link_cell_ { };
    std::atomic<std::uint64_t>* page_table_link_cell_address_ { };
    std::size_t read_page_table_link_cell_ { };
    std::atomic<std::uint64_t>* read_page_table_link_cell_address_ { };
    std::size_t exclusive_monitor_lock_link_cell_ { };
    const std::atomic<std::uint64_t>*
        exclusive_monitor_lock_link_cell_address_ { };
    std::size_t exclusive_monitor_addresses_link_cell_ { };
    const std::atomic<std::uint64_t>*
        exclusive_monitor_addresses_link_cell_address_ { };
    std::size_t exclusive_monitor_values_link_cell_ { };
    const std::atomic<std::uint64_t>*
        exclusive_monitor_values_link_cell_address_ { };
    std::size_t fast_exclusive_bitmap_link_cell_ { };
    std::atomic<std::uint64_t>*
        fast_exclusive_bitmap_link_cell_address_ { };
    std::unique_ptr<Dynarmic::A32::Jit> jit_;
    JitHostExecutionBudget host_execution_budget_;
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
    bool immutable_bound_{};
    bool immutable_binding_rejected_{};
#endif
    bool memory_execution_scope_active_ { };
    bool host_checkpoint_requested_ { };
    std::atomic<bool> memory_yield_requested_ { };
    std::size_t code_cache_size_ { 64U * 1024U * 1024U };
    bool recorded_shared_memory_ { };
    std::uint64_t recorded_shared_used_bytes_ { };
    std::uint64_t recorded_shared_committed_bytes_ { };
    bool recorded_shared_cache_state_ { };
    std::uint64_t recorded_slab_stats_version_ { };
    std::uint64_t recorded_shared_range_count_ { };
    std::uint64_t recorded_shared_descriptor_count_ { };
    std::uint64_t recorded_invalidated_descriptors_ { };
    std::uint64_t recorded_retired_code_bytes_ { };
    std::uint64_t recorded_segment_recycles_ { };
    std::uint64_t recorded_recycled_descriptors_ { };
    std::uint64_t recorded_recycled_code_bytes_ { };
    std::uint64_t recorded_full_generation_clears_ { };
    std::uint64_t recorded_empty_range_invalidations_ { };
    std::uint64_t recorded_avoided_executor_halts_ { };
    std::uint64_t recorded_executor_local_bytes_ { };
    Dynarmic::A32::DispatchCounters recorded_dispatch_counters_ { };
    std::uint64_t observed_invalidation_epoch_ { };
    std::uint64_t observed_clear_epoch_ { };
    std::uint64_t observed_slab_generation_ { };
    std::unordered_map<std::uint64_t, ArtifactProbe> artifact_probes_;
    std::unordered_map<std::uint64_t, DemandArtifactProbe>
        demand_artifact_probes_;
    std::deque<std::uint64_t> demand_artifact_probe_order_;
    std::uint64_t demand_artifact_attempt_generation_ { };
    std::shared_ptr<JitNativePreimportTracker> native_preimport_tracker_;
    std::optional<std::uint64_t> native_prediction_baseline_bytes_;
    std::uint64_t native_lookup_sequence_ { };
    bool demand_artifact_enabled_ { };
    bool native_code_versions_ { };
    bool portable_demand_provider_installed_ { };
    std::uint64_t portable_demand_revision_ { };
    bool guest_preemption_requested_ { };
    std::optional<std::chrono::steady_clock::time_point>
        guest_preemption_requested_at_;
    std::mutex execution_mutex_;
};

class CpuExecutionPool {
    // The slot outlives all lazily created backends. Only an executor that
    // explicitly publishes every possible software reservation can opt out
    // of the locked clear. Recheck the capability on each reconstruction.
    struct IndependentSlot final : IndependentCpuExecutor {
        std::atomic_bool needs_clear { false }; // No backend until first prepare or run.

        IndependentSlot(AddressSpace& memory, const ArmCpuModel& model,
            const execution::ExecutorFactory& factory, std::size_t cache_bytes)
            : IndependentCpuExecutor(memory, model, {
                [this, factory](std::size_t bytes) {
                    auto backend = factory(bytes);
                    if (auto* assist = dynamic_cast<execution::native_a32::AssistMonitor*>(backend.get()))
                        assist->bind_monitor_flag(needs_clear);
                    else
                        needs_clear.store(true, std::memory_order_release);
                    return backend;
                }, factory.cache_layout() }, cache_bytes)
        {
        }
    };

    struct PrecompileEntry {
        std::uint64_t descriptor { };
        JitPrecompileTarget target { JitPrecompileTarget::NativeCode };
        JitPrecompileSource source { JitPrecompileSource::Other };

        friend constexpr bool operator==(
            const PrecompileEntry&, const PrecompileEntry&) = default;
    };

    struct PrecompileEntryHash {
        [[nodiscard]] std::size_t operator()(
            const PrecompileEntry& entry) const noexcept
        {
            const auto descriptor_hash =
                std::hash<std::uint64_t> { }(entry.descriptor);
            const auto target_hash = std::hash<std::uint8_t> { }(
                static_cast<std::uint8_t>(entry.target));
            const auto source_hash = std::hash<std::uint8_t> { }(
                static_cast<std::uint8_t>(entry.source));
            return descriptor_hash ^
                   (target_hash + static_cast<std::size_t>(0x9e3779b9U) +
                       (descriptor_hash << 6U) + (descriptor_hash >> 2U)) ^
                   (source_hash + static_cast<std::size_t>(0x85ebca6bU) +
                       (target_hash << 5U) + (target_hash >> 3U));
        }
    };

    struct DeferredPrecompileEntry {
        JitPrecompilePhase phase { JitPrecompilePhase::Opportunistic };
        // CacheFull is retryable only after a new invalidation event. The
        // epoch is an atomic, non-blocking signal; reading the slab generation
        // while holding the queue mutex can wait for an active executor.
        // Ordinary Deferred entries leave this empty and are retried when the
        // profile is refreshed or the mapping is re-added.
        std::optional<std::uint64_t> cache_full_invalidation_epoch;
    };

    struct CompletedPrecompileEntry {
        std::uint64_t cache_invalidation_epoch { };
        std::uint64_t cache_clear_epoch { };
        std::uint64_t slab_generation { };
        std::uint64_t profile_generation { };
    };

public:
    ArmArchitectureVersion architecture() const noexcept
    {
        return cpu_model_.architecture_version();
    }

    CpuExecutionPool(AddressSpace& memory, Dynarmic::ExclusiveMonitor& monitor,
        std::size_t execution_slot_count, std::size_t first_processor_id,
        const ArmCpuModel& cpu_model,
        std::shared_ptr<JitArtifactStore> artifact_store,
        std::size_t precompile_lane_count = 1U,
        JitCompilationMode compilation_mode = JitCompilationMode::Optimized)
        : memory_ { memory }
        , execution_context_ { std::make_shared<ExecutionContext>() }
        , native_preimport_tracker_ { }
        , monitor_ { monitor }
        , cpu_model_ { cpu_model }
        , compilation_mode_ { compilation_mode }
        , artifact_store_ { std::move(artifact_store) }
    {
        if (execution_slot_count == 0) {
            throw std::invalid_argument {
                "execution_slot_count must be at least one"
            };
        }
        if (first_processor_id > monitor.GetProcessorCount() ||
            execution_slot_count >
                monitor.GetProcessorCount() - first_processor_id) {
            throw std::invalid_argument {
                "exclusive monitor processor range is out of bounds"
            };
        }
        executors_.reserve(execution_slot_count);
        for (std::size_t slot = 0; slot < execution_slot_count; ++slot) {
            executors_.push_back(std::make_unique<JitExecutor>(
                first_processor_id + slot, slot, memory, monitor, cpu_model,
                artifact_store_, execution_context_, nullptr, compilation_mode));
        }
        if (precompile_lane_count == 0U) {
            throw std::invalid_argument {
                "precompile_lane_count must be at least one"
            };
        }
        // Translation and native emission have independent Dynarmic mutable
        // state. Lanes publish into the same synchronized NativeCodeSlab, but
        // never take a Guest executor's execution mutex. Reusing the first
        // monitor slot is safe because these executors never run Guest code or
        // perform exclusive-memory operations.
        precompile_executors_.reserve(precompile_lane_count);
        precompile_executor_busy_.resize(precompile_lane_count, false);
        for (std::size_t lane = 0; lane < precompile_lane_count; ++lane) {
            precompile_executors_.push_back(
                std::make_unique<JitExecutor>(first_processor_id,
                    execution_slot_count + lane, memory_, monitor_, cpu_model_,
                    artifact_store_, execution_context_, nullptr, compilation_mode));
        }
    }

    void prepare_primary_execution_resource(const std::function<bool()>& cancelled)
    {
        if (!independent_executors_.empty()) {
            independent_executors_.front()->prepare(cancelled);
            return;
        }
        if (!executors_.empty())
            executors_.front()->prepare(cancelled);
    }

    [[nodiscard]] std::size_t precompile_lane_count() const noexcept
    {
        return precompile_executors_.size();
    }

    void set_jit_work_signal(std::shared_ptr<JitWorkObservationSignal> signal)
    {
        for (const auto& executor : executors_)
            executor->set_jit_work_signal(signal);
        for (const auto& executor : precompile_executors_)
            executor->set_jit_work_signal(signal);
    }

    ~CpuExecutionPool()
    {
        quiesce_precompilation();
        // Clear the executors before dropping the shared accounting record.
        // Their destructors publish zero for their local slots; the final
        // release then removes the one shared slab entry without leaving a
        // stale reservation behind.
        precompile_executors_.clear();
        executors_.clear();
        performance_counters().release_jit_memory_context(
            execution_context_->context_id());
    }

    [[nodiscard]] std::size_t size() const
    {
        return independent_executors_.empty()
            ? executors_.size() : independent_executors_.size();
    }

    void set_tiered_execution(std::shared_ptr<JitTieredExecution> service)
    {
        tiered_service_ = std::move(service);
        if constexpr (JitBackendCapabilities::native_code_versions) {
            tiered_emission_ = std::make_unique<JitEmissionQueue>(tiered_service_,
                [this](Dynarmic::IR::Block block, std::uint64_t generation, std::uint64_t revision) {
                    return precompile_executors_.front()->emit_prepared_block(
                        std::move(block), generation, revision, compilation_mode_);
                });
            for (auto& compiler : precompile_executors_)
                compiler->set_native_code_versions(false);
        }
        for (std::size_t slot = 0; slot < executors_.size(); ++slot) {
            auto* native = executors_[slot].get();
            if constexpr (JitBackendCapabilities::native_code_versions) {
                native->set_native_code_versions(
                    compilation_mode_ == JitCompilationMode::Baseline,
                    [this](Dynarmic::IR::Block& block, std::uint64_t generation, std::uint64_t revision) {
                        return tiered_emission_->defer(block, generation, revision);
                    });
            } else {
                native->set_tiered_execution(true);
            }
            execution::ExecutorFactory factory{[this, native, service = tiered_service_](std::size_t) {
                if constexpr (JitBackendCapabilities::native_code_versions) {
                    return std::make_unique<TieredInterpreter>(
                        [native](const CpuThreadState& state) { return native->native_ready(state); },
                        [this](const CpuThreadState& state) {
                            return tiered_emission_->block_end(tiered_entry(state).descriptor).has_value();
                        }, service,
                        [this](const CpuThreadState& state) {
                            return tiered_emission_->block_end(tiered_entry(state).descriptor);
                        });
                }
                return std::make_unique<TieredInterpreter>(
                    [native](const CpuThreadState& state) { return native->native_ready(state); },
                    [this](const CpuThreadState& state) { return tiered_compiling(state); }, service);
            }, {}};
            auto interpreter = std::make_unique<IndependentCpuExecutor>(memory_, cpu_model_, std::move(factory), 0);
            // Physical reservation keys already follow checked writes and the
            // guarded direct-write table, just as they do for native execution.
            // Raw-address monitors still need explicit cross-backend revocation.
            if (!monitor_.HasAddressResolver())
                interpreter->set_backend_write_observer(
                    [this](std::uint32_t, unsigned, std::uint32_t) { monitor_.Clear(); });
            tiered_executors_.push_back(std::move(interpreter));
            tiered_run_mutexes_.push_back(std::make_unique<std::mutex>());
        }
        // Compiler lanes initialize on their first admitted block. A fresh
        // spawn can still change its cache reservation after image loading;
        // preparing a lane here would materialize that cache too early.
    }

    void set_executor_factory(execution::ExecutorFactory factory)
    {
        if (!factory || execution_started_.load(std::memory_order_acquire) ||
            !independent_executors_.empty())
            throw std::logic_error(
                "executor factory must be selected before CPU execution");
        quiesce_precompilation();
        std::vector<std::unique_ptr<IndependentSlot>> slots;
        slots.reserve(executors_.size());
        for (std::size_t slot = 0; slot < executors_.size(); ++slot)
            slots.push_back(std::make_unique<IndependentSlot>(
                memory_, cpu_model_, factory, code_cache_size_));
        independent_executors_ = std::move(slots);
        precompile_executors_.clear();
        precompile_executor_busy_.clear();
        executors_.clear();
    }

    CpuRunResult run(Cpu& cpu, std::uint64_t ticks, std::size_t slot,
        bool single_step, bool cooperative,
        std::chrono::nanoseconds host_budget =
            default_host_cooperative_slice_budget)
    {
        execution_started_.store(true, std::memory_order_release);
        if (!independent_executors_.empty())
            return independent_executors_.at(slot)->run(
                cpu, ticks, single_step, cooperative, host_budget,
                execution_context_->process_id());
        if (!tiered_service_ || single_step)
            return executor(slot).run(cpu, ticks, single_step, cooperative, host_budget);
        if constexpr (JitBackendCapabilities::native_code_versions)
            return run_native_tiered(cpu, ticks, slot, cooperative, host_budget);
        return run_tiered(cpu, ticks, slot, cooperative, host_budget);
    }

    CpuRunResult run_native_tiered(Cpu& cpu, std::uint64_t ticks, std::size_t slot,
        bool cooperative, std::chrono::nanoseconds host_budget)
    {
        const std::lock_guard slot_lock{*tiered_run_mutexes_[slot]};
        const auto started = cooperative ? jit_now() : 0U;
        auto& native = executor(slot);
        CpuRunResult total;
        while (total.ticks_consumed < ticks) {
            auto budget = host_budget;
            if (cooperative) {
                budget -= jit_elapsed_since(started);
                if (budget <= std::chrono::nanoseconds::zero()) {
                    total.host_yielded = true;
                    break;
                }
            }
            const auto state = cpu.capture_thread_state();
            const auto descriptor = tiered_entry(state).descriptor;
            const auto end = tiered_emission_->block_end(descriptor);
            CpuRunResult part;
            if (end && !native.native_ready(state)) {
                native.clear_exclusive_state();
                part = tiered_executors_[slot]->run(cpu, ticks - total.ticks_consumed,
                    false, cooperative, budget, execution_context_->process_id());
                tiered_executors_[slot]->clear_exclusive_state();
                part.translated_code = true;
                if (!part.exception.empty() && !part.fault) {
                    // Unsupported interpretation retires no instruction. Let
                    // the one admitted compiler finish rather than duplicate it.
                    tiered_emission_->wait();
                    part.exception.clear();
                    part.reason = {};
                    part.backend_switch = true;
                }
            } else {
                part = native.run(cpu, ticks - total.ticks_consumed, false, cooperative, budget);
                if (compilation_mode_ == JitCompilationMode::Baseline &&
                    !part.translated_code && part.ticks_consumed && part.host_execution_ns >= 100'000) {
                    bool hot;
                    {
                        const std::lock_guard lock{tiered_mutex_};
                        hot = hot_blocks_.observe(descriptor,
                            execution_context_->cache_invalidation_epoch(),
                            execution_context_->native_code_slab()->generation_snapshot());
                    }
                    if (hot) {
                        add_precompile_entries({descriptor}, JitPrecompilePhase::Opportunistic,
                            JitPrecompileSource::HotOptimization);
                    }
                }
            }
            const bool boundary = part.backend_switch;
            accumulate_cpu_run(total, std::move(part));
            if (total.reason != Dynarmic::HaltReason{} || total.host_yielded || !boundary)
                break;
        }
        {
            const std::lock_guard lock{tiered_mutex_};
            if ((!tiered_task_ || tiered_task_->finished()) &&
                next_precompile_phase(JitPrecompileTarget::NativeCode,
                    JitPrecompileSource::HotOptimization)) {
                tiered_task_ = tiered_service_->submit([this](const HostWorkToken& token) {
                    const auto result = precompile_pending(16, 2'000'000,
                        JitPrecompileTarget::NativeCode, [&token] { return token.cancelled(); },
                        JitPrecompileSource::HotOptimization);
                    tiered_service_->optimized(result.native_compiled);
                });
            }
        }
        return total;
    }

    bool request_tiered_compile(const CpuThreadState& state)
    {
        add_precompile_entries({tiered_entry(state).descriptor},
            JitPrecompilePhase::Opportunistic, JitPrecompileSource::ExecutionDemand);
        const std::lock_guard lock{tiered_mutex_};
        if (tiered_task_ && !tiered_task_->finished())
            return true;
        tiered_task_ = tiered_service_->submit([this](const HostWorkToken& token) {
            const auto result = precompile_pending(16, 2'000'000,
                JitPrecompileTarget::NativeCode, [&token] { return token.cancelled(); },
                JitPrecompileSource::ExecutionDemand);
            tiered_service_->compiled(result.native_compiled + result.artifact_imported);
        });
        return bool(tiered_task_);
    }

    static PrecompileEntry tiered_entry(const CpuThreadState& state)
    {
        const Dynarmic::A32::LocationDescriptor location{state.registers[15],
            Dynarmic::A32::PSR{state.cpsr}, Dynarmic::A32::FPSCR{state.fpscr}};
        return {static_cast<Dynarmic::IR::LocationDescriptor>(location).Value(),
            JitPrecompileTarget::NativeCode, JitPrecompileSource::ExecutionDemand};
    }

    bool tiered_compiling(const CpuThreadState& state)
    {
        const std::lock_guard lock{precompile_queue_mutex_};
        return inflight_precompile_entries_.contains(tiered_entry(state));
    }

    void withdraw_tiered_compile(const CpuThreadState& state)
    {
        const std::lock_guard lock{precompile_queue_mutex_};
        const auto entry = tiered_entry(state);
        const auto pending = pending_precompile_phases_.find(entry);
        if (pending == pending_precompile_phases_.end())
            return;
        std::erase(pending_precompile_entries_[phase_index(pending->second)], entry);
        pending_precompile_phases_.erase(pending);
        decrement_counter_locked(pending_precompile_entries_by_source_[
            static_cast<std::size_t>(entry.source)]);
        update_memory_peaks_locked();
        assert_queue_counter_invariants_locked();
    }

    CpuRunResult run_tiered(Cpu& cpu, std::uint64_t ticks, std::size_t slot,
        bool cooperative, std::chrono::nanoseconds host_budget)
    {
        const std::lock_guard slot_lock{*tiered_run_mutexes_[slot]};
        const auto started = cooperative ? jit_now() : 0U;
        auto& native = executor(slot);
        auto& interpreter = *tiered_executors_[slot];
        CpuRunResult total;
        bool force_native = false;
        while (total.ticks_consumed < ticks) {
            auto budget = host_budget;
            if (cooperative) {
                budget -= jit_elapsed_since(started);
                if (budget <= std::chrono::nanoseconds::zero()) {
                    total.host_yielded = true;
                    break;
                }
            }
            const auto state = cpu.capture_thread_state();
            const auto remaining = ticks-total.ticks_consumed;
            CpuRunResult part;
            bool unsupported = false;
            bool interpret = !force_native && native.can_interpret(state) && !native.native_ready(state);
            if (interpret && !request_tiered_compile(state)) {
                withdraw_tiered_compile(state);
                interpret = false;
                force_native = true;
                tiered_service_->fallback();
            }
            if (interpret) {
                native.clear_exclusive_state();
                part = interpreter.run(cpu, remaining, false, cooperative, budget,
                    execution_context_->process_id());
                interpreter.clear_exclusive_state();
                // A queued request has provided no overlap. Let native demand
                // translation own it rather than compiling it again later.
                withdraw_tiered_compile(state);
                // This is a cold translation slice, not a native throughput
                // sample for scheduler saturation/parallelism calibration.
                part.translated_code = true;
                unsupported = !part.exception.empty() && !part.fault;
                if (unsupported) {
                    part.exception.clear();
                    part.reason = {};
                }
                if (part.backend_switch || unsupported) {
                    force_native = true;
                    if (unsupported || !native.native_ready(cpu.capture_thread_state()))
                        tiered_service_->fallback();
                }
            } else {
                native.set_tiered_execution(!force_native);
                part = native.run(cpu, remaining, false, cooperative, budget);
                native.set_tiered_execution(true);
                force_native = false;
            }
            const auto boundary = part.backend_switch;
            accumulate_cpu_run(total, std::move(part));
            if (total.reason != Dynarmic::HaltReason{} || total.host_yielded ||
                (!boundary && !unsupported))
                break;
        }
        return total;
    }

    [[nodiscard]] JitExecutor& executor(std::size_t slot)
    {
        return *executors_.at(slot);
    }

    void clear_exclusive_state(std::size_t slot)
    {
        if (!independent_executors_.empty()) {
            auto& independent = *independent_executors_.at(slot);
            if (!independent.needs_clear.load(std::memory_order_acquire)) {
                // A serial VM can also have a guard created independently
                // of this backend. Never clear another processor's guard.
                if (independent_executors_.size() == 1U && memory_.has_exclusive_access_tracking())
                    memory_.clear_exclusive_access_tracking();
                return;
            }
            independent.clear_exclusive_state();
        } else {
            executor(slot).clear_exclusive_state();
        }
        // Only a single-executor pool can prove that no other virtual
        // processor still owns a reservation in this address space.
        if (size() == 1U)
            memory_.clear_exclusive_access_tracking();
    }

    void set_process_id(std::uint32_t process_id)
    {
        execution_context_->bind_process_id(process_id);
        for (auto& executor : executors_)
            executor->set_process_id(process_id);
        for (auto& executor : precompile_executors_)
            executor->set_process_id(process_id);
    }

    void set_immutable_code_cache(std::shared_ptr<SharedImmutableCodeCache> cache)
    {
        memory_.set_immutable_code_cache(cache);
        execution_context_->immutable_code_cache = std::move(cache);
    }

    void disable_immutable_execution()
    {
        if (execution_context_->immutable_code_cache)
            memory_.disable_immutable_execution();
    }

    void set_code_cache_size(std::size_t bytes)
    {
        code_cache_size_ = bytes;
        for (auto& executor : independent_executors_)
            executor->set_cache_size(bytes);
        for (auto& executor : executors_)
            executor->set_code_cache_size(bytes);
        for (auto& executor : precompile_executors_)
            executor->set_code_cache_size(bytes);
    }

    [[nodiscard]] CpuNativeCodeSnapshot native_code_ranges(
        std::size_t maximum_ranges) const
    {
        const auto* slab = execution_context_->native_code_slab();
        auto ranges = slab ? slab->GetCodeRanges(maximum_ranges)
                           : Dynarmic::A32::NativeCodeSlab::CodeRangeSnapshot { };
        ranges.storage_generation += retired_native_storage_generations_;
        return { execution_context_->context_id(),
            execution_context_->process_id(), std::move(ranges) };
    }

    [[nodiscard]] std::uint64_t recycled_code_bytes() const
    {
        if constexpr (JitBackendCapabilities::shared_native_cache) {
            if (independent_executors_.empty()) {
                if (const auto* slab = execution_context_->native_code_slab())
                    return slab->GetCacheStats().recycled_code_bytes;
            }
        }
        return 0;
    }

    [[nodiscard]] std::uint64_t code_cache_used()
    {
        if (!independent_executors_.empty()) {
            std::uint64_t total = 0;
            for (auto& executor : independent_executors_)
                total += executor->code_cache_used();
            return total;
        }
        if constexpr (JitBackendCapabilities::shared_native_cache)
            return execution_context_->native_code_slab()->code_cache_used();
        std::uint64_t total { };
        for (auto& executor : executors_)
            total += executor->code_cache_used();
        for (auto& executor : precompile_executors_)
            total += executor->code_cache_used();
        return total;
    }

    void clear_cache()
    {
        if (!independent_executors_.empty()) {
            for (auto& executor : independent_executors_)
                executor->clear_cache();
            return;
        }
        // A fork/exec child owns a fresh execution context and often reaches
        // exec before translating any Guest block. Avoid advancing the slab
        // generation for an empty context; callers that have emitted code
        // still take the normal full invalidation path below.
        if (code_cache_used() == 0U)
            return;
        static_cast<void>(execution_context_->request_cache_clear());
        if constexpr (!JitBackendCapabilities::shared_native_cache) {
            for (auto& executor : executors_)
                executor->request_local_cache_clear();
            for (auto& executor : precompile_executors_)
                executor->request_local_cache_clear();
            return;
        }
        // CpuCluster cache clears are issued at a Guest-safe host boundary
        // (exec/debug image replacement) after prediction work is quiesced.
        // Resolve that explicit transition now so the replacement profile is
        // installed against the new slab generation, not the retired one.
        execution_context_->native_code_slab()->service_pending_invalidation();
        const auto slab_generation =
            execution_context_->native_code_slab()->generation();
        if (execution_context_->observe_slab_generation(slab_generation)) {
            performance_counters().record_jit_slab_generation_transition(
                execution_context_->process_id());
        }
        if (native_preimport_tracker_)
            native_preimport_tracker_->clear();
        performance_counters().record_jit_shared_invalidation(true);
    }

    std::shared_ptr<Dynarmic::A32::NativeCodeSlab> retire_jit_code_cache()
    {
        if (!independent_executors_.empty()) {
            for (auto& executor : independent_executors_)
                executor->release_code_cache();
            return { };
        }

        quiesce_tiered_compilation();
        std::shared_ptr<Dynarmic::A32::NativeCodeSlab> replacement;
        if constexpr (JitBackendCapabilities::shared_native_cache)
            replacement = std::make_shared<Dynarmic::A32::NativeCodeSlab>();
        for (auto& executor : executors_)
            executor->release_code_cache();
        for (auto& executor : precompile_executors_)
            executor->release_code_cache();
        if (native_preimport_tracker_)
            native_preimport_tracker_->clear();
        if constexpr (JitBackendCapabilities::shared_native_cache) {
            auto retired = execution_context_->replace_native_code_slab(
                std::move(replacement));
            retired_native_storage_generations_ +=
                retired->GetCodeRanges(0).storage_generation + 1U;
            performance_counters().release_jit_memory_context(
                execution_context_->context_id());
            performance_counters().record_jit_slab_generation_transition(
                execution_context_->process_id());
            performance_counters().record_jit_shared_invalidation(true);
            return retired;
        }
        static_cast<void>(execution_context_->request_cache_clear());
        return { };
    }

    [[nodiscard]] std::size_t reclaimable_jit_code_segment_bytes() const
    {
        if constexpr (JitBackendCapabilities::shared_native_cache)
            return execution_context_->native_code_slab()
                ->reclaimable_cold_segment_bytes();
        return 0U;
    }

    [[nodiscard]] std::size_t reclaim_jit_code_segment()
    {
        if constexpr (JitBackendCapabilities::shared_native_cache) {
            auto* slab = execution_context_->native_code_slab();
            quiesce_tiered_compilation();
            const auto reclaimed = slab->reclaim_cold_segment();
            if (reclaimed == 0U)
                return 0U;
            if (native_preimport_tracker_)
                native_preimport_tracker_->clear();
            if (execution_context_->observe_slab_generation(
                    slab->generation_snapshot())) {
                performance_counters().record_jit_slab_generation_transition(
                    execution_context_->process_id());
            }
            return reclaimed;
        }
        return 0U;
    }

    void invalidate_cache_range(std::uint32_t address, std::size_t length)
    {
        if (length == 0U)
            return;
        const Cpu::CacheInvalidationRange range { address, length };
        publish_cache_ranges({ &range, 1 });
    }

    void publish_cache_ranges(std::span<const Cpu::CacheInvalidationRange> ranges)
    {
        if (!independent_executors_.empty()) {
            for (auto& executor : independent_executors_)
                for (const auto& range : ranges)
                    executor->invalidate_cache_range(range.address, range.length);
            return;
        }
        const auto submitted = execution_context_->request_cache_ranges(ranges);
        for (const auto& [address, length] : ranges) {
            if constexpr (!JitBackendCapabilities::shared_native_cache) {
                for (auto& executor : executors_)
                    executor->request_local_cache_range(address, length);
                for (auto& executor : precompile_executors_)
                    executor->request_local_cache_range(address, length);
            }
            if (native_preimport_tracker_)
                native_preimport_tracker_->invalidate_range(address, length);
        }
        for (std::size_t i = 0; i < submitted; ++i)
            performance_counters().record_jit_shared_invalidation(false);
    }

    void invalidate_cache_ranges(
        std::span<const Cpu::CacheInvalidationRange> ranges)
    {
        if (ranges.empty())
            return;
        // HLE already supplies ordered, coalesced ranges. Avoid allocating
        // and sorting a second copy on that path.
        std::uint64_t previous_end = 0;
        bool ready = true;
        for (const auto& range : ranges) {
            const auto limit = (std::uint64_t { 1 } << 32U) - range.address;
            if (!range.length || range.length > limit ||
                (previous_end && range.address <= previous_end)) {
                ready = false;
                break;
            }
            previous_end = std::uint64_t { range.address } + range.length;
        }
        if (ready) {
            publish_cache_ranges(ranges);
            return;
        }
        std::vector<Cpu::CacheInvalidationRange> merged;
        merged.reserve(ranges.size());
        for (const auto& range : ranges) {
            if (range.length == 0U)
                continue;
            const auto begin = static_cast<std::uint64_t>(range.address);
            if (range.length > (std::uint64_t { 1 } << 32U) - begin)
                continue;
            merged.push_back(range);
        }
        if (merged.empty())
            return;
        std::sort(merged.begin(), merged.end(),
            [](const auto& left, const auto& right) {
                return left.address < right.address;
            });
        std::vector<Cpu::CacheInvalidationRange> coalesced;
        coalesced.reserve(merged.size());
        for (const auto& range : merged) {
            if (coalesced.empty()) {
                coalesced.push_back(range);
                continue;
            }
            auto& last = coalesced.back();
            const auto last_end =
                static_cast<std::uint64_t>(last.address) + last.length;
            const auto range_end =
                static_cast<std::uint64_t>(range.address) + range.length;
            if (static_cast<std::uint64_t>(range.address) <= last_end) {
                const auto merged_end = std::max(last_end, range_end);
                last.length =
                    static_cast<std::size_t>(merged_end - last.address);
            } else {
                coalesced.push_back(range);
            }
        }
        publish_cache_ranges(coalesced);
    }

    void disable_jit_page_table() { memory_.disable_jit_page_table(); }

    void set_translation_profile(std::shared_ptr<JitTranslationProfile> profile,
        JitPrecompilePhase phase, bool record, bool precompile)
    {
        if (!independent_executors_.empty())
            return;
        quiesce_precompilation();
        // Native prediction is about the previous process image. Freeze that
        // order before current-process recording starts mutating the persistent
        // profile. Demand translations in this image are already native and
        // should train the next image, not continuously reset this image's
        // warmup scan.
        JitTranslationProfilePrediction native_prediction;
        if (precompile && profile && JitBackendCapabilities::shared_native_cache) {
            const auto limits =
                JitWorkPolicy::native_prediction_policy(code_cache_size_);
            native_prediction = profile->snapshot_prediction(
                JitTranslationProfilePredictionLimits {
                    limits.activation_locations, limits.recent_locations,
                    limits.historical_locations });
        }
        native_preimport_tracker_ =
            precompile && JitBackendCapabilities::shared_native_cache
                ? std::make_shared<JitNativePreimportTracker>() : nullptr;
        for (auto& executor : executors_) {
            executor->set_translation_profile(
                profile, record, native_preimport_tracker_);
        }
        for (auto& executor : precompile_executors_) {
            executor->set_translation_profile(
                profile, false, native_preimport_tracker_);
        }
        const std::lock_guard queue_lock { precompile_queue_mutex_ };
        for (auto& queue : pending_precompile_entries_)
            queue.clear();
        pending_precompile_phases_.clear();
        inflight_precompile_entries_.clear();
        completed_precompile_entries_.clear();
        completed_precompile_lru_.clear();
        deferred_precompile_entries_.clear();
        cache_full_epoch_observed_.fill(std::nullopt);
        pending_precompile_entries_by_source_.fill(0U);
        inflight_precompile_entries_by_source_.fill(0U);
        deferred_precompile_entries_by_source_.fill(0U);
        completed_precompile_entries_by_source_.fill(0U);
        translation_profile_ = profile;
        native_profile_locations_ =
            std::move(native_prediction.ordered_locations);
        native_profile_recency_locations_ =
            std::move(native_prediction.recent_locations);
        translation_profile_phase_ = phase;
        profile_location_cursors_.fill(0U);
        observed_profile_revisions_.fill(0U);
        profile_queue_entries_ = 0U;
        profile_queue_entries_by_target_.fill(0U);
        if (++profile_generation_ == 0U)
            profile_generation_ = 1U;
        profile_precompile_enabled_ = precompile;
        native_profile_scan_generation_ = current_completed_generation_locked();
        native_profile_recency_cursor_ = 0U;
        native_profile_recency_epoch_ =
            execution_context_->cache_invalidation_epoch();
        native_profile_recency_active_ = false;
        if (precompile) {
            for (std::size_t target = 0; target < jit_precompile_target_count;
                ++target) {
                refill_profile_entries_locked(
                    static_cast<JitPrecompileTarget>(target));
            }
        }
        update_memory_peaks_locked();
    }

    void refresh_translation_profile()
    {
        // Profile merging is a safe-point operation, never part of Cpu::run.
        // The executor lock only serializes a bounded recorder hand-off; the
        // potentially expensive stability checks remain in the independent
        // precompile executor.
        for (auto& executor : executors_)
            executor->flush_translation_profile();
        const std::lock_guard queue_lock { precompile_queue_mutex_ };
        if (precompile_quiescing_ || !translation_profile_ ||
            !profile_precompile_enabled_)
            return;
        // Ordinary Deferred entries are retried only on this explicit profile
        // refresh. CacheFull entries remain parked until a new invalidation
        // event promotes them without waiting on the slab mutex.
        promote_retryable_deferred_entries_locked(
            JitPrecompileSource::DemandProfile);
        const auto native_target =
            static_cast<std::size_t>(JitPrecompileTarget::NativeCode);
        const auto invalidation_epoch =
            execution_context_->cache_invalidation_epoch();
        // A fresh image consumes its frozen plan once in first-use order. At a
        // later Guest-quiet boundary, coalesce every intervening range
        // invalidation into one bounded newest-first pass over the recent
        // interaction tail. This restores long-lived UI working sets without
        // restarting all 64K hints for every local executable-page change.
        if (profile_location_cursors_[native_target] >=
                native_profile_locations_.size() &&
            !native_profile_recency_locations_.empty() &&
            invalidation_epoch != native_profile_recency_epoch_) {
            native_profile_recency_cursor_ = 0U;
            native_profile_recency_epoch_ = invalidation_epoch;
            native_profile_recency_active_ = true;
        }
        for (std::size_t target = 0; target < jit_precompile_target_count;
            ++target) {
            refill_profile_entries_locked(
                static_cast<JitPrecompileTarget>(target));
        }
        update_memory_peaks_locked();
        assert_queue_counter_invariants_locked();
    }

    void retry_deferred_translation_profile()
    {
        const std::lock_guard queue_lock { precompile_queue_mutex_ };
        if (precompile_quiescing_ || !translation_profile_ ||
            !profile_precompile_enabled_) {
            return;
        }
        promote_retryable_deferred_entries_locked(
            JitPrecompileSource::DemandProfile);
        for (std::size_t target = 0; target < jit_precompile_target_count;
            ++target) {
            refill_profile_entries_locked(
                static_cast<JitPrecompileTarget>(target));
        }
        update_memory_peaks_locked();
        assert_queue_counter_invariants_locked();
    }

    [[nodiscard]] JitPrecompileMemoryStats precompile_memory_stats() const
    {
        auto stats = memory_snapshot_.read();
        stats.profile_recorder_bytes = profile_recorder_bytes();
        stats.profile_recorder_bytes_peak = std::max(
            stats.profile_recorder_bytes_peak, stats.profile_recorder_bytes);
        return stats;
    }

    void set_artifact_retention(JitArtifactRetention retention)
    {
        for (auto& executor : executors_) {
            executor->set_artifact_retention(retention);
        }
        for (auto& executor : precompile_executors_)
            executor->set_artifact_retention(retention);
    }

    void add_precompile_entries(
        const std::vector<std::uint64_t>& location_descriptors,
        JitPrecompilePhase phase, JitPrecompileSource source)
    {
        const std::lock_guard queue_lock { precompile_queue_mutex_ };
        if (precompile_quiescing_ || !independent_executors_.empty())
            return;
        for (const auto entry : location_descriptors) {
            if constexpr (JitBackendCapabilities::shared_native_cache) {
                if (enqueue_precompile_entry_locked(
                        PrecompileEntry {
                            entry, JitPrecompileTarget::NativeCode, source },
                        phase) == PrecompileEnqueueResult::Rejected) {
                    break;
                }
            }
            if (source == JitPrecompileSource::ExecutionDemand || source == JitPrecompileSource::HotOptimization)
                continue;
            if (enqueue_precompile_entry_locked(
                    PrecompileEntry {
                        entry, JitPrecompileTarget::PortableIr, source },
                    phase) == PrecompileEnqueueResult::Rejected) {
                break;
            }
        }
        update_memory_peaks_locked();
    }

    [[nodiscard]] std::optional<JitPrecompilePhase> next_precompile_phase(
        JitPrecompileTarget target,
        std::optional<JitPrecompileSource> source = std::nullopt)
    {
        const std::lock_guard queue_lock { precompile_queue_mutex_ };
        if (precompile_quiescing_)
            return std::nullopt;
        return next_precompile_phase_locked(target, source);
    }

    JitPrecompileBatchResult precompile_pending(std::size_t maximum_blocks,
        std::uint64_t budget_nanoseconds, JitPrecompileTarget target,
        const CpuCluster::PrecompileStopCondition& stop_condition,
        std::optional<JitPrecompileSource> source)
    {
        JitPrecompileBatchResult result;
        if (precompile_executors_.empty() || maximum_blocks == 0 ||
            budget_nanoseconds == 0) {
            return result;
        }
        std::uint64_t cancellation_generation { };
        std::size_t precompile_lane { };
        JitExecutor* precompile_executor { };
        {
            const std::lock_guard queue_lock { precompile_queue_mutex_ };
            if (precompile_quiescing_)
                return result;
            const auto available = std::find(precompile_executor_busy_.begin(),
                precompile_executor_busy_.end(), false);
            if (available == precompile_executor_busy_.end())
                return result;
            precompile_lane = static_cast<std::size_t>(
                std::distance(precompile_executor_busy_.begin(), available));
            precompile_executor_busy_[precompile_lane] = true;
            precompile_executor = precompile_executors_[precompile_lane].get();
            cancellation_generation = precompile_cancellation_generation_;
            ++active_precompile_tasks_;
        }
        std::unordered_set<PrecompileEntry, PrecompileEntryHash>
            owned_inflight_entries;
        const auto stop_requested = [&]() {
            if (stop_condition && stop_condition())
                return true;
            const std::lock_guard queue_lock { precompile_queue_mutex_ };
            return precompile_cancellation_generation_ !=
                   cancellation_generation;
        };
        const auto cleanup = [&]() {
            const std::lock_guard queue_lock { precompile_queue_mutex_ };
            for (const auto& entry : owned_inflight_entries) {
                remove_inflight_entry_locked(entry);
                decrement_profile_queue_entries_locked(entry);
            }
            owned_inflight_entries.clear();
            update_memory_peaks_locked();
            assert_queue_counter_invariants_locked();
        };
        const auto finish = [&]() {
            const std::lock_guard queue_lock { precompile_queue_mutex_ };
            if (active_precompile_tasks_ == 0U)
                throw std::logic_error {
                    "precompile task accounting underflow"
                };
            precompile_executor_busy_[precompile_lane] = false;
            --active_precompile_tasks_;
            if (active_precompile_tasks_ == 0U)
                precompile_idle_.notify_all();
        };
        try {
            const auto started = std::chrono::steady_clock::now();
            const auto bounded_budget = std::min<std::uint64_t>(
                budget_nanoseconds,
                static_cast<std::uint64_t>(
                    std::numeric_limits<std::chrono::nanoseconds::rep>::max()));
            const auto deadline = started + std::chrono::nanoseconds {
                static_cast<std::chrono::nanoseconds::rep>(bounded_budget)
            };
            std::size_t processed = 0;
            while (processed < maximum_blocks) {
                if (stop_requested())
                    break;
                if (std::chrono::steady_clock::now() >= deadline) {
                    ++result.deadline_stops;
                    break;
                }
                std::optional<std::pair<PrecompileEntry, JitPrecompilePhase>>
                    entry;
                bool profile_derived { };
                std::shared_ptr<JitTranslationProfile> profile_for_stats;
                {
                    const std::lock_guard queue_lock {
                        precompile_queue_mutex_
                    };
                    entry = take_precompile_entry_locked(target, source);
                    if (!entry)
                        break;
                    profile_derived = entry->first.source ==
                                      JitPrecompileSource::DemandProfile;
                    profile_for_stats = translation_profile_;
                }
                owned_inflight_entries.insert(entry->first);
                ++processed;
                ++result.attempted;
                if (profile_derived && profile_for_stats) {
                    if (target == JitPrecompileTarget::NativeCode) {
                        profile_for_stats->note_profile_native_attempted();
                    } else {
                        profile_for_stats->note_profile_portable_attempted();
                    }
                }
                const auto precompile_entry = entry->first;
                const auto descriptor = precompile_entry.descriptor;
                JitExecutor::PrecompileDisposition disposition;
                try {
                    disposition = precompile_executor->precompile_descriptor(
                        descriptor, target, profile_derived,
                        precompile_entry.source == JitPrecompileSource::ExecutionDemand,
                        precompile_entry.source == JitPrecompileSource::HotOptimization);
                } catch (...) {
                    const auto cancelled = stop_requested();
                    const std::lock_guard queue_lock {
                        precompile_queue_mutex_
                    };
                    remove_inflight_entry_locked(precompile_entry);
                    owned_inflight_entries.erase(precompile_entry);
                    if (!cancelled) {
                        defer_inflight_entry_locked(precompile_entry,
                            DeferredPrecompileEntry {
                                entry->second, std::nullopt });
                    } else {
                        decrement_profile_queue_entries_locked(
                            precompile_entry);
                    }
                    update_memory_peaks_locked();
                    assert_queue_counter_invariants_locked();
                    if (cancelled) {
                        ++result.cancelled;
                    } else {
                        ++result.failed;
                    }
                    break;
                }
                const auto cancelled = stop_requested();
                {
                    const std::lock_guard queue_lock {
                        precompile_queue_mutex_
                    };
                    remove_inflight_entry_locked(precompile_entry);
                    owned_inflight_entries.erase(precompile_entry);
                    if (cancelled) {
                        // The block may have finished after the epoch changed.
                        // It belongs to the old work generation and must not be
                        // published into the replacement profile's sets.
                        decrement_profile_queue_entries_locked(
                            precompile_entry);
                    } else if (disposition ==
                               JitExecutor::PrecompileDisposition::Deferred) {
                        defer_inflight_entry_locked(precompile_entry,
                            DeferredPrecompileEntry {
                                entry->second, std::nullopt });
                    } else if (disposition ==
                               JitExecutor::PrecompileDisposition::CacheFull) {
                        defer_inflight_entry_locked(precompile_entry,
                            DeferredPrecompileEntry { entry->second,
                                execution_context_
                                    ->cache_invalidation_epoch() });
                    } else {
                        finish_inflight_entry_locked(precompile_entry,
                            precompile_disposition_completed(disposition));
                    }
                    if (!cancelled)
                        refill_profile_entries_locked(target);
                    update_memory_peaks_locked();
                    assert_queue_counter_invariants_locked();
                }
                if (cancelled) {
                    ++result.cancelled;
                    break;
                }
                if (profile_derived && profile_for_stats) {
                    const bool completed =
                        target == JitPrecompileTarget::NativeCode
                            ? disposition ==
                                      JitExecutor::PrecompileDisposition::
                                          NativeCompiled ||
                                  disposition ==
                                      JitExecutor::PrecompileDisposition::
                                          ArtifactImported ||
                                  disposition ==
                                      JitExecutor::PrecompileDisposition::
                                          ArtifactProbeHit ||
                                  disposition ==
                                      JitExecutor::PrecompileDisposition::
                                          SharedSlabHit
                            : disposition ==
                                      JitExecutor::PrecompileDisposition::
                                          PortableGenerated ||
                                  disposition ==
                                      JitExecutor::PrecompileDisposition::
                                          PortableArtifactHit;
                    if (completed) {
                        if (target == JitPrecompileTarget::NativeCode) {
                            profile_for_stats->note_profile_native_executed();
                        } else {
                            profile_for_stats->note_profile_portable_executed();
                            profile_for_stats
                                ->note_profile_portable_artifact_ready(
                                    descriptor);
                        }
                    }
                }
                switch (disposition) {
                case JitExecutor::PrecompileDisposition::NativeCompiled:
                    ++result.native_compiled;
                    break;
                case JitExecutor::PrecompileDisposition::PortableGenerated:
                    ++result.portable_generated;
                    break;
                case JitExecutor::PrecompileDisposition::PortableArtifactHit:
                    ++result.portable_artifact_hits;
                    break;
                case JitExecutor::PrecompileDisposition::ArtifactImported:
                    ++result.artifact_imported;
                    break;
                case JitExecutor::PrecompileDisposition::ArtifactProbeHit:
                    ++result.artifact_probe_hits;
                    break;
                case JitExecutor::PrecompileDisposition::SharedSlabHit:
                    ++result.shared_slab_hits;
                    break;
                case JitExecutor::PrecompileDisposition::Deferred:
                    ++result.deferred;
                    break;
                case JitExecutor::PrecompileDisposition::Unstable:
                    ++result.unstable;
                    break;
                case JitExecutor::PrecompileDisposition::CacheFull:
                    ++result.cache_full;
                    break;
                case JitExecutor::PrecompileDisposition::Failed:
                    ++result.failed;
                    break;
                }
                if (disposition ==
                    JitExecutor::PrecompileDisposition::CacheFull) {
                    break;
                }
            }
            cleanup();
            finish();
            result.elapsed_nanoseconds =
                static_cast<std::uint64_t>(std::max<std::int64_t>(
                    0, std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now() - started)
                           .count()));
            return result;
        } catch (...) {
            cleanup();
            finish();
            throw;
        }
    }

    void quiesce_tiered_compilation()
    {
        if (tiered_emission_)
            tiered_emission_->cancel();
        {
            const std::lock_guard lock{tiered_mutex_};
            if (tiered_task_ && !tiered_task_->finished()) {
                tiered_task_->cancel();
                tiered_service_->wake();
                tiered_task_->wait_finished();
            }
            tiered_task_.reset();
        }
    }

    void quiesce_precompilation()
    {
        quiesce_tiered_compilation();
        {
            const std::lock_guard queue_lock { precompile_queue_mutex_ };
            precompile_quiescing_ = true;
            // Quiesce is also the public image-reset boundary. Keep profile
            // recording independent, but do not let a later phase query
            // reconstruct cancelled prediction work from the frozen plan.
            // set_translation_profile() explicitly restores this setting for
            // the replacement image after quiescence completes.
            profile_precompile_enabled_ = false;
            update_memory_peaks_locked();
            if (++precompile_cancellation_generation_ == 0U)
                precompile_cancellation_generation_ = 1U;
            const auto profile_source =
                static_cast<std::size_t>(JitPrecompileSource::DemandProfile);
            const auto non_inflight_profile_entries =
                pending_precompile_entries_by_source_[profile_source] +
                deferred_precompile_entries_by_source_[profile_source];
            profile_queue_entries_ =
                non_inflight_profile_entries > profile_queue_entries_
                    ? 0U
                    : profile_queue_entries_ - non_inflight_profile_entries;
            for (auto& queue : pending_precompile_entries_)
                queue.clear();
            pending_precompile_phases_.clear();
            pending_precompile_entries_by_source_.fill(0U);
            deferred_precompile_entries_.clear();
            deferred_precompile_entries_by_source_.fill(0U);
            completed_precompile_entries_.clear();
            completed_precompile_lru_.clear();
            completed_precompile_entries_by_source_.fill(0U);
            cache_full_epoch_observed_.fill(std::nullopt);
            profile_location_cursors_.fill(0U);
            native_profile_scan_generation_ =
                current_completed_generation_locked();
            profile_queue_entries_by_target_.fill(0U);
            for (const auto& entry : inflight_precompile_entries_) {
                if (entry.source == JitPrecompileSource::DemandProfile) {
                    ++profile_queue_entries_by_target_[static_cast<std::size_t>(
                        entry.target)];
                }
            }
            assert_queue_counter_invariants_locked();
        }
        std::unique_lock queue_lock { precompile_queue_mutex_ };
        precompile_idle_.wait(
            queue_lock, [this] { return active_precompile_tasks_ == 0U; });
        inflight_precompile_entries_.clear();
        inflight_precompile_entries_by_source_.fill(0U);
        profile_queue_entries_ = 0U;
        profile_queue_entries_by_target_.fill(0U);
        profile_location_cursors_.fill(0U);
        native_profile_scan_generation_ = current_completed_generation_locked();
        assert_queue_counter_invariants_locked();
        update_memory_peaks_locked();
        precompile_quiescing_ = false;
    }

private:
    template <typename Container>
    [[nodiscard]] static std::size_t estimate_unordered_buckets(
        const Container& container) noexcept
    {
        return container.empty() ? 0U
                                 : container.bucket_count() * sizeof(void*);
    }

    template <typename Container>
    [[nodiscard]] static std::size_t estimate_unordered_nodes(
        const Container& container) noexcept
    {
        // libstdc++ and libc++ both allocate a link plus the value in each
        // node.  The extra pointer is deliberately conservative; this is an
        // explanatory estimate, never an assertion about allocator RSS.
        return container.size() *
               (sizeof(typename Container::value_type) + 2U * sizeof(void*));
    }

    template <typename T>
    [[nodiscard]] static std::size_t estimate_deque_blocks_for_count(
        std::size_t count) noexcept
    {
        if (count == 0U)
            return 0U;
        constexpr auto elements_per_block =
            std::size_t { 4096U } / (sizeof(T) == 0U ? 1U : sizeof(T));
        constexpr auto block_elements =
            elements_per_block == 0U ? std::size_t { 1U } : elements_per_block;
        const auto blocks = (count + block_elements - 1U) / block_elements;
        return blocks * block_elements * sizeof(T) +
               (blocks + 2U) * sizeof(void*);
    }

    template <typename Container>
    [[nodiscard]] static std::size_t estimate_unordered_buckets_for_count(
        const Container& container, std::size_t count) noexcept
    {
        if (count == 0U || container.size() == 0U)
            return 0U;
        const auto bytes = estimate_unordered_buckets(container);
        return (bytes * count + container.size() - 1U) / container.size();
    }

    template <typename Container>
    [[nodiscard]] static std::size_t estimate_unordered_nodes_for_count(
        std::size_t count) noexcept
    {
        return count *
               (sizeof(typename Container::value_type) + 2U * sizeof(void*));
    }

    [[nodiscard]] std::size_t profile_recorder_bytes() const noexcept
    {
        const auto allocated = std::count_if(executors_.begin(),
            executors_.end(), [](const auto& executor) {
                return executor->has_translation_profile_recorder();
            });
        return static_cast<std::size_t>(allocated) *
               sizeof(JitTranslationProfileRecorder);
    }

    void fill_memory_stats_locked(
        JitPrecompileMemoryStats& result) const noexcept
    {
        result.profile_recorder_bytes = profile_recorder_bytes();
        result.native_profile_prediction_bytes =
            (native_profile_locations_.capacity() +
                native_profile_recency_locations_.capacity()) *
            sizeof(std::uint64_t);
        result.native_preimport_tracker_bytes =
            native_preimport_tracker_
                ? jit_native_preimport_tracker_object_bytes
                : 0U;
        result.profile_queue_capacity_entries =
            profile_precompile_enabled_
                ? jit_profile_precompile_queue_entry_capacity
                : 0U;
        const auto sum = [](const auto& counts) {
            std::size_t total { };
            for (const auto count : counts)
                total += count;
            return total;
        };
        const auto& pending_by_source = pending_precompile_entries_by_source_;
        const auto& inflight_by_source = inflight_precompile_entries_by_source_;
        const auto& deferred_by_source = deferred_precompile_entries_by_source_;
        const auto& completed_by_source =
            completed_precompile_entries_by_source_;
        result.pending_entries = sum(pending_by_source);
        result.inflight_entries = sum(inflight_by_source);
        result.deferred_entries = sum(deferred_by_source);
        result.completed_entries = sum(completed_by_source);
        // The deque topology is intentionally estimated from O(1) logical
        // counts. A stats sample must never walk every pending node merely to
        // account for its blocks.
        result.queue_block_bytes =
            estimate_deque_blocks_for_count<PrecompileEntry>(
                result.pending_entries);
        result.queue_bucket_bytes =
            estimate_unordered_buckets(pending_precompile_phases_) +
            estimate_unordered_buckets(inflight_precompile_entries_) +
            estimate_unordered_buckets(deferred_precompile_entries_) +
            estimate_unordered_buckets(completed_precompile_entries_);
        result.queue_node_bytes =
            estimate_unordered_nodes(pending_precompile_phases_) +
            estimate_unordered_nodes(inflight_precompile_entries_) +
            estimate_unordered_nodes(deferred_precompile_entries_) +
            estimate_unordered_nodes(completed_precompile_entries_);
        result.estimated_queue_entry_bytes = result.queue_bucket_bytes +
                                             result.queue_node_bytes +
                                             result.queue_block_bytes;
        for (std::size_t source_index = 0;
            source_index < jit_precompile_source_count; ++source_index) {
            auto& source = result.by_source[source_index];
            source.pending_entries = pending_by_source[source_index];
            source.inflight_entries = inflight_by_source[source_index];
            source.deferred_entries = deferred_by_source[source_index];
            source.completed_entries = completed_by_source[source_index];
            source.queued_entries = source.pending_entries +
                                    source.inflight_entries +
                                    source.deferred_entries;
            source.queue_block_bytes =
                estimate_deque_blocks_for_count<PrecompileEntry>(
                    pending_by_source[source_index]);
            source.queue_bucket_bytes =
                estimate_unordered_buckets_for_count(pending_precompile_phases_,
                    pending_by_source[source_index]) +
                estimate_unordered_buckets_for_count(
                    inflight_precompile_entries_,
                    inflight_by_source[source_index]) +
                estimate_unordered_buckets_for_count(
                    deferred_precompile_entries_,
                    deferred_by_source[source_index]) +
                estimate_unordered_buckets_for_count(
                    completed_precompile_entries_,
                    completed_by_source[source_index]);
            source.queue_node_bytes =
                estimate_unordered_nodes_for_count<
                    decltype(pending_precompile_phases_)>(
                    pending_by_source[source_index]) +
                estimate_unordered_nodes_for_count<
                    decltype(inflight_precompile_entries_)>(
                    inflight_by_source[source_index]) +
                estimate_unordered_nodes_for_count<
                    decltype(deferred_precompile_entries_)>(
                    deferred_by_source[source_index]) +
                estimate_unordered_nodes_for_count<
                    decltype(completed_precompile_entries_)>(
                    completed_by_source[source_index]);
            source.estimated_queue_entry_bytes = source.queue_bucket_bytes +
                                                 source.queue_node_bytes +
                                                 source.queue_block_bytes;
        }
        const auto catalog_source =
            static_cast<std::size_t>(JitPrecompileSource::ExecutableCatalog);
        result.profile_queue_entries = profile_queue_entries_;
        result.catalog_queue_entries =
            result.by_source[catalog_source].queued_entries;
        for (const auto& source : result.by_source)
            result.generic_queue_entries += source.queued_entries;
#ifndef NDEBUG
        const auto profile_source =
            static_cast<std::size_t>(JitPrecompileSource::DemandProfile);
        assert(result.profile_queue_entries ==
               result.by_source[profile_source].queued_entries);
        assert(result.pending_entries == pending_precompile_phases_.size());
        assert(result.inflight_entries == inflight_precompile_entries_.size());
        assert(result.deferred_entries == deferred_precompile_entries_.size());
        assert(
            result.completed_entries == completed_precompile_entries_.size());
#endif
    }

    void update_memory_peaks_locked(
        const JitPrecompileMemoryStats& current) const noexcept
    {
        memory_peak_.profile_queue_entries_peak =
            std::max(memory_peak_.profile_queue_entries_peak,
                current.profile_queue_entries);
        memory_peak_.catalog_queue_entries_peak =
            std::max(memory_peak_.catalog_queue_entries_peak,
                current.catalog_queue_entries);
        memory_peak_.generic_queue_entries_peak =
            std::max(memory_peak_.generic_queue_entries_peak,
                current.generic_queue_entries);
        memory_peak_.pending_entries_peak = std::max(
            memory_peak_.pending_entries_peak, current.pending_entries);
        memory_peak_.inflight_entries_peak = std::max(
            memory_peak_.inflight_entries_peak, current.inflight_entries);
        memory_peak_.deferred_entries_peak = std::max(
            memory_peak_.deferred_entries_peak, current.deferred_entries);
        memory_peak_.completed_entries_peak = std::max(
            memory_peak_.completed_entries_peak, current.completed_entries);
        memory_peak_.estimated_queue_entry_bytes_peak =
            std::max(memory_peak_.estimated_queue_entry_bytes_peak,
                current.estimated_queue_entry_bytes);
        memory_peak_.queue_bucket_bytes_peak = std::max(
            memory_peak_.queue_bucket_bytes_peak, current.queue_bucket_bytes);
        memory_peak_.queue_node_bytes_peak = std::max(
            memory_peak_.queue_node_bytes_peak, current.queue_node_bytes);
        memory_peak_.queue_block_bytes_peak = std::max(
            memory_peak_.queue_block_bytes_peak, current.queue_block_bytes);
        memory_peak_.profile_recorder_bytes_peak =
            std::max(memory_peak_.profile_recorder_bytes_peak,
                current.profile_recorder_bytes);
        memory_peak_.native_profile_prediction_bytes_peak =
            std::max(memory_peak_.native_profile_prediction_bytes_peak,
                current.native_profile_prediction_bytes);
        memory_peak_.native_preimport_tracker_bytes_peak =
            std::max(memory_peak_.native_preimport_tracker_bytes_peak,
                current.native_preimport_tracker_bytes);
        for (std::size_t source_index = 0;
            source_index < jit_precompile_source_count; ++source_index) {
            const auto& now = current.by_source[source_index];
            auto& peak = memory_peak_.by_source[source_index];
            peak.queued_entries_peak =
                std::max(peak.queued_entries_peak, now.queued_entries);
            peak.pending_entries_peak =
                std::max(peak.pending_entries_peak, now.pending_entries);
            peak.inflight_entries_peak =
                std::max(peak.inflight_entries_peak, now.inflight_entries);
            peak.deferred_entries_peak =
                std::max(peak.deferred_entries_peak, now.deferred_entries);
            peak.completed_entries_peak =
                std::max(peak.completed_entries_peak, now.completed_entries);
            peak.estimated_queue_entry_bytes_peak =
                std::max(peak.estimated_queue_entry_bytes_peak,
                    now.estimated_queue_entry_bytes);
            peak.queue_bucket_bytes_peak =
                std::max(peak.queue_bucket_bytes_peak, now.queue_bucket_bytes);
            peak.queue_node_bytes_peak =
                std::max(peak.queue_node_bytes_peak, now.queue_node_bytes);
            peak.queue_block_bytes_peak =
                std::max(peak.queue_block_bytes_peak, now.queue_block_bytes);
        }
        memory_snapshot_.publish(current, memory_peak_);
    }

    void update_memory_peaks_locked() const noexcept
    {
        JitPrecompileMemoryStats current;
        fill_memory_stats_locked(current);
        update_memory_peaks_locked(current);
    }

    enum class PrecompileEnqueueResult : std::uint8_t {
        Existing,
        Inserted,
        Rejected,
    };

    static void decrement_counter_locked(std::size_t& counter) noexcept
    {
        assert(counter != 0U);
        if (counter != 0U)
            --counter;
    }

    void decrement_profile_queue_entries_locked(
        const PrecompileEntry& entry) noexcept
    {
        if (entry.source == JitPrecompileSource::DemandProfile) {
            decrement_counter_locked(profile_queue_entries_);
            decrement_counter_locked(
                profile_queue_entries_by_target_[static_cast<std::size_t>(
                    entry.target)]);
        }
    }

    [[nodiscard]] std::size_t pending_entry_count_locked() const noexcept
    {
        std::size_t result { };
        for (const auto& queue : pending_precompile_entries_)
            result += queue.size();
        return result;
    }

    void assert_queue_counter_invariants_locked() const noexcept
    {
#ifndef NDEBUG
        const auto pending = pending_entry_count_locked();
        const auto pending_by_source = [&] {
            std::size_t result { };
            for (const auto count : pending_precompile_entries_by_source_)
                result += count;
            return result;
        }();
        const auto inflight_by_source = [&] {
            std::size_t result { };
            for (const auto count : inflight_precompile_entries_by_source_)
                result += count;
            return result;
        }();
        const auto deferred_by_source = [&] {
            std::size_t result { };
            for (const auto count : deferred_precompile_entries_by_source_)
                result += count;
            return result;
        }();
        const auto completed_by_source = [&] {
            std::size_t result { };
            for (const auto count : completed_precompile_entries_by_source_)
                result += count;
            return result;
        }();
        assert(pending == pending_precompile_phases_.size());
        assert(pending == pending_by_source);
        assert(inflight_by_source == inflight_precompile_entries_.size());
        assert(deferred_by_source == deferred_precompile_entries_.size());
        assert(completed_by_source == completed_precompile_entries_.size());
        assert(
            profile_queue_entries_ ==
            pending_precompile_entries_by_source_[static_cast<std::size_t>(
                JitPrecompileSource::DemandProfile)] +
                inflight_precompile_entries_by_source_[static_cast<std::size_t>(
                    JitPrecompileSource::DemandProfile)] +
                deferred_precompile_entries_by_source_[static_cast<std::size_t>(
                    JitPrecompileSource::DemandProfile)]);
        std::size_t profile_entries_by_target { };
        for (const auto count : profile_queue_entries_by_target_) {
            assert(count <= jit_profile_precompile_target_queue_entry_capacity);
            profile_entries_by_target += count;
        }
        assert(profile_entries_by_target == profile_queue_entries_);
#endif
    }

    [[nodiscard]] CompletedPrecompileEntry
    current_completed_generation_locked() const noexcept
    {
        return CompletedPrecompileEntry {
            execution_context_->cache_invalidation_epoch(),
            execution_context_->cache_clear_epoch(),
            execution_context_->observed_slab_generation(), profile_generation_
        };
    }

    void remove_completed_entry_locked(const PrecompileEntry& entry) noexcept
    {
        const auto found = completed_precompile_entries_.find(entry);
        if (found == completed_precompile_entries_.end())
            return;
        decrement_counter_locked(
            completed_precompile_entries_by_source_[static_cast<std::size_t>(
                entry.source)]);
        completed_precompile_entries_.erase(found);
        std::erase(completed_precompile_lru_, entry);
    }

    [[nodiscard]] bool completed_entry_is_current_locked(
        const PrecompileEntry& entry) noexcept
    {
        const auto found = completed_precompile_entries_.find(entry);
        if (found == completed_precompile_entries_.end())
            return false;
        const auto current = current_completed_generation_locked();
        if (found->second.cache_invalidation_epoch ==
                current.cache_invalidation_epoch &&
            found->second.slab_generation == current.slab_generation &&
            found->second.profile_generation == current.profile_generation) {
            return true;
        }
        remove_completed_entry_locked(entry);
        return false;
    }

    void record_completed_entry_locked(const PrecompileEntry& entry) noexcept
    {
        if (completed_precompile_entries_.contains(entry)) {
            remove_completed_entry_locked(entry);
        }
        while (completed_precompile_entries_.size() >=
                   jit_completed_precompile_entry_capacity &&
               !completed_precompile_lru_.empty()) {
            remove_completed_entry_locked(completed_precompile_lru_.front());
        }
        completed_precompile_entries_.insert_or_assign(
            entry, current_completed_generation_locked());
        completed_precompile_lru_.push_back(entry);
        ++completed_precompile_entries_by_source_[static_cast<std::size_t>(
            entry.source)];
    }

    void move_deferred_to_pending_locked(
        const PrecompileEntry& entry, JitPrecompilePhase phase) noexcept
    {
        pending_precompile_phases_.emplace(entry, phase);
        pending_precompile_entries_[phase_index(phase)].push_back(entry);
        decrement_counter_locked(
            deferred_precompile_entries_by_source_[static_cast<std::size_t>(
                entry.source)]);
        ++pending_precompile_entries_by_source_[static_cast<std::size_t>(
            entry.source)];
    }

    void promote_retryable_deferred_entries_locked(
        JitPrecompileSource source) noexcept
    {
        for (auto iterator = deferred_precompile_entries_.begin();
            iterator != deferred_precompile_entries_.end();) {
            if (iterator->first.source != source ||
                iterator->second.cache_full_invalidation_epoch) {
                ++iterator;
                continue;
            }
            const auto entry = iterator->first;
            const auto phase = iterator->second.phase;
            move_deferred_to_pending_locked(entry, phase);
            iterator = deferred_precompile_entries_.erase(iterator);
        }
    }

    void remove_inflight_entry_locked(const PrecompileEntry& entry) noexcept
    {
        if (inflight_precompile_entries_.erase(entry) == 0U)
            return;
        decrement_counter_locked(
            inflight_precompile_entries_by_source_[static_cast<std::size_t>(
                entry.source)]);
    }

    void defer_inflight_entry_locked(
        const PrecompileEntry& entry, DeferredPrecompileEntry deferred) noexcept
    {
        remove_inflight_entry_locked(entry);
        const auto [iterator, inserted] =
            deferred_precompile_entries_.insert_or_assign(entry, deferred);
        static_cast<void>(iterator);
        if (inserted) {
            ++deferred_precompile_entries_by_source_[static_cast<std::size_t>(
                entry.source)];
        }
    }

    void finish_inflight_entry_locked(
        const PrecompileEntry& entry, bool completed) noexcept
    {
        remove_inflight_entry_locked(entry);
        if (completed)
            record_completed_entry_locked(entry);
        decrement_profile_queue_entries_locked(entry);
    }

    static bool precompile_disposition_completed(
        JitExecutor::PrecompileDisposition disposition) noexcept
    {
        switch (disposition) {
        case JitExecutor::PrecompileDisposition::NativeCompiled:
        case JitExecutor::PrecompileDisposition::PortableGenerated:
        case JitExecutor::PrecompileDisposition::PortableArtifactHit:
        case JitExecutor::PrecompileDisposition::ArtifactImported:
        case JitExecutor::PrecompileDisposition::ArtifactProbeHit:
        case JitExecutor::PrecompileDisposition::SharedSlabHit:
            return true;
        case JitExecutor::PrecompileDisposition::Deferred:
        case JitExecutor::PrecompileDisposition::Unstable:
        case JitExecutor::PrecompileDisposition::CacheFull:
        case JitExecutor::PrecompileDisposition::Failed:
            return false;
        }
        return false;
    }

    [[nodiscard]] std::size_t active_precompile_entries_for_source_locked(
        JitPrecompileSource source) const noexcept
    {
        const auto source_index = static_cast<std::size_t>(source);
        return pending_precompile_entries_by_source_[source_index] +
               inflight_precompile_entries_by_source_[source_index] +
               deferred_precompile_entries_by_source_[source_index];
    }

    [[nodiscard]] static constexpr std::size_t
    active_precompile_source_capacity(JitPrecompileSource source) noexcept
    {
        switch (source) {
        case JitPrecompileSource::DemandProfile:
            return jit_profile_precompile_queue_entry_capacity;
        case JitPrecompileSource::ExecutableCatalog:
            return jit_catalog_precompile_queue_entry_capacity;
        case JitPrecompileSource::ExecutionDemand:
        case JitPrecompileSource::HotOptimization:
            return 64;
        case JitPrecompileSource::Other:
            return jit_translation_profile_maximum_locations *
                   jit_precompile_target_count;
        }
        return 0U;
    }

    static constexpr std::size_t phase_index(JitPrecompilePhase phase)
    {
        return static_cast<std::size_t>(phase);
    }

    [[nodiscard]] PrecompileEnqueueResult enqueue_precompile_entry_locked(
        PrecompileEntry entry, JitPrecompilePhase phase,
        bool revive_deferred = true)
    {
        bool was_deferred = false;
        if (const auto deferred = deferred_precompile_entries_.find(entry);
            deferred != deferred_precompile_entries_.end()) {
            if (!revive_deferred) {
                assert_queue_counter_invariants_locked();
                return PrecompileEnqueueResult::Existing;
            }
            was_deferred = true;
            if (phase_index(deferred->second.phase) < phase_index(phase)) {
                phase = deferred->second.phase;
            }
            deferred_precompile_entries_.erase(deferred);
            decrement_counter_locked(
                deferred_precompile_entries_by_source_[static_cast<std::size_t>(
                    entry.source)]);
        }
        if (entry.descriptor == 0 || completed_entry_is_current_locked(entry) ||
            inflight_precompile_entries_.contains(entry)) {
            assert_queue_counter_invariants_locked();
            return PrecompileEnqueueResult::Existing;
        }
        if (const auto pending = pending_precompile_phases_.find(entry);
            pending != pending_precompile_phases_.end()) {
            if (phase_index(phase) < phase_index(pending->second)) {
                pending->second = phase;
                for (auto& queue : pending_precompile_entries_)
                    std::erase(queue, entry);
                pending_precompile_entries_[phase_index(phase)].push_back(
                    entry);
            }
            assert_queue_counter_invariants_locked();
            return PrecompileEnqueueResult::Existing;
        }
        if (!was_deferred &&
            active_precompile_entries_for_source_locked(entry.source) >=
                active_precompile_source_capacity(entry.source)) {
            assert_queue_counter_invariants_locked();
            return PrecompileEnqueueResult::Rejected;
        }
        pending_precompile_phases_.emplace(entry, phase);
        pending_precompile_entries_[phase_index(phase)].push_back(entry);
        ++pending_precompile_entries_by_source_[static_cast<std::size_t>(
            entry.source)];
        if (entry.source == JitPrecompileSource::DemandProfile) {
            if (!was_deferred) {
                ++profile_queue_entries_;
                ++profile_queue_entries_by_target_[static_cast<std::size_t>(
                    entry.target)];
            }
            if (!was_deferred && translation_profile_) {
                if (entry.target == JitPrecompileTarget::NativeCode) {
                    translation_profile_->note_profile_native_enqueued();
                } else {
                    translation_profile_->note_profile_enqueued_portable();
                }
            }
        }
        update_memory_peaks_locked();
        assert_queue_counter_invariants_locked();
        return PrecompileEnqueueResult::Inserted;
    }

    void synchronize_native_profile_generation_locked() noexcept
    {
        if (!profile_precompile_enabled_ || native_profile_locations_.empty())
            return;
        const auto current = current_completed_generation_locked();
        if (native_profile_scan_generation_.cache_clear_epoch ==
                current.cache_clear_epoch &&
            native_profile_scan_generation_.slab_generation ==
                current.slab_generation &&
            native_profile_scan_generation_.profile_generation ==
                current.profile_generation) {
            return;
        }
        if (native_profile_scan_generation_.cache_clear_epoch ==
                current.cache_clear_epoch &&
            native_profile_scan_generation_.profile_generation ==
                current.profile_generation &&
            native_profile_scan_generation_.slab_generation == 0U &&
            current.slab_generation != 0U) {
            // A profile can be installed before any executor has constructed
            // the shared slab. Its first published generation establishes the
            // baseline; it does not retire blocks and must not rewind a plan
            // that another prediction lane is already consuming.
            native_profile_scan_generation_.slab_generation =
                current.slab_generation;
            native_profile_scan_generation_.cache_invalidation_epoch =
                current.cache_invalidation_epoch;
            return;
        }
        if (native_profile_scan_generation_.cache_clear_epoch ==
                current.cache_clear_epoch &&
            native_profile_scan_generation_.profile_generation ==
                current.profile_generation &&
            native_profile_scan_generation_.slab_generation != 0U &&
            current.slab_generation != 0U) {
            // The image and its explicit-clear epoch did not change, so only
            // Dynarmic's linear slab capacity could have advanced the native
            // generation. Replaying the complete prediction into the empty
            // slab would immediately consume its demand reserve and can form
            // a clear/replay/retranslate loop. The currently executing Guest
            // is already repopulating its real working set; retire optional
            // prediction for this image generation and train the next launch.
            profile_location_cursors_[static_cast<std::size_t>(
                JitPrecompileTarget::NativeCode)] =
                native_profile_locations_.size();
            native_profile_scan_generation_ = current;
            native_profile_recency_cursor_ =
                native_profile_recency_locations_.size();
            native_profile_recency_epoch_ = current.cache_invalidation_epoch;
            native_profile_recency_active_ = false;
            return;
        }
        profile_location_cursors_[static_cast<std::size_t>(
            JitPrecompileTarget::NativeCode)] = 0U;
        native_profile_scan_generation_ = current;
        native_profile_recency_cursor_ = 0U;
        native_profile_recency_epoch_ = current.cache_invalidation_epoch;
        native_profile_recency_active_ = false;
    }

    void refill_profile_entries_locked(JitPrecompileTarget target)
    {
        if (target == JitPrecompileTarget::NativeCode) {
            if constexpr (!JitBackendCapabilities::shared_native_cache)
                return;
            synchronize_native_profile_generation_locked();
        }
        const auto profile = translation_profile_;
        const auto target_index = static_cast<std::size_t>(target);
        if (!profile_precompile_enabled_ || !profile ||
            profile_queue_entries_by_target_[target_index] >=
                jit_profile_precompile_target_queue_entry_capacity) {
            return;
        }
        auto& profile_location_cursor = profile_location_cursors_[target_index];
        const auto available_entries =
            jit_profile_precompile_target_queue_entry_capacity -
            profile_queue_entries_by_target_[target_index];
        std::vector<std::uint64_t> locations;
        std::size_t next_cursor { };
        if (target == JitPrecompileTarget::NativeCode) {
            if (native_profile_recency_active_) {
                const auto limit =
                    std::min(native_profile_recency_locations_.size(),
                        jit_profile_recency_recovery_location_capacity);
                const auto start =
                    std::min(native_profile_recency_cursor_, limit);
                const auto count =
                    std::min(std::min(jit_profile_precompile_batch_size,
                                 available_entries),
                        limit - start);
                locations.reserve(count);
                for (std::size_t index = 0; index < count; ++index) {
                    locations.push_back(
                        native_profile_recency_locations_[start + index]);
                }
                native_profile_recency_cursor_ = start + count;
                if (native_profile_recency_cursor_ >= limit)
                    native_profile_recency_active_ = false;
                next_cursor = profile_location_cursor;
            } else {
                const auto start = std::min(
                    profile_location_cursor, native_profile_locations_.size());
                const auto count =
                    std::min(std::min(jit_profile_precompile_batch_size,
                                 available_entries),
                        native_profile_locations_.size() - start);
                locations.reserve(count);
                for (std::size_t index = 0; index < count; ++index) {
                    locations.push_back(
                        native_profile_locations_[start + index]);
                }
                next_cursor = start + count;
            }
        } else if (translation_profile_phase_ ==
                   JitPrecompilePhase::InteractiveActivation) {
            // A live foreground transition can begin only after dyld has
            // published its shared-cache mappings. Consume the learned
            // activation prefix so independent Portable workers run ahead of
            // demand, rather than starting at the recent interaction tail
            // used for offline maintenance. This path remains useful even
            // when the native slab has no speculative capacity.
            auto snapshot = profile->snapshot_range(profile_location_cursor,
                std::min(jit_profile_precompile_batch_size,
                    available_entries));
            locations = std::move(snapshot.first);
            next_cursor = snapshot.second;
        } else {
            auto& observed_revision = observed_profile_revisions_[target_index];
            const auto profile_revision = profile->revision();
            if (observed_revision != profile_revision) {
                // Portable persistence follows the live recency set. Native
                // prediction above deliberately remains frozen to the prior
                // process image.
                profile_location_cursor = 0U;
                observed_revision = profile_revision;
            }
            if (profile_location_cursor > profile->storage_size())
                profile_location_cursor = 0U;
            auto snapshot = profile->snapshot_recent_missing_portable_range(
                profile_location_cursor,
                std::min(jit_profile_precompile_batch_size, available_entries));
            locations = std::move(snapshot.first);
            next_cursor = snapshot.second;
        }
        profile_location_cursor = next_cursor;
        for (const auto location : locations) {
            if (location == 0U)
                continue;
            if (enqueue_precompile_entry_locked(
                    PrecompileEntry {
                        location, target, JitPrecompileSource::DemandProfile },
                    translation_profile_phase_,
                    false) == PrecompileEnqueueResult::Rejected) {
                break;
            }
        }
    }

    void promote_cache_full_entries_locked(
        std::optional<JitPrecompileSource> source = std::nullopt)
    {
        // Readmission policy is deliberately bounded: ordinary Deferred work
        // returns only on an explicit profile refresh or re-add, while
        // CacheFull work returns only after a newer cache-invalidation epoch
        // and the next scheduler phase query. Profile/image switches instead
        // quiesce, cancel the old generation, and discard its queues.
        if (deferred_precompile_entries_.empty())
            return;
        const auto current_epoch =
            execution_context_->cache_invalidation_epoch();
        const auto promote_source = [&](JitPrecompileSource selected_source) {
            const auto source_index = static_cast<std::size_t>(selected_source);
            auto& observed_epoch = cache_full_epoch_observed_[source_index];
            const auto relevant =
                std::find_if(deferred_precompile_entries_.begin(),
                    deferred_precompile_entries_.end(),
                    [selected_source](const auto& entry) {
                        return entry.first.source == selected_source;
                    });
            if (relevant == deferred_precompile_entries_.end() ||
                (observed_epoch && *observed_epoch == current_epoch)) {
                return;
            }
            observed_epoch = current_epoch;
            for (auto iterator = deferred_precompile_entries_.begin();
                iterator != deferred_precompile_entries_.end();) {
                if (iterator->first.source != selected_source ||
                    !iterator->second.cache_full_invalidation_epoch ||
                    *iterator->second.cache_full_invalidation_epoch ==
                        current_epoch) {
                    ++iterator;
                    continue;
                }
                const auto entry = iterator->first;
                const auto phase = iterator->second.phase;
                move_deferred_to_pending_locked(entry, phase);
                iterator = deferred_precompile_entries_.erase(iterator);
            }
        };
        if (source) {
            promote_source(*source);
        } else {
            for (std::size_t source_index = 0;
                source_index < jit_precompile_source_count; ++source_index) {
                promote_source(static_cast<JitPrecompileSource>(source_index));
            }
        }
        update_memory_peaks_locked();
        assert_queue_counter_invariants_locked();
    }

    [[nodiscard]] std::optional<JitPrecompilePhase>
    next_precompile_phase_locked(JitPrecompileTarget target,
        std::optional<JitPrecompileSource> source = std::nullopt)
    {
        if (source && *source == JitPrecompileSource::DemandProfile &&
            !translation_profile_) {
            return std::nullopt;
        }
        promote_cache_full_entries_locked(source);
        if (!source || *source == JitPrecompileSource::DemandProfile)
            refill_profile_entries_locked(target);
        for (std::size_t index = 0; index < pending_precompile_entries_.size();
            ++index) {
            auto& queue = pending_precompile_entries_[index];
            for (auto iterator = queue.begin(); iterator != queue.end();) {
                const auto entry = *iterator;
                const auto pending = pending_precompile_phases_.find(entry);
                if (pending == pending_precompile_phases_.end() ||
                    phase_index(pending->second) != index) {
                    iterator = queue.erase(iterator);
                    continue;
                }
                if (entry.target == target &&
                    (!source || entry.source == *source)) {
                    return pending->second;
                }
                ++iterator;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<std::pair<PrecompileEntry, JitPrecompilePhase>>
    take_precompile_entry_locked(JitPrecompileTarget target,
        std::optional<JitPrecompileSource> source = std::nullopt)
    {
        const auto phase = next_precompile_phase_locked(target, source);
        if (!phase)
            return std::nullopt;
        auto& queue = pending_precompile_entries_[phase_index(*phase)];
        for (auto iterator = queue.begin(); iterator != queue.end();) {
            const auto entry = *iterator;
            const auto pending = pending_precompile_phases_.find(entry);
            if (pending == pending_precompile_phases_.end() ||
                phase_index(pending->second) != phase_index(*phase)) {
                iterator = queue.erase(iterator);
                continue;
            }
            if (entry.target != target || (source && entry.source != *source)) {
                ++iterator;
                continue;
            }
            queue.erase(iterator);
            pending_precompile_phases_.erase(entry);
            decrement_counter_locked(
                pending_precompile_entries_by_source_[static_cast<std::size_t>(
                    entry.source)]);
            inflight_precompile_entries_.insert(entry);
            ++inflight_precompile_entries_by_source_[static_cast<std::size_t>(
                entry.source)];
            update_memory_peaks_locked();
            assert_queue_counter_invariants_locked();
            return std::pair { entry, *phase };
        }
        return std::nullopt;
    }

    std::shared_ptr<JitTieredExecution> tiered_service_;
    std::unique_ptr<JitEmissionQueue> tiered_emission_;
    JitHotBlockPolicy hot_blocks_;
    std::vector<std::unique_ptr<IndependentCpuExecutor>> tiered_executors_;
    std::vector<std::unique_ptr<std::mutex>> tiered_run_mutexes_;
    std::mutex tiered_mutex_;
    std::shared_ptr<HostWorkToken> tiered_task_;
    AddressSpace& memory_;
    std::shared_ptr<ExecutionContext> execution_context_;
    std::shared_ptr<JitNativePreimportTracker> native_preimport_tracker_;
    Dynarmic::ExclusiveMonitor& monitor_;
    const ArmCpuModel& cpu_model_;
    const JitCompilationMode compilation_mode_;
    std::shared_ptr<JitArtifactStore> artifact_store_;
    std::size_t code_cache_size_ { 64U * 1024U * 1024U };
    std::uint64_t retired_native_storage_generations_ { };
    std::atomic<bool> execution_started_ { false };
    std::vector<std::unique_ptr<IndependentSlot>> independent_executors_;
    std::vector<std::unique_ptr<JitExecutor>> executors_;
    std::vector<std::unique_ptr<JitExecutor>> precompile_executors_;
    std::vector<bool> precompile_executor_busy_;
    std::array<std::deque<PrecompileEntry>, jit_precompile_phase_count>
        pending_precompile_entries_;
    std::unordered_map<PrecompileEntry, JitPrecompilePhase, PrecompileEntryHash>
        pending_precompile_phases_;
    std::unordered_set<PrecompileEntry, PrecompileEntryHash>
        inflight_precompile_entries_;
    std::unordered_map<PrecompileEntry, DeferredPrecompileEntry,
        PrecompileEntryHash>
        deferred_precompile_entries_;
    std::unordered_map<PrecompileEntry, CompletedPrecompileEntry,
        PrecompileEntryHash>
        completed_precompile_entries_;
    std::deque<PrecompileEntry> completed_precompile_lru_;
    std::shared_ptr<JitTranslationProfile> translation_profile_;
    std::vector<std::uint64_t> native_profile_locations_;
    std::vector<std::uint64_t> native_profile_recency_locations_;
    CompletedPrecompileEntry native_profile_scan_generation_ { };
    std::size_t native_profile_recency_cursor_ { };
    std::uint64_t native_profile_recency_epoch_ { };
    bool native_profile_recency_active_ { };
    JitPrecompilePhase translation_profile_phase_ {
        JitPrecompilePhase::Opportunistic
    };
    bool profile_precompile_enabled_ { };
    std::array<std::size_t, jit_precompile_target_count>
        profile_location_cursors_ { };
    std::array<std::uint64_t, jit_precompile_target_count>
        observed_profile_revisions_ { };
    std::size_t profile_queue_entries_ { };
    std::array<std::size_t, jit_precompile_target_count>
        profile_queue_entries_by_target_ { };
    std::array<std::size_t, jit_precompile_source_count>
        pending_precompile_entries_by_source_ { };
    std::array<std::size_t, jit_precompile_source_count>
        inflight_precompile_entries_by_source_ { };
    std::array<std::size_t, jit_precompile_source_count>
        deferred_precompile_entries_by_source_ { };
    std::array<std::size_t, jit_precompile_source_count>
        completed_precompile_entries_by_source_ { };
    std::array<std::optional<std::uint64_t>, jit_precompile_source_count>
        cache_full_epoch_observed_ { };
    std::uint64_t profile_generation_ { };
    bool precompile_quiescing_ { };
    std::uint64_t precompile_cancellation_generation_ { 1 };
    std::uint64_t active_precompile_tasks_ { };
    std::condition_variable precompile_idle_;
    mutable std::mutex precompile_queue_mutex_;
    mutable JitPrecompileMemoryStats memory_peak_ { };
    mutable AtomicJitPrecompileMemorySnapshot memory_snapshot_ { };
};

// A CPU object can be reset for a new thread or recycled at the same address.
static std::uint64_t next_execution_incarnation()
{
    static std::atomic<std::uint64_t> next { 1 };
    return next.fetch_add(1, std::memory_order_relaxed);
}

Cpu::Cpu(std::size_t processor_id, AddressSpace& memory,
    Dynarmic::ExclusiveMonitor& monitor)
    : Cpu { processor_id, std::make_shared<CpuExecutionPool>(memory, monitor, 1,
                              processor_id, default_arm_cpu_model(), nullptr) }
{
}

Cpu::Cpu(
    std::size_t processor_id, std::shared_ptr<CpuExecutionPool> execution_pool)
    : processor_id_ { processor_id }
    , execution_pool_ { std::move(execution_pool) }
    , execution_incarnation_ { next_execution_incarnation() }
{
}

Cpu::~Cpu() = default;

ArmArchitectureVersion Cpu::architecture() const noexcept
{
    return execution_pool_->architecture();
}

namespace {
    template <class Run> CpuRunResult run_with_file_faults(Run&& run)
    {
        FilePageFaultScope faults;
        auto result = run();
        if (faults.pending()) {
            result.file_page_fault = faults.pending();
            result.fault.reset();
            result.svc.reset();
            result.reason = Dynarmic::HaltReason::UserDefined5;
        }
        return result;
    }
}

CpuRunResult Cpu::run(std::uint64_t ticks, std::size_t execution_slot)
{
    if (!execution_pool_) {
        throw std::logic_error { "CPU execution resources have been released" };
    }
    return run_with_file_faults([&] {
        return execution_pool_->run(*this, ticks, execution_slot, false, false);
    });
}

CpuRunResult Cpu::run_cooperatively(
    std::uint64_t ticks, std::size_t execution_slot)
{
    if (!execution_pool_) {
        throw std::logic_error { "CPU execution resources have been released" };
    }
    return run_with_file_faults([&] {
        return execution_pool_->run(*this, ticks, execution_slot, false, true);
    });
}

CpuRunResult Cpu::run_cooperatively(std::uint64_t ticks,
    std::chrono::nanoseconds host_slice_budget, std::size_t execution_slot)
{
    if (!execution_pool_) {
        throw std::logic_error { "CPU execution resources have been released" };
    }
    std::optional<execution::GuestCooperationScope> input_scope;
    if (serial_input)
        input_scope.emplace(serial_input->signal, serial_input->observed);
    return run_with_file_faults([&] {
        return execution_pool_->run(
            *this, ticks, execution_slot, false, true, host_slice_budget);
    });
}

CpuRunResult Cpu::step(std::size_t execution_slot)
{
    if (!execution_pool_) {
        throw std::logic_error { "CPU execution resources have been released" };
    }
    return run_with_file_faults([&] {
        return execution_pool_->run(*this, 1, execution_slot, true, false);
    });
}

void Cpu::reset()
{
    state_ = { };
    independent_thread_incarnation_ = 0;
    last_native_execution_slot_.reset();
    last_scheduled_processor_.reset();
    execution_incarnation_ = next_execution_incarnation();
    if (active_executor_) {
        active_executor_->reset_live_state();
    }
}
void Cpu::clear_cache()
{
    if (execution_pool_) {
        execution_pool_->clear_cache();
    }
}
void Cpu::invalidate_cache_range(std::uint32_t address, std::size_t length)
{
    if (execution_pool_) {
        execution_pool_->invalidate_cache_range(address, length);
    }
}
void Cpu::invalidate_cache_ranges(
    std::span<const CacheInvalidationRange> ranges)
{
    if (execution_pool_) {
        execution_pool_->invalidate_cache_ranges(ranges);
    }
}
void Cpu::raise_memory_fault(
    std::uint32_t address, std::size_t size, MemoryPermission access)
{
    if (active_independent_executor_) {
        active_independent_executor_->raise_memory_fault(address, size, access);
        return;
    }
    if (active_executor_) {
        active_executor_->raise_memory_fault(address, size, access);
        return;
    }
    // A deferred SVC is dispatched after the executor has returned, so there
    // is no Dynarmic callback object available to carry MemoryFault. Preserve
    // the scheduler-visible fatal boundary in that case.
    halt(Dynarmic::HaltReason::UserDefined4);
}
void Cpu::complete_file_page_fault(const FilePageFault& fault)
{
    fault.read->commit();
    if (fault.access == MemoryPermission::Execute) {
        // A Thumb-32 decode can cache a failed block just before the
        // missing trailing halfword. Retire that prefix before retrying.
        const auto overlap = std::min(fault.address, std::uint32_t { 2 });
        invalidate_cache_range(fault.address - overlap, fault.size + overlap);
    }
    clear_halt();
}
void Cpu::clear_halt()
{
    requested_halt_reason_ = { };
    if (active_independent_executor_)
        active_independent_executor_->clear_halt();
    if (active_executor_) {
        active_executor_->clear_halt();
    }
}
void Cpu::halt(Dynarmic::HaltReason reason)
{
    requested_halt_reason_ = requested_halt_reason_ | reason;
    if (active_independent_executor_)
        active_independent_executor_->halt(reason);
    if (active_executor_) {
        active_executor_->halt(reason);
    }
}

void Cpu::request_guest_preemption()
{
    performance_counters().record_scheduler_preemption_request();
    const bool coalesced = Dynarmic::Has(requested_halt_reason_,
                               Dynarmic::HaltReason::UserDefined2) ||
                           (active_executor_ != nullptr &&
                               active_executor_->guest_preemption_requested());
    if (coalesced) {
        performance_counters().record_scheduler_preemption_coalesced();
    }
    requested_halt_reason_ =
        requested_halt_reason_ | Dynarmic::HaltReason::UserDefined2;
    if (active_independent_executor_)
        active_independent_executor_->request_guest_preemption();
    if (active_executor_) {
        active_executor_->request_guest_preemption();
    }
}

void Cpu::request_host_checkpoint() noexcept
{
    if (active_independent_executor_)
        active_independent_executor_->request_host_checkpoint();
    if (active_executor_)
        active_executor_->request_host_checkpoint();
}

std::uint64_t Cpu::active_ticks_consumed() const noexcept
{
    return active_executor_ ? active_executor_->ticks_consumed() : 0U;
}

Dynarmic::HaltReason Cpu::consume_requested_halt_reason()
{
    const auto reason = requested_halt_reason_;
    requested_halt_reason_ = { };
    if (Dynarmic::Has(reason, Dynarmic::HaltReason::UserDefined2)) {
        performance_counters().record_scheduler_preemption_deferred_consume();
    }
    return reason;
}

std::array<std::uint32_t, 16>& Cpu::registers()
{
    return active_executor_ ? active_executor_->registers() : state_.registers;
}
const std::array<std::uint32_t, 16>& Cpu::registers() const
{
    return active_executor_ ? active_executor_->registers() : state_.registers;
}
std::uint32_t Cpu::cpsr() const
{
    return active_executor_ ? active_executor_->cpsr() : state_.cpsr;
}
void Cpu::set_cpsr(std::uint32_t value)
{
    if (active_executor_) {
        active_executor_->set_cpsr(value);
    } else {
        state_.cpsr = value;
    }
}
std::array<std::uint32_t, 64>& Cpu::extension_registers()
{
    return active_executor_ ? active_executor_->extension_registers()
                            : state_.extension_registers;
}
const std::array<std::uint32_t, 64>& Cpu::extension_registers() const
{
    return active_executor_ ? active_executor_->extension_registers()
                            : state_.extension_registers;
}
std::uint32_t Cpu::fpscr() const
{
    return active_executor_ ? active_executor_->fpscr() : state_.fpscr;
}
void Cpu::set_fpscr(std::uint32_t value)
{
    if (active_executor_) {
        active_executor_->set_fpscr(value);
    } else {
        state_.fpscr = value;
    }
}
std::optional<std::uint32_t> Cpu::cthread_self() const
{
    return state_.cthread_self;
}
void Cpu::set_cthread_self(std::optional<std::uint32_t> value)
{
    state_.cthread_self = value;
    if (active_executor_) {
        active_executor_->set_thread_pointer(value.value_or(0));
    }
}
CpuThreadState Cpu::capture_thread_state() const
{
    auto state = state_;
    state.registers = registers();
    state.extension_registers = extension_registers();
    state.cpsr = cpsr();
    state.fpscr = fpscr();
    return state;
}
void Cpu::restore_thread_state(CpuThreadState state)
{
    state_ = std::move(state);
    // Register accessors also update a currently bound backend. System and
    // abort registers live in Cpu regardless of the selected executor.
    registers() = state_.registers;
    extension_registers() = state_.extension_registers;
    set_cpsr(state_.cpsr);
    set_fpscr(state_.fpscr);
    if (active_executor_) {
        active_executor_->set_thread_pointer(state_.cthread_self.value_or(0));
    }
}
void Cpu::set_svc_handler(SvcHandler handler)
{
    svc_handler_ = std::move(handler);
}
void Cpu::set_parallel_svc_handler(ParallelSvcCallback handler) noexcept
{
    parallel_svc_handler_ = handler;
}
void Cpu::set_svc_dispatch_mode(SvcDispatchMode mode)
{
    svc_dispatch_mode_ = mode;
}
void Cpu::set_memory_write_watchpoint(
    std::uint32_t address, MemoryWriteHandler handler)
{
    if (handler && execution_pool_) {
        execution_pool_->disable_jit_page_table();
    }
    memory_write_watch_address_ = address;
    memory_write_handler_ = std::move(handler);
}
void Cpu::set_debug_breakpoints_enabled(bool enabled)
{
    if (enabled && execution_pool_)
        execution_pool_->disable_immutable_execution();
    debug_breakpoints_enabled_ = enabled;
}
void Cpu::set_translation_profile(
    std::shared_ptr<JitTranslationProfile> profile, bool record,
    bool precompile)
{
    if (execution_pool_) {
        execution_pool_->set_translation_profile(std::move(profile),
            JitPrecompilePhase::Opportunistic, record, precompile);
    }
}
void Cpu::clear_exclusive_state(std::size_t execution_slot)
{
    if (!execution_pool_) {
        return;
    }
    // The pool clears the local state and its corresponding monitor entry.
    execution_pool_->clear_exclusive_state(execution_slot);
}

CpuCluster::CpuCluster(std::size_t processor_count, AddressSpace& memory)
    : CpuCluster { processor_count, processor_count, memory }
{
}

CpuCluster::CpuCluster(std::size_t initial_processor_count,
    std::size_t maximum_processor_count, AddressSpace& memory)
    : CpuCluster { initial_processor_count, maximum_processor_count, memory,
        false }
{
}

CpuCluster::CpuCluster(std::size_t initial_processor_count,
    std::size_t maximum_processor_count, AddressSpace& memory,
    bool serialized_execution)
    : CpuCluster { initial_processor_count, maximum_processor_count, memory,
        serialized_execution, default_arm_cpu_model() }
{
}

CpuCluster::CpuCluster(std::size_t initial_processor_count,
    std::size_t maximum_processor_count, AddressSpace& memory,
    bool serialized_execution, const ArmCpuModel& cpu_model)
    : CpuCluster { initial_processor_count, maximum_processor_count, memory,
        serialized_execution ? 1U : maximum_processor_count, cpu_model }
{
}

CpuCluster::CpuCluster(std::size_t initial_processor_count,
    std::size_t maximum_processor_count, AddressSpace& memory,
    std::size_t execution_slot_count, const ArmCpuModel& cpu_model)
    : memory_ { &memory }
    , maximum_processor_count_ { maximum_processor_count }
    , serialized_execution_ { execution_slot_count == 1 }
    , cpu_model_ { &cpu_model }
    , monitor_ { execution_slot_count == 0 ? 1U : execution_slot_count }
    , execution_monitor_ { &monitor_ }
    , monitor_processor_base_ { }
    , execution_pool_ { std::make_shared<CpuExecutionPool>(memory,
          *execution_monitor_, execution_slot_count, monitor_processor_base_,
          cpu_model, nullptr) }
{
    if (initial_processor_count == 0) {
        throw std::invalid_argument {
            "initial_processor_count must be at least one"
        };
    }
    if (maximum_processor_count < initial_processor_count) {
        throw std::invalid_argument {
            "maximum_processor_count must cover the initial processors"
        };
    }
    cpus_.reserve(maximum_processor_count);
    while (cpus_.size() < initial_processor_count) {
        static_cast<void>(add_cpu());
    }
}

CpuCluster::CpuCluster(std::size_t initial_processor_count,
    std::size_t maximum_processor_count, AddressSpace& memory,
    std::size_t execution_slot_count, const ArmCpuModel& cpu_model,
    Dynarmic::ExclusiveMonitor& monitor, std::size_t monitor_processor_base,
    std::shared_ptr<JitArtifactStore> artifact_store,
    std::shared_ptr<GuestExclusiveAddressResolver> address_resolver,
    std::size_t precompile_lane_count, JitCompilationMode compilation_mode)
    : memory_ { &memory }
    , maximum_processor_count_ { maximum_processor_count }
    , serialized_execution_ { execution_slot_count == 1 }
    , cpu_model_ { &cpu_model }
    , monitor_ { 1U }
    , execution_monitor_ { &monitor }
    , monitor_processor_base_ { monitor_processor_base }
    , monitor_processor_count_ { execution_slot_count }
    , address_resolver_ { std::move(address_resolver) }
    , execution_pool_ { std::make_shared<CpuExecutionPool>(memory,
          *execution_monitor_, execution_slot_count, monitor_processor_base_,
          cpu_model, std::move(artifact_store), precompile_lane_count,
          compilation_mode) }
{
    if (initial_processor_count == 0) {
        throw std::invalid_argument {
            "initial_processor_count must be at least one"
        };
    }
    if (maximum_processor_count < initial_processor_count) {
        throw std::invalid_argument {
            "maximum_processor_count must cover the initial processors"
        };
    }
    if (address_resolver_) {
        address_resolver_->bind(
            monitor_processor_base_, monitor_processor_count_, memory);
        monitor.SetAddressResolver(
            &GuestExclusiveAddressResolver::resolve_callback,
            address_resolver_.get());
        // Checked accesses remain the default. Scheduler-authorized native
        // slices may select leased views; exclusive callbacks suspend them
        // before acquiring the shared reservation monitor.
        if (monitor_processor_count_ > 1)
            memory.set_parallel_access(true);
    }
    if (!address_resolver_) {
        memory.set_exclusive_write_observer([&monitor] { monitor.Clear(); });
    }
    cpus_.reserve(maximum_processor_count);
    while (cpus_.size() < initial_processor_count) {
        static_cast<void>(add_cpu());
    }
}

CpuCluster::~CpuCluster()
{
    quiesce_precompilation();
    if (address_resolver_ != nullptr) {
        address_resolver_->unbind(
            monitor_processor_base_, monitor_processor_count_, *memory_);
    }
}

std::optional<std::size_t> CpuCluster::add_cpu()
{
    if (cpus_.size() >= capacity()) {
        return std::nullopt;
    }
    const auto id = cpus_.size();
    cpus_.push_back(std::unique_ptr<Cpu> { new Cpu { id, execution_pool_ } });
    return id;
}

void CpuCluster::set_process_id(std::uint32_t process_id)
{
    execution_pool_->set_process_id(process_id);
}

void CpuCluster::set_immutable_code_cache(std::shared_ptr<SharedImmutableCodeCache> cache)
{
    execution_pool_->set_immutable_code_cache(std::move(cache));
}

void CpuCluster::set_jit_code_cache_size(std::size_t bytes)
{
    execution_pool_->set_code_cache_size(bytes);
}

void CpuCluster::set_tiered_execution(std::shared_ptr<JitTieredExecution> service)
{
    execution_pool_->set_tiered_execution(std::move(service));
}

void CpuCluster::set_executor_factory(execution::ExecutorFactory factory)
{
    if (!execution_pool_)
        throw std::logic_error("CPU execution resources have been released");
    execution_pool_->set_executor_factory(std::move(factory));
}

void CpuCluster::prepare_primary_execution_resource(const std::function<bool()>& cancelled)
{
    if (execution_pool_)
        execution_pool_->prepare_primary_execution_resource(cancelled);
}

std::size_t CpuCluster::precompile_lane_count() const noexcept
{
    return execution_pool_ ? execution_pool_->precompile_lane_count() : 0U;
}

void CpuCluster::set_jit_work_signal(
    std::shared_ptr<JitWorkObservationSignal> signal)
{
    if (execution_pool_)
        execution_pool_->set_jit_work_signal(std::move(signal));
}

std::uint64_t CpuCluster::jit_code_cache_bytes()
{
    return execution_pool_ ? execution_pool_->code_cache_used() : 0U;
}

std::uint64_t CpuCluster::jit_recycled_code_bytes() const
{
    return execution_pool_ ? execution_pool_->recycled_code_bytes() : 0U;
}

CpuNativeCodeSnapshot CpuCluster::native_code_ranges(
    std::size_t maximum_ranges) const
{
    return execution_pool_ ? execution_pool_->native_code_ranges(maximum_ranges)
                           : CpuNativeCodeSnapshot { };
}

void CpuCluster::clear_cache() { execution_pool_->clear_cache(); }

std::shared_ptr<Dynarmic::A32::NativeCodeSlab>
CpuCluster::retire_jit_code_cache()
{
    if (!execution_pool_)
        return { };
    for (const auto& cpu : cpus_) {
        if (cpu->active_executor_ || cpu->active_independent_executor_)
            throw std::logic_error { "cannot retire native code while executing" };
    }
    return execution_pool_->retire_jit_code_cache();
}

std::size_t CpuCluster::reclaimable_jit_code_segment_bytes() const
{
    return execution_pool_
        ? execution_pool_->reclaimable_jit_code_segment_bytes() : 0U;
}

std::size_t CpuCluster::reclaim_jit_code_segment()
{
    return execution_pool_ ? execution_pool_->reclaim_jit_code_segment() : 0U;
}

void CpuCluster::invalidate_cache_range(
    std::uint32_t address, std::size_t length)
{
    execution_pool_->invalidate_cache_range(address, length);
}

JitPrecompileTarget CpuCluster::reusable_precompile_target() noexcept
{
    return JitBackendCapabilities::shared_native_cache
               ? JitPrecompileTarget::NativeCode
               : JitPrecompileTarget::PortableIr;
}

void CpuCluster::set_translation_profile(
    std::shared_ptr<JitTranslationProfile> profile, JitPrecompilePhase phase,
    bool record, bool precompile)
{
    execution_pool_->set_translation_profile(
        std::move(profile), phase, record, precompile);
}

void CpuCluster::refresh_translation_profile()
{
    if (execution_pool_)
        execution_pool_->refresh_translation_profile();
}

void CpuCluster::retry_deferred_translation_profile()
{
    if (execution_pool_)
        execution_pool_->retry_deferred_translation_profile();
}

JitPrecompileMemoryStats CpuCluster::precompile_memory_stats() const
{
    if (!execution_pool_)
        return { };
    return execution_pool_->precompile_memory_stats();
}

void CpuCluster::set_jit_artifact_retention(JitArtifactRetention retention)
{
    execution_pool_->set_artifact_retention(retention);
}

void CpuCluster::add_precompile_entries(
    const std::vector<std::uint64_t>& location_descriptors,
    JitPrecompilePhase phase, JitPrecompileSource source)
{
    if (execution_pool_) {
        execution_pool_->add_precompile_entries(
            location_descriptors, phase, source);
    }
}

std::optional<JitPrecompilePhase> CpuCluster::next_precompile_phase(
    JitPrecompileTarget target, std::optional<JitPrecompileSource> source)
{
    if (!execution_pool_)
        return std::nullopt;
    return execution_pool_->next_precompile_phase(target, source);
}

JitPrecompileBatchResult CpuCluster::precompile_pending(
    std::size_t maximum_blocks, std::uint64_t budget_nanoseconds,
    JitPrecompileTarget target, PrecompileStopCondition stop_condition,
    std::optional<JitPrecompileSource> source)
{
    if (!execution_pool_) {
        return { };
    }
    return execution_pool_->precompile_pending(
        maximum_blocks, budget_nanoseconds, target, stop_condition, source);
}

void CpuCluster::quiesce_precompilation()
{
    if (execution_pool_)
        execution_pool_->quiesce_precompilation();
}

std::shared_ptr<CpuExecutionPool> CpuCluster::release_execution_resources()
{
    if (!execution_pool_) {
        return { };
    }
    quiesce_precompilation();
    for (const auto& cpu : cpus_) {
        if (cpu->active_executor_ != nullptr ||
            cpu->active_independent_executor_ != nullptr) {
            throw std::logic_error {
                "cannot release CPU execution resources while executing"
            };
        }
    }
    auto retired = std::move(execution_pool_);
    for (auto& cpu : cpus_) {
        cpu->execution_pool_.reset();
    }
    return retired;
}

std::vector<CpuRunResult> CpuCluster::run_parallel(std::uint64_t ticks_per_cpu)
{
    if (!execution_pool_) {
        throw std::logic_error { "CPU execution resources have been released" };
    }
    if (serialized_execution_ && cpus_.size() > 1) {
        throw std::logic_error {
            "serialized CPU contexts cannot execute in parallel"
        };
    }
    std::vector<CpuRunResult> results(cpus_.size());
    std::vector<std::thread> workers;
    workers.reserve(cpus_.size());
    for (std::size_t index = 0; index < cpus_.size(); ++index) {
        workers.emplace_back([&, index] {
            results[index] = cpus_[index]->run(ticks_per_cpu, index);
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    return results;
}

} // namespace ilemu
