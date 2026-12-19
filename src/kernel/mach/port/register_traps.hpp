// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "execution/kernel_entry.h"

#include <cstdint>

namespace ilemu {
struct KernelSharedState;
struct ProcessContext;

namespace mach_support {

// Requires mach_mutex and a profile-resolved ilemu_port_call. Neither
// address-space access nor scheduler callbacks are allowed in this helper.
std::uint32_t port_register_trap_locked(
    KernelSharedState&, const ProcessContext&, const IlemuPortCall&);

} // namespace mach_support
} // namespace ilemu
