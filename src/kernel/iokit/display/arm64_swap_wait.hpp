// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "kernel/arm64_display_resources.hpp"
#include "kernel/kernel_shared_state.hpp"

namespace ilemu::kernel_iokit::display {

[[nodiscard]] bool arm64_swap_wait_pending_locked(const KernelSharedState& state,
    Arm64DisplayResources::SwapWaitKind kind, std::uint32_t token);
void defer_arm64_swap_wait_locked(KernelSharedState& state,
    KernelSharedState::MachMessage& request, std::uint32_t token,
    Arm64DisplayResources::SwapWaitKind kind, std::uint32_t timeout_ms);
void complete_arm64_swap_waits_locked(KernelSharedState& state);
void cancel_arm64_swap_waits_locked(
    KernelSharedState& state, std::uint32_t connection);

} // namespace ilemu::kernel_iokit::display
