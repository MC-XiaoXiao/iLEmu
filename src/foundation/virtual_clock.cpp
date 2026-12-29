// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Maintain guest monotonic and calendar time and convert between
// device time domains.

#include "foundation/virtual_clock.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>

namespace ilemu {
namespace {

    constexpr std::uint64_t maximum_positive_offset =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

    std::int64_t calendar_offset(
        std::uint64_t calendar_time, std::uint64_t monotonic_time)
    {
        if (calendar_time >= monotonic_time) {
            return static_cast<std::int64_t>(std::min(
                calendar_time - monotonic_time, maximum_positive_offset));
        }
        const auto magnitude = monotonic_time - calendar_time;
        if (magnitude > maximum_positive_offset) {
            return std::numeric_limits<std::int64_t>::min();
        }
        return -static_cast<std::int64_t>(magnitude);
    }

} // namespace

VirtualClock::VirtualClock(std::uint64_t initial_time)
    : now_ { initial_time }
    , wall_time_offset_ { calendar_offset(
          default_wall_time_epoch_seconds * nanoseconds_per_second,
          initial_time) }
{
}

void VirtualClock::set_counter_source(CounterSource source,
    std::optional<execution::ClockOrigin> origin)
{
    counter_source_ = std::move(source);
    origin_ = counter_source_ ? origin : std::nullopt;
}

std::optional<execution::ClockOrigin> VirtualClock::counter_origin() const
{
    auto origin = origin_;
    if (!origin)
        return std::nullopt;
    // advance_to() can put the counter ahead of the host. Move both sides
    // of the origin by the same amount, preserving the monotonic floor.
    const auto floor = now_.load(std::memory_order_relaxed);
    if (floor > origin->value_ns) {
        const auto delta = floor - origin->value_ns;
        if (delta > std::numeric_limits<std::uint64_t>::max() - origin->host_ns)
            return std::nullopt;
        origin->host_ns += delta;
        origin->value_ns = floor;
    }
    return origin;
}

std::optional<execution::ClockOrigin> VirtualClock::wall_time_origin() const
{
    auto origin = counter_origin();
    const auto offset = wall_time_offset_.load(std::memory_order_relaxed);
    // Leave negative adjustments on the owner: clamping at zero and
    // saturation of the underlying counter precede the calendar offset.
    if (!origin || offset < 0)
        return std::nullopt;
    origin->value_ns += std::min(static_cast<std::uint64_t>(offset),
        std::numeric_limits<std::uint64_t>::max() - origin->value_ns);
    return origin;
}

std::uint64_t VirtualClock::sample_host_ns() const noexcept
{
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (ns <= 0)
        return 0;
    const auto sample = static_cast<std::uint64_t>(ns);
    auto previous = last_verified_host_ns();
    while (previous < sample && !last_verified_host_ns_.compare_exchange_weak(
        previous, sample, std::memory_order_relaxed)) { }
    return sample;
}

std::uint64_t VirtualClock::now() const
{
    if (!counter_source_)
        return now_.load(std::memory_order_relaxed);
    return observe_counter(counter_source_());
}

std::uint64_t VirtualClock::observe_counter(std::uint64_t sampled) const
{
    auto current = now_.load(std::memory_order_relaxed);
    while (current < sampled &&
           !now_.compare_exchange_weak(current, sampled, std::memory_order_relaxed)) { }
    return std::max(current, sampled);
}

std::uint64_t VirtualClock::wall_time() const
{
    const auto monotonic_time = now();
    const auto offset = wall_time_offset_.load(std::memory_order_relaxed);
    if (offset < 0) {
        const auto magnitude =
            offset == std::numeric_limits<std::int64_t>::min()
                ? maximum_positive_offset + 1U
                : static_cast<std::uint64_t>(-offset);
        return monotonic_time > magnitude ? monotonic_time - magnitude : 0;
    }
    const auto positive_offset = static_cast<std::uint64_t>(offset);
    if (monotonic_time >
        std::numeric_limits<std::uint64_t>::max() - positive_offset) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return positive_offset + monotonic_time;
}

std::uint64_t VirtualClock::boot_time() const
{
    const auto offset = wall_time_offset_.load(std::memory_order_relaxed);
    return offset > 0 ? static_cast<std::uint64_t>(offset) : 0U;
}

void VirtualClock::set_wall_time(std::uint64_t unix_time_nanoseconds)
{
    wall_time_offset_.store(calendar_offset(unix_time_nanoseconds, now()),
        std::memory_order_relaxed);
}

void VirtualClock::synchronize_wall_time(std::uint64_t unix_time_nanoseconds)
{
    set_wall_time(unix_time_nanoseconds);
}

std::uint64_t VirtualClock::tick(std::uint64_t increment)
{
    return now_.fetch_add(increment, std::memory_order_relaxed) + increment;
}

void VirtualClock::advance_to(std::uint64_t deadline)
{
    auto current = now();
    while (current < deadline && !now_.compare_exchange_weak(current, deadline,
                                     std::memory_order_relaxed)) { }
}

} // namespace ilemu
