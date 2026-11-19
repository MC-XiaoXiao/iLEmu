// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "kernel/kernel_shared_state.hpp"
#include "foundation/guest_kernel_phase.hpp"
#include <cassert>
#include <source_location>
#include "foundation/performance.hpp"

namespace ilemu {

// Runtime commit callbacks may enter another task synchronously. They share
// the outer table transaction; only its owner publishes the immutable view.
class ProcessTableBoundary {
public:
    explicit ProcessTableBoundary(KernelSharedState& state,
        std::source_location caller = std::source_location::current())
        : state_ { state }, lock_ { state.process_table_mutex, std::defer_lock },
          previous_ { current_ }, caller_ { caller },
          timing_ { current_ != &state &&
              performance_counters().cpu_source_diagnostics_enabled() }
    {
        assert(GuestKernelPhase::dispatch_allowed());
        if (current_ != &state_) {
            const auto waiting = timing_ ? std::chrono::steady_clock::now()
                                         : std::chrono::steady_clock::time_point {};
            lock_.lock();
            if (timing_) {
                acquired_ = std::chrono::steady_clock::now();
                const auto elapsed = elapsed_ns(waiting, acquired_);
                performance_counters().record_latency(PerfLatencyKind::ProcessTableWait, elapsed);
                auto& longest = state_.process_table_timing;
                if (elapsed > longest.wait_ns) {
                    longest.wait_ns = elapsed;
                    longest.wait_function = caller_.function_name();
                    longest.wait_file = caller_.file_name();
                    longest.wait_line = caller_.line();
                }
            }
#ifndef NDEBUG
            assert(state_.kernel_commit_owner == std::thread::id {});
            state_.kernel_commit_owner = std::this_thread::get_id();
#endif
        }
        assert(state_.kernel_commit_owner == std::this_thread::get_id());
        current_ = &state_;
    }
    ~ProcessTableBoundary()
    {
        if (lock_.owns_lock()) {
            state_.publish_process_display_snapshot_locked();
            if (timing_) {
                const auto elapsed = elapsed_ns(acquired_, std::chrono::steady_clock::now());
                performance_counters().record_latency(PerfLatencyKind::ProcessTableHold, elapsed);
                auto& longest = state_.process_table_timing;
                if (elapsed > longest.hold_ns) {
                    longest.hold_ns = elapsed;
                    longest.hold_function = caller_.function_name();
                    longest.hold_file = caller_.file_name();
                    longest.hold_line = caller_.line();
                }
            }
#ifndef NDEBUG
            assert(state_.kernel_commit_owner == std::this_thread::get_id());
            state_.kernel_commit_owner = {};
#endif
        }
        current_ = previous_;
    }
    [[nodiscard]] static bool owns(const KernelSharedState& state)
    {
        return current_ == &state;
    }
private:
    static std::uint64_t elapsed_ns(auto begin, auto end)
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<
            std::chrono::nanoseconds>(end - begin).count());
    }
    inline static thread_local const KernelSharedState* current_ { };
    KernelSharedState& state_;
    std::unique_lock<std::mutex> lock_;
    const KernelSharedState* previous_;
    std::source_location caller_;
    bool timing_;
    std::chrono::steady_clock::time_point acquired_;
};

} // namespace ilemu
