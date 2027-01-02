/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "foundation/cpu64.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>

namespace ilemu::runtime_detail {

struct Arm64SliceRun {
    Cpu64RunResult stop;
    std::uint64_t ticks;
    // Carried to the ordered commit, even if another lane commits first.
    unsigned local_gl {};
    bool gles_dispatched {};
    bool tried_leaf {};
};

// Realtime reservations may span several native runs. Keep the original
// interrupt polling interval even on a compute-only guest loop.
inline constexpr std::uint64_t arm64_poll_quantum = 16'384;
inline constexpr std::uint64_t arm64_worker_chunk = 2'048;
inline constexpr unsigned maximum_slice_local_calls = 256;
constexpr std::uint64_t arm64_run_quantum(bool realtime)
{
    return realtime ? 4 * arm64_poll_quantum : arm64_poll_quantum;
}

enum class Arm64GuardExit { None, Wake, Stop, Graphics, Preemption, Deadline };

// Advance only the slice's observation when every waiter is still blocked.
// The session poll must retain its old epoch to release pipeline credits.
template<class Tasks, class Ready>
bool arm64_graphics_may_progress(std::uint64_t& observed, std::uint64_t epoch,
    const Tasks& tasks, Ready&& ready)
{
    if (epoch == observed)
        return false;
    for (const auto task : tasks)
        if (ready(task))
            return true;
    observed = epoch;
    return false;
}

template<class Graphics, class Preempt, class Expired>
Arm64GuardExit arm64_slice_guard(bool wake, bool stop, bool graphics_waiter,
    Graphics&& graphics_changed, Preempt&& preempt, Expired&& expired)
{
    if (wake)
        return Arm64GuardExit::Wake;
    if (stop)
        return Arm64GuardExit::Stop;
    // A pipeline-only completion frees credits, but cannot make any guest
    // thread runnable. The ordinary end-of-slice poll still reaps it.
    if (graphics_waiter && graphics_changed())
        return Arm64GuardExit::Graphics;
    if (preempt())
        return Arm64GuardExit::Preemption;
    if (expired())
        return Arm64GuardExit::Deadline;
    return Arm64GuardExit::None;
}

// Only nonblocking calls with no scheduler, IPC or descriptor side effects.
// Indirect __syscall uses the BSD selector in x0, never a Mach trap.
inline bool arm64_slice_local_syscall(const Arm64State& state)
{
    const auto number = static_cast<std::int32_t>(state.x[16]);
    if (number == -3) // mach_absolute_time
        return true;
    if (static_cast<std::uint32_t>(number) == 0x80000000U) {
        const auto operation = static_cast<std::uint32_t>(state.x[3]);
        return operation >= 1 && operation <= 3; // data sync, set/get TLS
    }
    switch (number == 0 ? static_cast<std::int32_t>(state.x[0]) : number) {
    case 20: case 24: case 25: case 39: case 43: case 47: // process identity
    case 116: case 180: case 372: // gettimeofday, kdebug_trace, thread_selfid
        return true;
    default:
        return false;
    }
}

template<class Run, class Continue, class ContinueBudget>
Arm64SliceRun run_arm64_slice(std::uint64_t quantum, std::uint64_t origin,
    Run&& run, Continue&& continue_after_svc, ContinueBudget&& continue_after_budget,
    const std::atomic_bool* coordinator_done = nullptr)
{
    std::uint64_t ticks = 0;
    auto next_poll_at = std::min(quantum, arm64_poll_quantum);
    for (;;) {
        const auto elapsed = std::min(ticks, std::numeric_limits<std::uint64_t>::max() - origin);
        const auto remaining = next_poll_at - ticks;
        const auto budget = coordinator_done ? std::min(remaining, arm64_worker_chunk) : remaining;
        auto stop = run(budget, origin + elapsed);
        ticks += stop.ticks_consumed;
        if (!stop.fault && !stop.exception && stop.ticks_consumed && ticks < quantum) {
            const bool svc = stop.svc && stop.reason == Dynarmic::HaltReason::UserDefined1;
            const bool clean = !stop.svc && stop.reason == Dynarmic::HaltReason {};
            // Only realtime workers split a native poll. Always execute the
            // first chunk, and keep the original poll boundary on overshoot.
            // An early stop commits actual ticks as Continue, never Yield.
            if (coordinator_done && clean && ticks < next_poll_at && stop.ticks_consumed >= budget &&
                !coordinator_done->load(std::memory_order_relaxed))
                continue;
            const bool exhausted = clean && ticks >= next_poll_at;
            if (svc || exhausted) {
                // Poll before consuming a boundary SVC. On yield the outer
                // dispatcher must still see that trap exactly once.
                while (ticks >= next_poll_at) {
                    if (!continue_after_budget())
                        return { stop, ticks };
                    // Charge a translated block's overshoot to the next interval.
                    next_poll_at += std::min(quantum - next_poll_at, arm64_poll_quantum);
                }
                if (exhausted || continue_after_svc(*stop.svc))
                    continue;
            }
        }
        return { stop, ticks };
    }
}

template<class Run, class Continue>
Arm64SliceRun run_arm64_slice(std::uint64_t quantum, std::uint64_t origin,
    Run&& run, Continue&& continue_after_svc)
{
    return run_arm64_slice(quantum, origin, run, continue_after_svc, [] { return false; });
}

} // namespace ilemu::runtime_detail
