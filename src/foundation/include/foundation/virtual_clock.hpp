// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Maintain guest monotonic and calendar time and convert between
// device time domains.

#pragma once

#include "execution/clock_origin.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>

namespace ilemu {

// Process-shared hardware clock model. The monotonic counter drives scheduler
// waits and never changes discontinuously; the calendar is a separately
// adjustable RTC offset that advances from the same counter.
class VirtualClock {
public:
    static constexpr std::uint64_t default_initial_time = 1'000'000;
    static constexpr std::uint64_t default_wall_time_epoch_seconds =
        1'180'000'000;
    static constexpr std::uint64_t nanoseconds_per_second = 1'000'000'000;
    // Rescale absolute counters in one step so repeated advances retain the
    // fractional tick. Deadline conversion rounds toward the next tick.
    static constexpr std::uint64_t scale_ticks(std::uint64_t ticks,
        std::uint32_t source_hz, std::uint32_t target_hz, bool round_up = false)
    {
        const auto numerator = static_cast<__uint128_t>(ticks) * target_hz;
        const auto result = (numerator + (round_up ? source_hz - 1U : 0U)) /
            source_hz;
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        return result > maximum ? maximum : static_cast<std::uint64_t>(result);
    }

    static constexpr std::uint64_t counter_nanoseconds(
        std::uint64_t ticks, std::uint32_t frequency)
    {
        constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
        const auto seconds = ticks / frequency;
        if (seconds > maximum / nanoseconds_per_second)
            return maximum;
        const auto whole = seconds * nanoseconds_per_second;
        const auto fraction =
            (ticks % frequency) * nanoseconds_per_second / frequency;
        return fraction <= maximum - whole ? whole + fraction : maximum;
    }

    explicit VirtualClock(std::uint64_t initial_time = default_initial_time);

    using CounterSource = std::function<std::uint64_t()>;
    // Configure while CPUs are idle. A source supplies the same absolute-time
    // domain as advance_to(); no source retains deterministic stepped time.
    void set_counter_source(CounterSource source,
        std::optional<execution::ClockOrigin> origin = std::nullopt);
    // For a serial execution window with no time adjustments. Refresh after
    // every kernel boundary, including changes to the guest calendar.
    [[nodiscard]] std::optional<execution::ClockOrigin> counter_origin() const;
    [[nodiscard]] std::optional<execution::ClockOrigin> wall_time_origin() const;
    [[nodiscard]] std::uint64_t now() const;
    // Apply the same monotonic floor to a caller-sampled counter.
    [[nodiscard]] std::uint64_t observe_counter(std::uint64_t sampled) const;
    [[nodiscard]] std::uint64_t last_sampled_now() const noexcept { return now_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t last_verified_host_ns() const noexcept
    {
        return last_verified_host_ns_.load(std::memory_order_relaxed);
    }
    std::uint64_t sample_host_ns() const noexcept;
    [[nodiscard]] std::uint64_t wall_time() const;
    // Calendar time at monotonic zero; follows RTC adjustments atomically.
    [[nodiscard]] std::uint64_t boot_time() const;
    void set_wall_time(std::uint64_t unix_time_nanoseconds);
    // Retained for deterministic fixtures that seed a known calendar value.
    void synchronize_wall_time(std::uint64_t unix_time_nanoseconds);
    std::uint64_t tick(std::uint64_t increment);
    void advance_to(std::uint64_t deadline);

private:
    CounterSource counter_source_;
    std::optional<execution::ClockOrigin> origin_;
    mutable std::atomic_uint64_t now_;
    mutable std::atomic_uint64_t last_verified_host_ns_ { };
    std::atomic_int64_t wall_time_offset_;
};

} // namespace ilemu
