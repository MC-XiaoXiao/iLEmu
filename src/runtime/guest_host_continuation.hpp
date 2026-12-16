/* SPDX-License-Identifier: MPL-2.0 */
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
        XnuThreadId thread, bool serial_scanout)
        : kernel_ { kernel }, scheduler_ { scheduler }, thread_ { thread },
          serial_scanout_ { serial_scanout } { }

    // Bound to the serial dispatch turn only. Native keeps its existing wait.
    std::function<bool()> jit_peer_runnable;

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
};
} // namespace ilemu
