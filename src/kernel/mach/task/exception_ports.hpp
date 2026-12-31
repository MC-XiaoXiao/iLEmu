// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "kernel/kernel_shared_state.hpp"

namespace ilemu::mach_exception_ports {

[[nodiscard]] std::optional<std::uint32_t> get_locked(
    KernelSharedState& state, KernelSharedState::MachMessage& request);
[[nodiscard]] std::optional<std::uint32_t> thread_set_locked(
    KernelSharedState& state, KernelSharedState::MachMessage& request);
[[nodiscard]] std::optional<std::uint32_t> task_set_locked(
    KernelSharedState& state, KernelSharedState::MachMessage& request);
[[nodiscard]] std::optional<std::uint32_t> host_set_locked(
    KernelSharedState& state, KernelSharedState::MachMessage& request);

} // namespace ilemu::mach_exception_ports
