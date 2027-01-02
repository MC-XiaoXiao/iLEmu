/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "foundation/address_space.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <chrono>
#include <optional>
#include <string_view>

namespace ilemu::runtime_detail {

// Coordinator inputs are sampled once per maintenance tick. Share the page
// budget across the selected idle tasks, including incompressible attempts.
struct NativeResidencyPolicy {
    using Clock = std::chrono::steady_clock;
    // A slow periodic redraw (e.g. the live Clock icon) should not keep
    // renewing the idle timer once the interaction and animation have ended.
    static constexpr bool active_display_submission(Clock::time_point now,
        Clock::time_point previous, Clock::time_point last_input, bool interacting) noexcept
    {
        return interacting || now - last_input < std::chrono::milliseconds { 1200 } ||
            now - previous < std::chrono::milliseconds { 32 };
    }

    static constexpr auto calm_period = std::chrono::seconds(15);
    static constexpr auto settle_interval = std::chrono::seconds { 8 };
    static constexpr auto daemon_settle_interval = std::chrono::seconds { 8 };
    // Detached sweeps have no runner exchange. Schedule them independently
    // of the slower runner-detach cadence, one bounded slice per quiet tick.
    static constexpr auto sweep_interval = std::chrono::milliseconds { 20 };
    static constexpr auto sweep_quiet_period = std::chrono::milliseconds { 600 };
    static constexpr std::size_t pages_per_tick = 128;
    // Leave headroom above the runner pool's hard floor. At the floor
    // trim_for_idle falls back to synchronous mirror eviction.
    static constexpr std::size_t runner_target = 48;
    static constexpr std::size_t pressure_target = 36;
    static constexpr std::size_t early_attachment = 64;
    static constexpr std::size_t high_attachment = 80;
    static constexpr auto quiet_period = std::chrono::milliseconds { 850 };
    static constexpr auto fast_quiet_period = std::chrono::milliseconds { 400 };
    static constexpr auto reattach_cooldown = std::chrono::seconds { 180 };
    // Recheck at the end of the provider and thread scans. A wake or
    // detach in progress cannot be a candidate for either operation.
    static constexpr bool can_trim(NativeRunnerState state, bool sweep) noexcept
    {
        return state == (sweep ? NativeRunnerState::Hibernated : NativeRunnerState::Attached);
    }
    static constexpr auto idle_age(bool pressure, std::size_t attached) noexcept
    {
        return std::chrono::seconds { pressure ? 6 : attached > high_attachment ? 12 :
            attached > early_attachment ? 18 : 25 };
    }
    static constexpr auto slice = std::chrono::microseconds { 500 };
    static constexpr auto pressure_window = std::chrono::seconds { 15 };
    static constexpr auto interval(bool pressure, std::size_t attached, std::size_t private_pages) noexcept
    {
        constexpr auto high_water = 128U * 1024 * 1024 / guest_memory_page_size;
        const bool reclaiming = attached > runner_target || private_pages >= high_water;
        // Drain a large boot surplus at the pressure cadence, retaining
        // the ordinary idle age and one runner per bounded maintenance turn.
        return std::chrono::milliseconds { pressure || attached > high_attachment ? 40 :
            reclaiming ? 100 : 200 };
    }

    // The control owner refreshes the current application and starts its
    // grace period on departure, even after a long foreground session.
    class RecentApplications {
        struct Entry {
            std::uint32_t pid {};
            Clock::time_point until {};
        };
        std::array<Entry, 3> recent_ {};
        std::uint32_t current_ {};

    public:
        void observe(std::uint32_t pid, Clock::time_point now)
        {
            if (current_ == pid)
                return;
            if (current_)
                recent_.front().until = now + std::chrono::seconds { 60 };
            current_ = pid;
            if (!pid)
                return;
            auto slot = std::find_if(recent_.begin(), recent_.end(),
                [pid](const Entry& entry) { return entry.pid == pid; });
            if (slot == recent_.end())
                --slot;
            std::move_backward(recent_.begin(), slot, slot + 1);
            recent_.front() = { pid, Clock::time_point::max() };
        }

        bool retains(std::uint32_t pid, Clock::time_point now) const
        {
            return pid && std::any_of(recent_.begin(), recent_.end(),
                [=](const Entry& entry) { return entry.pid == pid && now < entry.until; });
        }
    };

    struct Process {
        std::string_view name;
        bool foreground {}, input {}, display {}, active_ipc_provider {};
    };

    static constexpr bool protected_process(const Process& process) noexcept
    {
        const auto name = process.name.substr(process.name.find_last_of('/') + 1);
        return name == "SpringBoard" || name == "backboardd" || name == "launchd" ||
            process.foreground || process.input || process.display || process.active_ipc_provider;
    }

    static constexpr bool boot_settled(Clock::time_point now,
        std::optional<Clock::time_point> first_ui_frame) noexcept
    {
        return first_ui_frame && now - *first_ui_frame >= settle_interval;
    }

    static constexpr bool boot_settled(Clock::time_point now,
        std::optional<Clock::time_point> first_ui_frame, Clock::time_point last_activity) noexcept
    {
        return boot_settled(now, first_ui_frame) && now - last_activity >= quiet_period;
    }

    static constexpr std::size_t compression_budget(bool settled, const Process& process,
        std::size_t remaining = pages_per_tick) noexcept
    {
        return settled && !protected_process(process) ? std::min(remaining, pages_per_tick) : 0;
    }

    static constexpr Clock::duration retry_cooldown(NativeTrimStatus status) noexcept
    {
        using namespace std::chrono_literals;
        switch (status) {
        case NativeTrimStatus::Busy: return 250ms;
        case NativeTrimStatus::ExclusiveTracking: return 1s;
        case NativeTrimStatus::ProtectedMapping:
        case NativeTrimStatus::RunnerFloor: return 5s;
        case NativeTrimStatus::DirtyPublicationFailed:
        case NativeTrimStatus::Cooldown: return calm_period;
        default: return Clock::duration::zero();
        }
    }
};

}
