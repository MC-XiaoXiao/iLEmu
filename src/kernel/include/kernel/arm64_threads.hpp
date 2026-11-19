/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "foundation/cpu64.hpp"
#include "mach/xnu_scheduler.hpp"

#include <cstdint>

namespace ilemu {

struct Arm64ThreadStart {
    std::uint32_t slot { };
    Arm64State state;
    std::int32_t priority { xnu::scheduler::default_base_priority };
    bool timeshare { true };
};

} // namespace ilemu
