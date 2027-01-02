// SPDX-License-Identifier: GPL-3.0-or-later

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
