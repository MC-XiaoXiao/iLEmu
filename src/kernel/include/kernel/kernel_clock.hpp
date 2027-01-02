// SPDX-License-Identifier: GPL-3.0-or-later
//
// Implement guest Mach clock services and clock-related message
// replies.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/mach/clock.defs
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/kern/clock.c

#pragma once

#include <cstdint>
#include <optional>

namespace ilemu {

struct KernelSharedState;
// The caller holds KernelSharedState::mach_mutex for every locked operation.
void cancel_clock_alarms_locked(
    KernelSharedState& state, std::uint32_t reply_object);

[[nodiscard]] std::optional<std::uint64_t> next_clock_alarm_deadline_locked(
    const KernelSharedState& state);

void deliver_due_clock_alarms_locked(
    KernelSharedState& state, std::uint64_t deadline);

} // namespace ilemu
