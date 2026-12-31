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
    static constexpr auto calm_period = std::chrono::seconds(15);
    static constexpr std::size_t pages_per_tick = 256;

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
        std::optional<Clock::time_point> first_ui_frame, Clock::time_point last_activity) noexcept
    {
        return first_ui_frame && now - std::max(*first_ui_frame, last_activity) >= calm_period;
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
