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
