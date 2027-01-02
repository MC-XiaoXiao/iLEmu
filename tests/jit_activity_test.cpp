// SPDX-License-Identifier: GPL-3.0-or-later
#include "resource_policy.hpp"

#include <stdexcept>

int main()
{
    using namespace std::chrono_literals;
    using ilemu::runtime_detail::JitCacheActivity;
    JitCacheActivity activity;
    const JitCacheActivity::Clock::time_point start {};
    const auto due = [&](auto elapsed, bool suspended = true) {
        return activity.suspended_retirement_due(start + elapsed, suspended);
    };
    if (due(1h))
        throw std::runtime_error("unexecuted image selected");
    activity.note_execution(start);
    if (activity.suspended_retirement_deadline(true) != start + 30s ||
        activity.suspended_retirement_deadline(false))
        throw std::runtime_error("incorrect suspended wake deadline");
    if (due(29s) || due(1h, false) || !due(30s))
        throw std::runtime_error("suspension or app switching grace ignored");
    activity.note_full_retirement(start + 30s);
    if (due(1h))
        throw std::runtime_error("retired twice");
    activity.note_execution(start + 31s);
    if (activity.suspended_retirement_deadline(true) != start + 61s)
        throw std::runtime_error("stale suspended wake deadline");
    if (due(60s) || !due(61s))
        throw std::runtime_error("resume did not reset idle interval");
}
