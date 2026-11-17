/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "kernel/hid_event_queue.hpp"
#include <mutex>

namespace ilemu {

// Firmware controls the sensor's continuous mode and report period. Brightness
// policy belongs to its HID session filters, not this virtual light source.
class HidAmbientLightSensor {
public:
    void open(std::uint64_t now)
    {
        std::lock_guard lock { mutex_ };
        open_ = true;
        schedule(now);
    }
    void close()
    {
        std::lock_guard lock { mutex_ };
        open_ = false;
        set_deadline(std::nullopt);
    }
    void set_continuous(bool enabled, std::uint64_t now)
    {
        std::lock_guard lock { mutex_ };
        if (continuous_ == enabled)
            return;
        continuous_ = enabled;
        schedule(now);
    }
    void set_report_interval(std::uint32_t microseconds, std::uint64_t now)
    {
        std::lock_guard lock { mutex_ };
        const auto period = static_cast<std::uint64_t>(microseconds) * 1'000U;
        if (period_ == period)
            return;
        period_ = period;
        schedule(now);
    }
    [[nodiscard]] std::optional<std::uint64_t> next_deadline() const
    {
        std::lock_guard lock { mutex_ };
        return next_sample_;
    }
    [[nodiscard]] std::uint64_t deadline_generation() const
    {
        std::lock_guard lock { mutex_ };
        return deadline_generation_;
    }
    std::optional<HidEventQueue::Event> sample(
        std::uint64_t now, std::uint32_t lux)
    {
        std::lock_guard lock { mutex_ };
        if (!next_sample_ || now < *next_sample_)
            return std::nullopt;
        set_deadline(now + period_);
        return HidEventQueue::Event { HidEventQueue::AmbientLight { lux },
            now };
    }

private:
    void set_deadline(std::optional<std::uint64_t> deadline)
    {
        if (next_sample_ != deadline) {
            next_sample_ = deadline;
            ++deadline_generation_;
        }
    }
    void schedule(std::uint64_t now)
    {
        set_deadline(open_ && continuous_ && period_ != 0U
                           ? std::optional { now }
                           : std::nullopt);
    }
    mutable std::mutex mutex_;
    bool open_ { };
    bool continuous_ { };
    std::uint64_t period_ { 100'000'000U };
    std::optional<std::uint64_t> next_sample_;
    std::uint64_t deadline_generation_ { };
};

} // namespace ilemu
