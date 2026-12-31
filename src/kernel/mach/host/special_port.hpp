// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "kernel/kernel_shared_state.hpp"

namespace ilemu::host_mig {

// XNU host_special_ports.h reserves slots 0-7 for kernel services.
// Darwin 14 added the coalition slot. Darwin 15 extends through containerd.
[[nodiscard]] inline std::uint32_t maximum_special_port(DarwinVersion version)
{
    return version >= DarwinGeneration::Ios9 ? 25U
        : version >= DarwinGeneration::Ios8 ? 23U : 21U;
}

[[nodiscard]] std::optional<std::uint32_t> set_special_port_locked(
    KernelSharedState& state, KernelSharedState::MachMessage& request);

} // namespace ilemu::host_mig
