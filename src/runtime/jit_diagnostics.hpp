// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Aggregate per-runtime JIT memory and work snapshots for session
// diagnostics.

#pragma once

#include "process.hpp"

namespace ilemu::runtime_detail {

struct RuntimeJitMemoryAggregate {
    std::size_t runtime_count { };
    std::size_t runtime_scan_iterations { };
    std::size_t stats_samples { };
    std::size_t queue_lock_acquisitions { };
    JitPrecompileMemoryStats final_before_retirement { };
    JitPrecompileMemoryStats concurrent_live_current { };
    JitPrecompileMemoryStats concurrent_live_peak { };
    JitPrecompileMemoryStats per_runtime_peak_sum_upper_bound { };

    static void add_saturating(std::size_t& target, std::size_t value) noexcept
    {
        target = value > std::numeric_limits<std::size_t>::max() - target
                     ? std::numeric_limits<std::size_t>::max()
                     : target + value;
    }

    // Capacity contributes to current totals only. All other counters have
    // corresponding per-runtime high-water marks.
    template <bool UsePeak = false, typename Combine>
    static void aggregate(JitPrecompileMemoryStats& target,
        const JitPrecompileMemoryStats& stats, Combine combine) noexcept
    {
        const auto apply = [combine](std::size_t& value,
                               const std::size_t& current,
                               const std::size_t& peak) noexcept {
            combine(value, UsePeak ? peak : current);
        };
        apply(target.profile_queue_entries, stats.profile_queue_entries,
            stats.profile_queue_entries_peak);
        apply(target.catalog_queue_entries, stats.catalog_queue_entries,
            stats.catalog_queue_entries_peak);
        apply(target.generic_queue_entries, stats.generic_queue_entries,
            stats.generic_queue_entries_peak);
        apply(target.pending_entries, stats.pending_entries,
            stats.pending_entries_peak);
        apply(target.inflight_entries, stats.inflight_entries,
            stats.inflight_entries_peak);
        apply(target.deferred_entries, stats.deferred_entries,
            stats.deferred_entries_peak);
        apply(target.completed_entries, stats.completed_entries,
            stats.completed_entries_peak);
        apply(target.estimated_queue_entry_bytes,
            stats.estimated_queue_entry_bytes,
            stats.estimated_queue_entry_bytes_peak);
        apply(target.queue_bucket_bytes, stats.queue_bucket_bytes,
            stats.queue_bucket_bytes_peak);
        apply(target.queue_node_bytes, stats.queue_node_bytes,
            stats.queue_node_bytes_peak);
        apply(target.queue_block_bytes, stats.queue_block_bytes,
            stats.queue_block_bytes_peak);
        apply(target.profile_recorder_bytes, stats.profile_recorder_bytes,
            stats.profile_recorder_bytes_peak);
        apply(target.native_profile_prediction_bytes,
            stats.native_profile_prediction_bytes,
            stats.native_profile_prediction_bytes_peak);
        apply(target.native_preimport_tracker_bytes,
            stats.native_preimport_tracker_bytes,
            stats.native_preimport_tracker_bytes_peak);
        for (std::size_t index = 0; index < jit_precompile_source_count;
            ++index) {
            const auto& source = stats.by_source[index];
            auto& destination = target.by_source[index];
            apply(destination.queued_entries, source.queued_entries,
                source.queued_entries_peak);
            apply(destination.pending_entries, source.pending_entries,
                source.pending_entries_peak);
            apply(destination.inflight_entries, source.inflight_entries,
                source.inflight_entries_peak);
            apply(destination.deferred_entries, source.deferred_entries,
                source.deferred_entries_peak);
            apply(destination.completed_entries, source.completed_entries,
                source.completed_entries_peak);
            apply(destination.estimated_queue_entry_bytes,
                source.estimated_queue_entry_bytes,
                source.estimated_queue_entry_bytes_peak);
            apply(destination.queue_bucket_bytes, source.queue_bucket_bytes,
                source.queue_bucket_bytes_peak);
            apply(destination.queue_node_bytes, source.queue_node_bytes,
                source.queue_node_bytes_peak);
            apply(destination.queue_block_bytes, source.queue_block_bytes,
                source.queue_block_bytes_peak);
        }
    }

    static void add_current(JitPrecompileMemoryStats& target,
        const JitPrecompileMemoryStats& stats) noexcept
    {
        add_saturating(target.profile_queue_capacity_entries,
            stats.profile_queue_capacity_entries);
        aggregate(target, stats, add_saturating);
    }

    static void subtract_current(JitPrecompileMemoryStats& target,
        const JitPrecompileMemoryStats& stats) noexcept
    {
        const auto subtract = [](std::size_t& value,
                                  std::size_t amount) noexcept {
            value = amount > value ? 0U : value - amount;
        };
        subtract(target.profile_queue_capacity_entries,
            stats.profile_queue_capacity_entries);
        aggregate(target, stats, subtract);
    }

    static void add_runtime_peak(JitPrecompileMemoryStats& target,
        const JitPrecompileMemoryStats& stats) noexcept
    {
        aggregate<true>(target, stats, add_saturating);
    }

    static void max_current(JitPrecompileMemoryStats& target,
        const JitPrecompileMemoryStats& current) noexcept
    {
        aggregate(target, current, [](std::size_t& value, std::size_t sample) {
            value = std::max(value, sample);
        });
    }

    void note_stats_sample() noexcept
    {
        ++stats_samples;
        // CpuCluster::precompile_memory_stats() reads the published fixed-size
        // snapshot without taking the queue mutex or walking any container
        // node.
    }

    void observe(const void* runtime_key, const JitPrecompileMemoryStats& stats)
    {
        note_stats_sample();
        const auto [entry, inserted] =
            live_by_runtime.try_emplace(runtime_key, stats);
        if (!inserted) {
            subtract_current(concurrent_live_current, entry->second);
            entry->second = stats;
        }
        add_current(concurrent_live_current, stats);
        max_current(concurrent_live_peak, concurrent_live_current);
    }

    void retire(const void* runtime_key,
        std::optional<JitPrecompileMemoryStats> stats = std::nullopt) noexcept
    {
        const auto found = live_by_runtime.find(runtime_key);
        if (!stats && found != live_by_runtime.end())
            stats = found->second;
        const auto final_stats = stats.value_or(JitPrecompileMemoryStats { });
        add_current(final_before_retirement, final_stats);
        add_runtime_peak(per_runtime_peak_sum_upper_bound, final_stats);
        if (found != live_by_runtime.end()) {
            subtract_current(concurrent_live_current, found->second);
            live_by_runtime.erase(found);
        }
        ++runtime_count;
    }

private:
    std::unordered_map<const void*, JitPrecompileMemoryStats> live_by_runtime;
};

} // namespace ilemu::runtime_detail
