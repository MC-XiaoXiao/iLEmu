/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "foundation/cpu64.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace ilemu::runtime_detail {

struct Arm64SliceRun {
    Cpu64RunResult stop;
    std::uint64_t ticks;
};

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

template<class Run, class Continue>
Arm64SliceRun run_arm64_slice(std::uint64_t quantum, std::uint64_t origin,
    Run&& run, Continue&& continue_after_svc)
{
    auto stop = run(quantum, origin);
    auto ticks = stop.ticks_consumed;
    while (stop.svc && stop.reason == Dynarmic::HaltReason::UserDefined1 &&
           !stop.fault && !stop.exception && stop.ticks_consumed != 0 &&
           ticks < quantum && continue_after_svc(*stop.svc)) {
        const auto elapsed = std::min(ticks, std::numeric_limits<std::uint64_t>::max() - origin);
        stop = run(quantum - ticks, origin + elapsed);
        ticks += stop.ticks_consumed;
    }
    return { stop, ticks };
}

} // namespace ilemu::runtime_detail
