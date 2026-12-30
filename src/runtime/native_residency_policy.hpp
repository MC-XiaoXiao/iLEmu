/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "foundation/address_space.hpp"
#include <algorithm>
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
