// SPDX-License-Identifier: GPL-3.0-or-later
//
// Schedule host-timed press and release events for guest hardware
// buttons.

#pragma once

#include <chrono>
#include <cstddef>
#include <deque>
#include <optional>
#include <vector>

#include "foundation/system_button_input.hpp"

namespace ilemu {

// Keeps a physical button Down event alive for a host-controlled duration and
// emits the matching Up event without involving the window toolkit.
class LiveButtonScheduler {
public:
    void schedule(SystemButtonInput down, std::chrono::milliseconds hold);
    void schedule_press(SystemButton button, std::chrono::milliseconds delay,
        std::chrono::milliseconds hold);
    void schedule_clicks(SystemButton button, std::size_t count);
    [[nodiscard]] std::vector<SystemButtonInput> poll();
    void poll(std::vector<SystemButtonInput>& result);
    [[nodiscard]] bool empty() const { return events_.empty(); }
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point>
    next_deadline() const;

private:
    struct Event {
        std::chrono::steady_clock::time_point deadline;
        SystemButtonInput input;
    };

    std::deque<Event> events_;
};

} // namespace ilemu
