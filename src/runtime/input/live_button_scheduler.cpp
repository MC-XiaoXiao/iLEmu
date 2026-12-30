// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Schedule host-timed press and release events for guest hardware
// buttons.

#include "runtime/live_button_scheduler.hpp"

#include <algorithm>

namespace ilemu {

void LiveButtonScheduler::schedule(
    SystemButtonInput down, std::chrono::milliseconds hold)
{
    if (down.phase != SystemButtonPhase::Down ||
        hold <= std::chrono::milliseconds::zero()) {
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    const auto start = events_.empty()
                           ? now
                           : std::max(now, events_.back().deadline +
                                               std::chrono::milliseconds { 1 });
    events_.push_back(Event { start + hold,
        SystemButtonInput { down.button, SystemButtonPhase::Up } });
}

void LiveButtonScheduler::schedule_press(SystemButton button,
    std::chrono::milliseconds delay, std::chrono::milliseconds hold)
{
    const auto now = std::chrono::steady_clock::now();
    const auto start = events_.empty() ? now
        : std::max(now, events_.back().deadline + std::chrono::milliseconds { 1 });
    const auto down = start + std::max(delay, std::chrono::milliseconds::zero());
    events_.push_back(Event { down, { button, SystemButtonPhase::Down } });
    events_.push_back(Event { down + std::max(hold, std::chrono::milliseconds { 1 }),
        { button, SystemButtonPhase::Up } });
}

void LiveButtonScheduler::schedule_clicks(SystemButton button, std::size_t count)
{
    constexpr auto hold = std::chrono::milliseconds { 120 };
    constexpr auto pause = std::chrono::milliseconds { 60 };
    for (std::size_t click = 0; click < count; ++click)
        schedule_press(button, click == 0 ? std::chrono::milliseconds { 0 } : pause, hold);
}

std::vector<SystemButtonInput> LiveButtonScheduler::poll()
{
    std::vector<SystemButtonInput> result;
    poll(result);
    return result;
}

void LiveButtonScheduler::poll(std::vector<SystemButtonInput>& result)
{
    result.clear();
    if (events_.empty())
        return;
    const auto now = std::chrono::steady_clock::now();
    while (!events_.empty() && events_.front().deadline <= now) {
        result.push_back(events_.front().input);
        events_.pop_front();
    }
}

std::optional<std::chrono::steady_clock::time_point>
LiveButtonScheduler::next_deadline() const
{
    return events_.empty()
               ? std::nullopt
               : std::optional<std::chrono::steady_clock::time_point> {
                     events_.front().deadline
                 };
}

} // namespace ilemu
