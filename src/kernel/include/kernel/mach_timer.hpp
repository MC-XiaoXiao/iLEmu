// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstdint>
#include <utility>

namespace ilemu {
struct KernelSharedState;
class Output;

namespace mach_timer {

    // Callers serialize with KernelSharedState::mach_mutex.
    std::uint32_t create_locked(
        KernelSharedState& state, std::uint32_t pid, Output& output);
    std::uint32_t destroy_locked(
        KernelSharedState& state, std::uint32_t pid, std::uint32_t name);
    std::uint32_t arm_locked(KernelSharedState& state, std::uint32_t pid,
        std::uint32_t name, std::uint64_t absolute_time,
        std::uint64_t time_nanoseconds, Output& output);
    // Return the Mach status and the canceled guest absolute time.
    std::pair<std::uint32_t, std::uint64_t> cancel_locked(
        KernelSharedState& state, std::uint32_t pid, std::uint32_t name);
    void deliver_due_locked(
        KernelSharedState& state, std::uint64_t now, Output& output);

} // namespace mach_timer
} // namespace ilemu
