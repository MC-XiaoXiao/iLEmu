// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Schedule complete live-control gestures against the host steady
// clock.

#include "runtime/live_touch_scheduler.hpp"

#include <algorithm>

namespace ilemu {

void LiveTouchScheduler::schedule(std::span<const LiveTouchEvent> gesture)
{
    if (gesture.empty())
        return;

    const auto now = std::chrono::steady_clock::now();
    const auto start = events_.empty()
                           ? now
                           : std::max(now, events_.back().deadline +
                                               std::chrono::milliseconds { 1 });
    for (const auto& event : gesture) {
        events_.push_back(Event { start + event.delay, event.input });
    }
}

std::vector<TouchInput> LiveTouchScheduler::poll()
{
    std::vector<TouchInput> result;
    poll(result);
    return result;
}

void LiveTouchScheduler::poll(std::vector<TouchInput>& result)
{
    result.clear();
    if (events_.empty())
        return;
    const auto now = std::chrono::steady_clock::now();
    while (!events_.empty() && events_.front().deadline <= now) {
        const auto& event = events_.front();
        auto input = event.input;
        input.host_sample_time = event.deadline;
        result.push_back(input);
        events_.pop_front();
    }
}

std::optional<std::chrono::steady_clock::time_point>
LiveTouchScheduler::next_deadline() const
{
    return events_.empty()
               ? std::nullopt
               : std::optional<std::chrono::steady_clock::time_point> {
                     events_.front().deadline
                 };
}

} // namespace ilemu
