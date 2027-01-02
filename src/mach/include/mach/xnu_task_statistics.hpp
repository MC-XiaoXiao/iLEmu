// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <functional>
#include <optional>
namespace ilemu {
// Host HLE time is not guest kernel CPU time.
struct XnuTaskStatistics {
    std::uint64_t terminated_user_ticks { };
    std::uint64_t live_user_ticks { };
    std::uint64_t live_user_microseconds { };
    std::uint32_t ticks_per_second { };
    std::uint32_t context_switches { };
};
using TaskStatisticsQuery =
    std::function<std::optional<XnuTaskStatistics>(std::uint32_t, bool)>;
}
