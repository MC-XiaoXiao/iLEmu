// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "kernel/kernel_shared_state.hpp"

namespace ilemu::host_mig {

[[nodiscard]] std::optional<std::uint32_t> set_special_port_locked(
    KernelSharedState& state, KernelSharedState::MachMessage& request);

} // namespace ilemu::host_mig
