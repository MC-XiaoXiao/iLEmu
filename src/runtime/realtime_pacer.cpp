// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Pace guest monotonic time against host time using the selected
// device policy.

#include "runtime/realtime_pacer.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>

namespace ilemu {

RealtimePacer::RealtimePacer(DeviceMonotonicTime initial_device_monotonic_time,
    std::uint32_t host_nanoseconds_per_device_nanosecond)
    : initial_device_monotonic_time_ { initial_device_monotonic_time }
    , host_nanoseconds_per_device_nanosecond_ {
          std::max<std::uint32_t>(host_nanoseconds_per_device_nanosecond, 1U) }
    , initial_host_time_ { std::chrono::steady_clock::now() }
{
}

DeviceMonotonicTime RealtimePacer::allowed_device_monotonic_time() const
{
    return device_time_at(std::chrono::steady_clock::now());
}

DeviceMonotonicTime RealtimePacer::device_time_at(
    std::chrono::steady_clock::time_point host_time) const
{
    // iPhone OS 1.0's mach_timebase_info is exposed as 1:1, so one Mach
    // absolute-time unit is one nanosecond in the compatibility kernel.
    const auto elapsed =
        std::max(host_time - initial_host_time_,
            std::chrono::steady_clock::duration::zero());
    const auto elapsed_nanoseconds =
        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
    auto positive_elapsed = static_cast<std::uint64_t>(elapsed_nanoseconds);
    if (host_nanoseconds_per_device_nanosecond_ != 1U)
        positive_elapsed /= host_nanoseconds_per_device_nanosecond_;
    if (positive_elapsed > std::numeric_limits<DeviceMonotonicTime>::max() -
                               initial_device_monotonic_time_) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return initial_device_monotonic_time_ + positive_elapsed;
}

std::chrono::nanoseconds RealtimePacer::delay_until(
    DeviceMonotonicTime device_monotonic_time) const
{
    if (device_monotonic_time <= initial_device_monotonic_time_)
        return std::chrono::nanoseconds::zero();
    const auto allowed = allowed_device_monotonic_time();
    if (device_monotonic_time <= allowed) {
        return std::chrono::nanoseconds::zero();
    }
    const auto delay = device_monotonic_time - allowed;
    const auto maximum =
        static_cast<std::uint64_t>(std::chrono::nanoseconds::max().count());
    if (host_nanoseconds_per_device_nanosecond_ == 1U)
        return std::chrono::nanoseconds { static_cast<std::int64_t>(std::min(delay, maximum)) };
    if (delay > maximum / host_nanoseconds_per_device_nanosecond_)
        return std::chrono::nanoseconds::max();
    return std::chrono::nanoseconds {
        static_cast<std::chrono::nanoseconds::rep>(
            delay * host_nanoseconds_per_device_nanosecond_)
    };
}

std::chrono::steady_clock::time_point RealtimePacer::host_deadline_for(
    DeviceMonotonicTime device_monotonic_time) const
{
    if (device_monotonic_time <= initial_device_monotonic_time_)
        return initial_host_time_;
    const auto delta = device_monotonic_time - initial_device_monotonic_time_;
    constexpr auto latest = std::chrono::steady_clock::time_point::max();
    const auto maximum = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(latest - initial_host_time_).count());
    const auto limit = host_nanoseconds_per_device_nanosecond_ == 1U
        ? maximum : maximum / host_nanoseconds_per_device_nanosecond_;
    if (delta > limit)
        return latest;
    return initial_host_time_ +
           std::chrono::nanoseconds { static_cast<std::int64_t>(
               delta * host_nanoseconds_per_device_nanosecond_) };
}

std::chrono::nanoseconds RealtimePacer::limit_delay(
    std::chrono::nanoseconds delay,
    std::optional<std::chrono::steady_clock::time_point> host_deadline) const
{
    if (delay <= std::chrono::nanoseconds::zero() || !host_deadline)
        return std::max(delay, std::chrono::nanoseconds::zero());
    const auto until_host_deadline =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            *host_deadline - std::chrono::steady_clock::now());
    return std::min(
        delay, std::max(until_host_deadline, std::chrono::nanoseconds::zero()));
}

} // namespace ilemu
