// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Run scheduler-selected guest CPU batches on coordinated host
// execution lanes.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <span>

#include "foundation/cpu.hpp"
#include "execution/cooperation.hpp"

namespace ilemu {

class GuestExecutionContinuation {
public:
    virtual ~GuestExecutionContinuation() = default;
    // Called only on the execution owner after an implementation wait. Charge
    // core completion work to result, excluding host ticket wait time. A false
    // return preserves/updates the actual stop for outer scheduler handling.
    virtual bool resume(Cpu& cpu, CpuRunResult& result,
        std::chrono::steady_clock::time_point deadline) = 0;
};

struct GuestExecutionRequest {
    Cpu* cpu { };
    std::size_t execution_slot { };
    std::uint64_t tick_budget { };
    std::chrono::nanoseconds host_slice_budget { };
    bool single_step { };
    AddressSpace* exclusive_memory { };
    CpuRunResult result;
    std::exception_ptr error;
    const execution::GuestCooperationSignal* cooperation_signal { };
    std::uint64_t completion_generation { };
    GuestExecutionContinuation* continuation { };
    std::chrono::steady_clock::time_point host_deadline {
        std::chrono::steady_clock::time_point::max() };
    // CPU time on the execution owner; host waits and descheduling are excluded.
    std::uint64_t cpu_time_ns { };
    bool deferred_kernel_dispatch { };
    bool measure_wall_time { };
    std::chrono::steady_clock::time_point wall_finished;
};

// Owns host execution lanes for a batch selected by the Guest scheduler. The
// caller supplies policy results and remains responsible for applying Guest
// completion semantics; this class only executes independent CPU requests.
class GuestExecutionCoordinator {
public:
    using CpuTimeSource = std::function<std::uint64_t()>;
    explicit GuestExecutionCoordinator(std::size_t worker_count,
        CpuTimeSource cpu_time_source = {});
    ~GuestExecutionCoordinator();

    GuestExecutionCoordinator(const GuestExecutionCoordinator&) = delete;
    GuestExecutionCoordinator& operator=(
        const GuestExecutionCoordinator&) = delete;

    // Sample before serial readiness polling; do not rebase at submission or
    // worker entry, since a completion in that gap must still interrupt CPU.
    void poll_host_completions();
    void arm_host_completions(bool pending);
    void notify_host_completion() noexcept;
    // Only the control thread runs batches and owns the requests until run()
    // returns. Guest work stays on its channel, and parallel batches defer
    // kernel dispatch. While lanes execute, service_host may collect host
    // events but must not mutate Guest kernel state or the requests.
    void run(std::span<GuestExecutionRequest*> requests,
        const std::function<void()>& service_host = {});
    [[nodiscard]] static bool in_execution_channel() noexcept;

private:
    static void execute(GuestExecutionRequest& request) noexcept;
    void worker_loop(std::size_t index);
    void stop() noexcept;

    struct Impl;
    std::unique_ptr<Impl> impl_;
    execution::GuestCooperationSignal host_completions_;
    std::uint64_t polled_completion_generation_ { };
    bool host_completion_pending_ { };
};

} // namespace ilemu
