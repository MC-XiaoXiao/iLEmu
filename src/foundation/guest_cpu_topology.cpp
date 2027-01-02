// SPDX-License-Identifier: GPL-3.0-or-later
//
// Describe guest-visible processors, instruction capabilities and
// cache topology.

#include "foundation/guest_cpu_topology.hpp"

namespace ilemu {
static_assert(GuestCpuTopology::single_core(400'000'000U,
    GuestCpuPerformanceClass::Legacy,
    guest_cpu_isa::armv6k | guest_cpu_isa::thumb, 1U)
        .valid());

} // namespace ilemu
