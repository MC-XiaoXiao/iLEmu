// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Run scheduler-selected guest CPU batches on coordinated host
// execution lanes.

#pragma once
#include <atomic>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "foundation/cpu.hpp"
#include "execution/cooperation.hpp"
#include "execution/native_dispatch.hpp"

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
    // Fixed at batch publication, before any lane can complete a deferred SVC.
    execution::GuestCooperationSignal* commit_signal { };
    std::uint64_t commit_generation { };
    GuestExecutionContinuation* continuation { };
    std::chrono::steady_clock::time_point host_deadline {
        std::chrono::steady_clock::time_point::max() };
    // Fresh JIT turns supply only external limits. The execution owner
    // publishes the effective deadline after acquiring the memory lease.
    bool new_host_turn { };
    bool progress_step { };
    // CPU time on the execution owner; host waits and descheduling are excluded.
    std::uint64_t cpu_time_ns { };
    // A serial scanout can span several short host tickets. Only a real
    // continuation may use the longer absolute deadline.
    bool continue_until_host_deadline { };
    // Native carriers can outnumber the configured guest processors.
    // A JIT carrier and its process-local execution slot are independent.
    std::optional<std::size_t> host_channel { };
    std::optional<std::size_t> scheduled_processor { };
    execution::NativeDispatch* native_dispatch { };
    // Only a latency-critical lane asks peers to yield on a non-SVC stop.
    bool yield_peers_on_completion { };
    std::optional<std::chrono::steady_clock::time_point> absolute_deadline { };
    std::chrono::steady_clock::time_point completed_at { };
    // Cancellation before the first CPU call consumes no guest quantum.
    bool skipped_before_entry { };
    // Bounded JIT runs stop at guest tick/trap boundaries only.
    bool tick_budget_only { };
    // A singleton can enter the kernel directly and needs its scheduler
    // context installed immediately before the first CPU call.
    std::function<void()> on_serial_entry { };

    [[nodiscard]] std::size_t channel() const noexcept
    {
        return host_channel.value_or(execution_slot);
    }
};

// Owns host execution lanes for a batch selected by the Guest scheduler. The
// caller supplies policy results and remains responsible for applying Guest
// completion semantics; this class only executes independent CPU requests.
class GuestExecutionCoordinator {
public:
    using CpuTimeSource = std::function<std::uint64_t()>;
    enum class WorkerAffinity { Inherit, Fast, Split };
    explicit GuestExecutionCoordinator(std::size_t worker_count,
        CpuTimeSource cpu_time_source = {}, WorkerAffinity affinity = WorkerAffinity::Inherit);
    ~GuestExecutionCoordinator();

    GuestExecutionCoordinator(const GuestExecutionCoordinator&) = delete;
    GuestExecutionCoordinator& operator=(
        const GuestExecutionCoordinator&) = delete;

    // Called by the control owner between windows. A failed worker start
    // leaves the existing channels usable. Reserve only the returned count.
    [[nodiscard]] std::size_t ensure_channels(std::size_t requested);

    // The caller owns a request until wait() returns it. Only the control
    // thread submits/collects. A serial window may own immediate Guest kernel
    // dispatch; concurrent windows defer dispatch until every lane completes.
    void submit(GuestExecutionRequest& request);
    // Single control owner. Request storage must remain stable through collection.
    void submit_async(std::size_t channel, GuestExecutionRequest& request);
    // Channels below this boundary are reserved for the fast cluster.
    [[nodiscard]] std::size_t fast_worker_count() const noexcept;
    // Caller owns an independent VM. No worker slot or processor is borrowed.
    void execute_direct_on_control_owner(GuestExecutionRequest& request,
        const std::function<void()>& service_host = {});
    [[nodiscard]] bool has_completed_async() const noexcept
    {
        return completed_mask_.load(std::memory_order_acquire) != 0 ||
            completed_count_.load(std::memory_order_acquire) != 0;
    }
    [[nodiscard]] bool has_completed_async_in_mask(std::uint64_t channel_mask) const noexcept;
    void try_collect_completed(std::vector<std::size_t>& completed);
    void interrupt_channel(std::size_t channel);
    void wait_any(std::chrono::steady_clock::time_point deadline,
        std::vector<std::size_t>& completed_channels);
    void wait_channel(std::size_t channel);
    void drain_all(std::vector<std::size_t>& completed_channels);
    // Sample before serial readiness polling; do not rebase at submission or
    // worker entry, since a completion in that gap must still interrupt CPU.
    void poll_host_completions();
    void arm_host_completions(bool pending);
    void notify_host_completion() noexcept;
    [[nodiscard]] GuestExecutionRequest* wait();
    // Guest work always stays on its channel. While the commit window is
    // open, service_host may collect host events but must not mutate Guest
    // kernel state or the requests. Completion wakes the coordinator directly.
    void run(std::span<GuestExecutionRequest*> requests,
        const std::function<void()>& service_host = {});
    // The caller must be able to service host events after the window.
    // Uses the identical slot, execution scope and CPU-time accounting
    // without submitting a singleton to a worker.
    void run_on_control_owner(GuestExecutionRequest& request,
        const std::function<void()>& service_host = {});
    // An independently serviced frontend permits the first lane of a parallel
    // window to run on the control owner. Deferred completion and commit still
    // wait for every lane. Overdue service_host runs when that lane returns;
    // callers needing it to publish host completions must keep using run().
    void run_with_control_lane(std::span<GuestExecutionRequest*> requests,
        const std::function<void()>& service_host = {});
    static void execute(GuestExecutionRequest& request) noexcept;
    [[nodiscard]] static bool in_execution_channel() noexcept;

private:
    static void execute_bound(GuestExecutionRequest& request, std::uint64_t* processor_owner) noexcept;
    void submit_request(std::size_t index, GuestExecutionRequest& request, bool async);
    [[nodiscard]] bool any_completed() const noexcept;
    GuestExecutionRequest* release_channel(std::size_t index, bool batch = false);
    void collect(std::vector<std::size_t>& completed);
    void publish(GuestExecutionRequest& request,
        execution::GuestCooperationSignal* commit_signal = nullptr,
        std::uint64_t commit_generation = 0, bool control_owner = false, bool async = false);
    void run_window(std::span<GuestExecutionRequest*> requests,
        const std::function<void()>& service_host, bool use_control_lane);
    void execute_on_channel(GuestExecutionRequest& request);
    void worker_loop(std::size_t index);
    void stop() noexcept;

    struct Impl;
    std::unique_ptr<Impl> impl_;
    // Worker completion traffic must not invalidate the host generation
    // polled by every cooperative CPU, or the owner's implementation pointer.
    alignas(64) std::atomic<std::uint64_t> completed_mask_ { 0 };
    alignas(64) std::atomic<std::size_t> completed_count_ { 0 };
    alignas(64) execution::GuestCooperationSignal host_completions_;
    std::uint64_t polled_completion_generation_ { };
    bool host_completion_pending_ { };
};

} // namespace ilemu
