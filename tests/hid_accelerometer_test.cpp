// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/hid_accelerometer.hpp"

#include <stdexcept>

int main()
{
    using namespace ilemu;
    constexpr auto sensor = MotionSensor::Acceleration;
    SensorInput input;
    input.set_available(sensor, true);
    HidAccelerometer hid;
    hid.start(0);
    const auto sample = [&](std::uint64_t ms) {
        return hid.sample(ms * 1'000'000, &input, DisplayOrientation::Portrait, true);
    };
    if (sample(100) || !input.publish(sensor, { { 0, 0, -1 }, 10 }) ||
        sample(119) || !sample(120) || sample(140) || hid.next_deadline() != 160'000'000)
        throw std::runtime_error("duplicate or missing accelerometer report");
    if (!input.publish(sensor, { { 1, 0, 0 }, 20 }) || !sample(160) ||
        !hid.sample(180'000'000, &input))
        throw std::runtime_error("new reading or periodic native report lost");
    hid.stop();
    if (sample(300))
        throw std::runtime_error("stopped sensor delivered a report");
    hid.start(300'000'000);
    if (!sample(400))
        throw std::runtime_error("reopened sensor lost initial reading");
    input.set_available(sensor, false);
    if (!sample(420) || sample(440) || !sample(520))
        throw std::runtime_error("virtual gravity cadence changed");
}
