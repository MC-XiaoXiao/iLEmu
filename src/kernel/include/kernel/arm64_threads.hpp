/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "foundation/cpu64.hpp"
#include "mach/xnu_scheduler.hpp"

#include <cstdint>
#include <optional>

namespace ilemu {

// N51 bounds a legacy user thread's base priority at 4.
inline constexpr std::int32_t arm64_minimum_user_base_priority = 4;

struct Arm64ThreadStart {
    std::uint32_t slot { };
    Arm64State state;
    std::int32_t priority { xnu::scheduler::default_base_priority };
    XnuThreadQosPolicy qos { };
    bool timeshare { true };
    bool reuse { };
    std::optional<std::int32_t> workqueue_importance { };
};

struct Arm64ThreadSchedule {
    std::optional<XnuThreadId> handoff;
    // The scheduler measures priority depression in execution ticks.
    std::optional<std::uint64_t> depression_ticks;
};

} // namespace ilemu
