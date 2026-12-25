// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Select host cooperation budgets for scheduler-selected guest
// threads.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_map>

#include "mach/xnu_scheduler.hpp"

namespace ilemu {

struct GuestExecutionBudgetRequest {
    XnuThreadId thread;
    std::chrono::nanoseconds jit_block_p99 { };
    std::optional<std::chrono::nanoseconds> host_control_delay;
    std::optional<std::chrono::nanoseconds> guest_realtime_deadline_delay;
    bool latency_sensitive { };
    std::chrono::steady_clock::time_point now { std::chrono::steady_clock::now() };
    bool interacting { };
    bool background_throttled { false };
};

// Core host-execution policy for an XNU-selected guest thread. It chooses only
// the wall-clock boundary passed to Dynarmic; XNU remains the owner of runnable
// selection, priorities, quanta, realtime policy and guest preemption.
class GuestExecutionPolicy {
public:
    explicit GuestExecutionPolicy(std::chrono::nanoseconds response_period);

    struct Budget {
        std::chrono::nanoseconds duration { };
        std::chrono::steady_clock::time_point deadline { };
        bool new_turn { };
    };
    // Admission is speculative. Only CPU entry starts or shortens a turn.
    [[nodiscard]] Budget plan_budget(const XnuScheduler& scheduler,
        const GuestExecutionBudgetRequest& request) const;
    void commit_budget(XnuThreadId thread, const Budget& budget);
    // After consecutive empty returns, run one instruction on the next
    // eligible turn. A missed external deadline leaves recovery pending.
    [[nodiscard]] bool needs_progress_step(XnuThreadId thread) const;
    void host_completed(XnuThreadId thread);
    [[nodiscard]] std::optional<XnuThreadId> host_continuation(
        const XnuScheduler& scheduler, std::chrono::steady_clock::time_point now,
        bool interrupted = false);
    // A translated host-cooperative slice is expensive work rather than a
    // hot-code throughput sample. Keep its next slice at the low-latency
    // starting budget so display and input peers can run while demand JIT is
    // still building the working set.
    // Cache invalidation and deferred entries can split one continuation into
    // many short runs. Accumulate their host execution before renewing its
    // cooperation budget, without changing XNU time or priority accounting.
    XnuSliceCompletion observe(XnuThreadId thread, XnuSliceCompletion completion,
        bool translated_code = false, std::uint64_t host_execution_ns = 0,
        std::chrono::nanoseconds host_slice_budget = {},
        std::uint64_t ticks_consumed = 0,
        std::chrono::steady_clock::time_point execution_deadline = {});
    void forget(XnuThreadId thread);
    void forget_process(std::uint32_t process_id);

private:
    struct ThreadHistory {
        std::uint8_t saturation_level { };
        std::uint8_t empty_cooperations { };
        bool translation_active { };
        std::uint64_t continuation_host_ns { };
        std::uint64_t continuation_budget_ns { };
        std::chrono::steady_clock::time_point deadline { };
    };

    static constexpr std::uint8_t maximum_empty_cooperations = 3;
    static constexpr std::uint8_t maximum_saturation_level = 2;

    std::chrono::nanoseconds response_period_;
    std::chrono::nanoseconds minimum_budget_;
    std::chrono::nanoseconds initial_budget_;
    std::chrono::nanoseconds latency_budget_;
    std::chrono::nanoseconds throughput_budget_;
    std::unordered_map<XnuThreadId, ThreadHistory, XnuThreadIdHash> histories_;
    std::size_t progress_step_threads_ { };
    std::optional<XnuThreadId> host_continuation_;
};

} // namespace ilemu
