/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "foundation/cpu64.hpp"
#include "mach/xnu_scheduler.hpp"

#include <cstdint>
#include <optional>

namespace ilemu {

struct Arm64ThreadStart {
    std::uint32_t slot { };
    Arm64State state;
    std::int32_t priority { xnu::scheduler::default_base_priority };
    bool timeshare { true };
    bool reuse { };
};

struct Arm64ThreadSchedule {
    std::optional<XnuThreadId> handoff;
    // The scheduler measures priority depression in execution ticks.
    std::optional<std::uint64_t> depression_ticks;
};

} // namespace ilemu
