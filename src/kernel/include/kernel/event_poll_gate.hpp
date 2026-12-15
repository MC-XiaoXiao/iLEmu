// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>

namespace ilemu {

// One serial scheduler publishes negative observations. Any producer may
// invalidate one, including while the scheduler is assembling the snapshot.
class EventPollGate {
public:
    enum Interest : std::uint8_t { Io = 1, Hid = 2, All = Io | Hid };
    static constexpr auto never = std::numeric_limits<std::uint64_t>::max();
    static constexpr auto no_probe = std::numeric_limits<std::int64_t>::max();

    struct Epoch {
        std::uint64_t io, hid, receivers;
        bool operator==(const Epoch&) const = default;
    };

    static std::int64_t host_ns(std::chrono::steady_clock::time_point time) noexcept
    {
        return time == std::chrono::steady_clock::time_point::max() ? no_probe :
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                time.time_since_epoch()).count();
    }

    void invalidate() noexcept
    {
        // Defeat the publisher's CAS before restoring interest. Otherwise a
        // publisher could narrow the mask between the two invalidation stores.
        poll_after_.store(0, std::memory_order_release);
        poll_shared_interest_.store(All, std::memory_order_release);
    }

    void begin() noexcept
    {
        poll_after_.exchange(never, std::memory_order_acq_rel);
    }

    void publish(std::uint64_t guest, std::int64_t host, std::uint8_t interest) noexcept
    {
        poll_host_after_ns_.store(host, std::memory_order_relaxed);
        poll_shared_interest_.store(interest, std::memory_order_release);
        auto expected = never;
        // A racing invalidate wins even when it preceded the interest store.
        if (!poll_after_.compare_exchange_strong(expected, guest, std::memory_order_release))
            poll_shared_interest_.store(All, std::memory_order_release);
    }

    [[nodiscard]] bool due(std::uint64_t guest, std::int64_t host) const noexcept
    {
        return poll_after_.load(std::memory_order_acquire) <= guest ||
            poll_host_after_ns_.load(std::memory_order_relaxed) <= host;
    }

    [[nodiscard]] bool interested(Interest interest) const noexcept
    {
        return (poll_shared_interest_.load(std::memory_order_acquire) & interest) != 0;
    }

private:
    static_assert(std::atomic_uint8_t::is_always_lock_free);
    std::atomic_uint64_t poll_after_ { 0 };
    std::atomic_int64_t poll_host_after_ns_ { no_probe };
    std::atomic_uint8_t poll_shared_interest_ { All };
};

} // namespace ilemu
