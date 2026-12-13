// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <SDL.h>

#include <cstdint>
#include <functional>

namespace ilemu::android_touch_timing {

// TimedTouchSurface tags SDL2 finger-up events for cancelled Android contacts.
inline constexpr float cancelled_pressure = -1.0F;

bool begin_live_batch();
void annotate(SDL_TouchID device, SDL_FingerID finger, Uint32 type,
    std::int64_t source_ns, float x, float y);
void finish();
// Wake the event owner after a complete Android batch has reached SDL.
// Clearing the callback waits for an in-flight notification.
void set_batch_wake(std::function<void()> wake);

class EventWatch {
public:
    EventWatch() = default;
    EventWatch(const EventWatch&) = delete;
    EventWatch& operator=(const EventWatch&) = delete;
    ~EventWatch();

    void start();
    void stop();

private:
    bool active_ { };
};

} // namespace ilemu::android_touch_timing
