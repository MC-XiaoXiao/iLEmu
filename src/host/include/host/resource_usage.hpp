// SPDX-License-Identifier: GPL-3.0-or-later
//
// Sample host process CPU, memory and storage resource usage.

#pragma once

#include "foundation/host_memory.hpp"

namespace ilemu {

[[nodiscard]] HostMemorySnapshot host_memory_snapshot();
[[nodiscard]] HostMemoryBudgetSnapshot host_memory_budget_snapshot();
[[nodiscard]] std::uint64_t host_thread_cpu_time_nanoseconds();

} // namespace ilemu
