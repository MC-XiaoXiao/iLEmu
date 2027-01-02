/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "kernel/hid_event_queue.hpp"
#include <atomic>
#include <mutex>

namespace ilemu {

// Firmware controls the sensor's continuous mode and report period. Brightness
// policy belongs to its HID session filters, not this virtual light source.
class HidAmbientLightSensor {
public:
    void open(std::uint64_t now)
    {
        std::lock_guard lock { mutex_ };
        if (open_)
            return;
        open_ = true;
        schedule(now);
    }
    void close()
    {
        std::lock_guard lock { mutex_ };
        if (!open_)
            return;
        open_ = false;
        schedule(0);
    }
    void set_open(bool open, std::uint64_t now)
    {
        std::lock_guard lock { mutex_ };
        if (open_ != open) {
            open_ = open;
            schedule(now);
        }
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
    [[nodiscard]] std::uint64_t schedule_generation() const noexcept
    {
        return schedule_generation_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::optional<std::uint64_t> next_deadline() const
    {
        std::lock_guard lock { mutex_ };
        return next_sample_;
    }
    std::optional<HidEventQueue::Event> sample(
        std::uint64_t now, std::uint32_t lux)
    {
        std::lock_guard lock { mutex_ };
        if (!next_sample_ || now < *next_sample_)
            return std::nullopt;
        last_sample_ = now;
        next_sample_ = now + period_;
        return HidEventQueue::Event { HidEventQueue::AmbientLight { lux },
            now };
    }

private:
    void schedule(std::uint64_t now)
    {
        if (!open_ || !continuous_ || period_ == 0U) {
            last_sample_.reset();
            next_sample_.reset();
        } else {
            // Only the first sample of a stream is immediately due.
            next_sample_ = last_sample_ ? *last_sample_ + period_ : now;
        }
        // A sibling can change the next interrupt without queuing a report.
        schedule_generation_.fetch_add(1, std::memory_order_release);
    }
    mutable std::mutex mutex_;
    std::atomic_uint64_t schedule_generation_ { };
    bool open_ { };
    bool continuous_ { };
    std::uint64_t period_ { 100'000'000U };
    std::optional<std::uint64_t> last_sample_;
    std::optional<std::uint64_t> next_sample_;
};

} // namespace ilemu
