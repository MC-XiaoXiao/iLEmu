/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "foundation/guest_execution_coordinator.hpp"
#include "mach/xnu_scheduler.hpp"

#include <functional>

namespace ilemu {
class CompatibilityKernel;

// Finish pure implementation waits within the existing serial execution turn.
// The coordinator retains its absolute deadline and remaining Guest ticks.
class GuestHostContinuation final : public GuestExecutionContinuation {
public:
    GuestHostContinuation(CompatibilityKernel& kernel, XnuScheduler& scheduler,
        XnuThreadId thread, bool serial_scanout, bool disable_scheduler_preemption = false)
        : kernel_ { kernel }, scheduler_ { scheduler }, thread_ { thread },
          serial_scanout_ { serial_scanout }, disable_scheduler_preemption_ { disable_scheduler_preemption } { }

    // Bound to the serial dispatch turn only. Async peers never own a continuation.
    std::function<bool()> peer_runnable;

    bool resume(Cpu& cpu, CpuRunResult& result,
        std::chrono::steady_clock::time_point deadline) override;

private:
    static constexpr auto peer_grace = std::chrono::microseconds { 350 };
    // A continuation lives for one dispatch, across all successful tickets.
    std::optional<std::chrono::steady_clock::time_point> peer_deadline_;
    [[nodiscard]] bool eligible(bool resume_guest = false);
    CompatibilityKernel& kernel_;
    XnuScheduler& scheduler_;
    XnuThreadId thread_;
    bool serial_scanout_;
    bool disable_scheduler_preemption_;
};
} // namespace ilemu
