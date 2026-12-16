// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Sample the stationary virtual device in HID's gravity units.

#pragma once

#include "kernel/hid_event_queue.hpp"
#include "foundation/display_geometry.hpp"
#include "foundation/sensor_input.hpp"

namespace ilemu {

class HidAccelerometer {
public:
    void start(std::uint64_t now)
    {
        next_sample_ = now + sample_period;
        last_sample_timestamp_ = 0;
    }
    void stop() { next_sample_.reset(); }

    [[nodiscard]] std::optional<std::uint64_t> next_deadline() const
    {
        return next_sample_;
    }

    [[nodiscard]] std::optional<HidEventQueue::Event> sample(
        std::uint64_t now, const SensorInput* input = nullptr,
        DisplayOrientation orientation = DisplayOrientation::Portrait,
        bool fresh_only = false)
    {
        if (!next_sample_ || now < *next_sample_)
            return std::nullopt;
        // Missed samples are not replayed in a burst. A real sensor with no
        // fresh reading must not be replaced with a fabricated stationary one.
        next_sample_ = now + sample_period;
        if (input && input->available(MotionSensor::Acceleration)) {
            next_sample_ = now + 20'000'000U;
            const auto sample = input->motion(MotionSensor::Acceleration);
            // The Android mailbox keeps a stationary reading for up to two
            // seconds. Poll at full rate for motion, but don't run another
            // guest callback for the same hardware report in accelerated mode.
            if (!sample || (fresh_only && sample->timestamp_ns == last_sample_timestamp_))
                return std::nullopt;
            last_sample_timestamp_ = sample->timestamp_ns;
            return HidEventQueue::Event { HidEventQueue::Acceleration {
                sample->value[0], sample->value[1], sample->value[2] }, now };
        }
        last_sample_timestamp_ = 0;
        // The stationary virtual device follows the displayed panel. HID
        // axes remain in native portrait coordinates, even in landscape.
        HidEventQueue::Acceleration gravity { 0.0F, -1.0F, 0.0F };
        switch (orientation) {
        case DisplayOrientation::Portrait:
            break;
        case DisplayOrientation::PortraitUpsideDown:
            gravity.y = 1.0F;
            break;
        case DisplayOrientation::LandscapeLeft:
            gravity = { 1.0F, 0.0F, 0.0F };
            break;
        case DisplayOrientation::LandscapeRight:
            gravity = { -1.0F, 0.0F, 0.0F };
            break;
        }
        return HidEventQueue::Event { gravity, now };
    }

private:
    // A low-rate hardware stream also serves clients that have not requested
    // a service-specific report interval. This is guest monotonic time in ns.
    static constexpr std::uint64_t sample_period = 100'000'000U;
    std::optional<std::uint64_t> next_sample_;
    std::uint64_t last_sample_timestamp_ { };
};

} // namespace ilemu
