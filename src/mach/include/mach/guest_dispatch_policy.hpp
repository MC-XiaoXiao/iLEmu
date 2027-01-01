// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Choose bounded guest dispatch hints while preserving scheduler
// eligibility.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "mach/xnu_scheduler.hpp"

namespace ilemu {

// Stable simulator facts supplied by a client. "Realtime" can represent a
// display callback, audio callback or another bounded Guest dependency chain;
// the policy never sees a renderer, executable path, App or firmware identity.
struct GuestDispatchObservation {
    std::chrono::steady_clock::time_point now;
    std::optional<XnuThreadId> debugger_thread;
    std::optional<XnuThreadId> explicit_handoff_thread;
    std::optional<std::uint32_t> realtime_process;
    std::optional<XnuThreadId> realtime_callback_thread;
    std::optional<XnuThreadId> realtime_receiver_thread;
    std::optional<XnuThreadId> realtime_yielded_thread;
    std::optional<XnuThreadId> realtime_inflight_thread;
    // Exact foreground frame receiver or compositor returning from a
    // completed host operation for its current frame.
    std::optional<XnuThreadId> frame_dependency_thread;
    std::optional<XnuThreadId> frame_continuation_thread { };
    std::optional<XnuThreadId> input_target_thread;
    std::optional<XnuThreadId> queued_input_thread;
    std::optional<XnuThreadId> ipc_dependency_thread;
    std::optional<XnuThreadId> frame_preference_thread;
    std::optional<XnuThreadId> deferred_thread;
    std::optional<std::uint32_t> input_receiver_process;
    std::optional<std::uint32_t> foreground_transition_process;
    std::optional<std::uint32_t> active_process;
    std::span<const std::uint32_t> foreground_processes;
    std::uint64_t interaction_generation { };
    bool realtime_notification_pending { };
    bool realtime_work_pending { };
    bool realtime_inflight { };
    bool realtime_lease_active { };
    bool boost_ui { };
    bool protect_native { };
};

enum class GuestDispatchReason : std::uint8_t {
    Ordinary,
    Debugger,
    ExplicitHandoff,
    RealtimeYieldDependency,
    RealtimeInflight,
    RealtimeReceiver,
    RealtimeCallback,
    RealtimeDependency,
    InputTarget,
    ForegroundTransition,
    InputProcess,
    InteractiveProcess,
    FrameDependency,
    HostContinuation,
    ForegroundProcess,
    QueuedInput,
    IpcDependency,
    FramePreference,
    DeferredThread,
};

struct GuestDispatchDecision {
    std::optional<XnuThreadId> preferred_thread;
    GuestDispatchReason reason { GuestDispatchReason::Ordinary };
    bool explicit_handoff_stale { };
};

// Core host-dispatch policy layered above XNU runnable selection. A preferred
// thread is a bounded handoff hint only: XnuScheduler still owns eligibility,
// Guest priority, quantum, realtime deadlines and queue order.
class GuestDispatchPolicy {
public:
    explicit GuestDispatchPolicy(
        std::chrono::nanoseconds response_period =
            std::chrono::nanoseconds { 16'666'667 });

    [[nodiscard]] GuestDispatchDecision decide(const XnuScheduler& scheduler,
        const GuestDispatchObservation& observation,
        std::optional<XnuThreadId> host_continuation = std::nullopt);
    // Native and JIT leaders honor guest priority across processors and
    // reserve a bounded FIFO grant even while semantic hints stay active.
    // Async placement can reject or override a hint. When requesting the
    // mandatory flag, report the admitted suffix to charge FIFO debt once.
    // A mandatory opportunity lasts one decision, even if placement fails.
    [[nodiscard]] std::optional<XnuThreadId> choose_native_thread(
        const XnuScheduler& scheduler, const GuestDispatchObservation& observation,
        bool* mandatory_fairness = nullptr);
    void observe_native_admission(std::span<const XnuScheduledSlice> admitted);
    // A decision alone is not service. Only real Guest progress by the XNU
    // queue head releases the next host-preference turn on that processor.
    void observe_execution(std::size_t processor, XnuThreadId thread,
        std::uint64_t ticks_consumed);

private:
    void observe_interaction(const GuestDispatchObservation& observation)
    {
        if (observation.interaction_generation &&
            observation.interaction_generation != observed_interaction_generation_) {
            observed_interaction_generation_ = observation.interaction_generation;
            interaction_deadline_ = observation.now + interaction_lease_;
            // A new interaction replaces the previous receiver, even if unknown.
            input_process_ = observation.input_receiver_process;
        }
    }

    [[nodiscard]] GuestDispatchDecision decide_hint(const XnuScheduler& scheduler,
        const GuestDispatchObservation& observation);
    struct PreferenceTurn {
        XnuThreadId ordinary_head;
        std::optional<std::chrono::steady_clock::time_point> deadline;
        std::size_t bypasses { };
    };
    std::vector<std::vector<PreferenceTurn>> preference_turns_;
    [[nodiscard]] GuestDispatchDecision decide_interactive_process(
        const XnuScheduler& scheduler, std::optional<XnuThreadId> candidate,
        GuestDispatchReason reason, bool boost_ui = false);

    static constexpr std::size_t preferred_process_burst_limit = 3U;

    std::chrono::nanoseconds realtime_burst_period_;
    std::optional<std::chrono::steady_clock::time_point>
        realtime_burst_deadline_;
    std::chrono::nanoseconds interaction_lease_;
    std::chrono::steady_clock::time_point interaction_deadline_ { };
    std::uint64_t observed_interaction_generation_ { };
    std::optional<std::uint32_t> input_process_;
    std::optional<std::uint32_t> preferred_process_;
    // A skipped JIT grant must not rotate the foreground cursor.
    std::optional<XnuThreadId> foreground_grant_;
    std::optional<std::uint32_t> last_foreground_preference_;
    std::size_t preferred_process_burst_ { };
    std::size_t input_target_burst_ { };
    std::size_t frame_dependency_burst_ { };
    std::optional<XnuThreadId> continuation_thread_;
    std::optional<XnuThreadId> age_grant_;
    std::size_t continuation_bypasses_ { };
    std::size_t ui_dispatches_ { };
    std::size_t native_bypasses_ { };
    std::size_t native_fifo_bypasses_ { };
};

} // namespace ilemu
