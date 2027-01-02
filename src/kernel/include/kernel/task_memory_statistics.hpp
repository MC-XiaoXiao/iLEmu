// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <functional>
#include <optional>

namespace ilemu {
struct TaskMemoryStatistics {
    std::uint64_t virtual_bytes;
    std::uint64_t resident_bytes;
    std::uint64_t maximum_resident_bytes;
};
using TaskMemoryStatisticsQuery =
    std::function<std::optional<TaskMemoryStatistics>(std::uint32_t)>;
} // namespace ilemu
