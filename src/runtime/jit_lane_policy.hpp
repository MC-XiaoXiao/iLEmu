// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "foundation/guest_execution_coordinator.hpp"
#include "include/runtime/realtime_pacer.hpp"
#include "kernel/process_execution_policy.hpp"
#include "mach/guest_dispatch_policy.hpp"
#include "mach/guest_execution_policy.hpp"
#include "mach/guest_parallelism_policy.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace ilemu::runtime_detail {

struct JitActivity {
    bool submitted_frame { }, display_callback { }, recent_input { };
    bool transition { }, urgent_input { }, interactive_animation { };

    // Boot frames carry presentation priority without cancelling translation.
    [[nodiscard]] bool throttle() const
    {
        return recent_input || transition || urgent_input || interactive_animation;
    }
    [[nodiscard]] bool prioritize_display() const
    {
        return submitted_frame || display_callback || throttle();
    }
    [[nodiscard]] bool bounded_interaction() const
    {
        return throttle() || display_callback;
    }
};

struct JitLaneRole {
    DarwinProcessRole role { };
    bool scanout { }, foreground { }, input { }, callback { }, provider { };

    [[nodiscard]] bool critical() const
    {
        return scanout || foreground || input || callback ||
            role == DarwinProcessRole::FocalUi || role == DarwinProcessRole::Ui;
    }
    [[nodiscard]] bool relevant_peer() const { return critical() || provider; }
};

// All state belongs to the serial scheduler. Use the same clock for admission,
// worker completion and the first instant of ordered kernel commit.
class JitLanePolicy {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto async_round_limit(bool interactive)
    {
        return std::chrono::milliseconds { interactive ? 4 : 16 };
    }
    static constexpr auto interactive_reserve = std::chrono::microseconds { 1500 };
    static constexpr auto peer_budget = std::chrono::microseconds { 350 };
    static constexpr auto late = std::chrono::microseconds { 600 };
    static constexpr auto cooldown = std::chrono::milliseconds { 50 };

    explicit JitLanePolicy(DeviceTimePolicy pacing)
        : host_mapped { pacing == DeviceTimePolicy::HostMappedInteractive }
    {
    }

    const bool host_mapped;

    [[nodiscard]] std::size_t width(std::size_t channels, bool interactive,
        Clock::time_point now, Clock::time_point deadline) const
    {
        const auto reserve = interactive ? interactive_reserve : std::chrono::microseconds { 1000 };
        if (host_mapped && (deadline < now + reserve || (interactive && now < retry_after_)))
            return 1;
        return interactive ? std::min<std::size_t>(2, channels) : channels;
    }

    [[nodiscard]] static bool admit_peer(bool interactive, bool independent,
        bool hard_serial, JitLaneRole role, bool cold)
    {
        return independent && !hard_serial &&
            (!interactive || (!cold && role.relevant_peer()));
    }

    // Bounded sessions use the common guest tick budget even when a worker
    // starts after another lane has already reached a deferred trap.
    template <class Batch>
    void configure_execution(Batch& batch, bool interactive, Clock::time_point admitted) const
    {
        if (!host_mapped) {
            for (auto& lane : batch)
                lane.execution.tick_budget_only = true;
        } else if (interactive && batch.size() == 2) {
            batch.front().execution.yield_peers_on_completion = true;
            auto& peer = batch.back().execution;
            peer.host_slice_budget = std::min(peer.host_slice_budget,
                std::chrono::nanoseconds { peer_budget });
            peer.absolute_deadline = std::min(peer.host_deadline, admitted + peer.host_slice_budget);
        }
    }

    static void release_reservation(XnuScheduler& scheduler, const XnuScheduledSlice& slice)
    {
        if (!scheduler.cancel_reserved_slice(slice))
            throw std::logic_error { "JIT reservation is no longer pending" };
    }

    // Recheck slack after preparation, before changing CPU state or issuing
    // leases. A serial fallback may execute only the primary reservation.
    template <class Batch>
    void finalize_batch(XnuScheduler& scheduler, Batch& batch, bool parallel_safe,
        bool interactive, Clock::time_point now, Clock::time_point deadline) const
    {
        if (batch.size() <= 1 ||
            (parallel_safe && width(batch.size(), interactive, now, deadline) == batch.size()))
            return;
        while (batch.size() > 1) {
            release_reservation(scheduler, batch.back().scheduled);
            batch.pop_back();
        }
    }

    void observe(Clock::time_point completed, Clock::time_point commit)
    {
        if (!host_mapped)
            return;
        ++pairs;
        if (commit - completed <= late) {
            consecutive_late_ = 0;
            return;
        }
        ++late_pairs;
        if (++consecutive_late_ == 2) {
            retry_after_ = commit + cooldown;
            consecutive_late_ = 0;
            ++backoffs;
        }
    }

    std::uint64_t pairs { }, late_pairs { }, backoffs { };

private:
    unsigned consecutive_late_ { };
    Clock::time_point retry_after_ { };
};

// Activation always precedes SVC dispatch and quantum accounting.
struct JitSliceAccounting {
    XnuScheduler& scheduler;
    GuestExecutionPolicy& execution;
    GuestParallelismPolicy& parallelism;
    GuestDispatchPolicy& dispatch;

    void activate(const XnuScheduledSlice& slice) const
    {
        if (!scheduler.activate_reserved_slice(slice))
            throw std::logic_error { "JIT dispatch is no longer pending" };
    }

    // Resolve all parallel reservations at the barrier before any deferred
    // trap can suspend or retire another lane. Singletons activate at entry.
    void resolve(const XnuScheduledSlice& slice, const GuestExecutionRequest& request,
        bool parallel) const
    {
        if (request.skipped_before_entry)
            JitLanePolicy::release_reservation(scheduler, slice);
        else if (parallel)
            activate(slice);
    }

    // A remote commit may already have retired this reservation. Never
    // dispatch a replacement thread that reused the same guest slot.
    [[nodiscard]] bool resolve_async(const XnuScheduledSlice& slice,
        const GuestExecutionRequest& request) const
    {
        if (request.skipped_before_entry) {
            static_cast<void>(scheduler.cancel_reserved_slice(slice));
            return false;
        }
        return scheduler.activate_reserved_slice(slice);
    }

    [[nodiscard]] bool commit_entry(const XnuScheduledSlice& slice,
        const GuestExecutionRequest& request, const GuestExecutionPolicy::Budget& budget,
        std::size_t lanes) const
    {
        if (request.skipped_before_entry)
            return false;
        if (!request.tick_budget_only)
            execution.commit_budget(slice.thread, budget);
        const auto& result = request.result;
        dispatch.observe_execution(slice.processor, slice.thread, result.ticks_consumed);
        parallelism.observe(slice.thread, result.ticks_consumed, result.svc_calls,
            request.tick_budget_only ? 0 : result.host_execution_ns,
            lanes > 1, result.translated_code, lanes);
        return true;
    }
};

} // namespace ilemu::runtime_detail
