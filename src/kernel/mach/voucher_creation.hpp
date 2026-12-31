/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "kernel/kernel_shared_state.hpp"

namespace ilemu::mach_voucher {

struct Creation {
    std::uint32_t error {};
    KernelSharedState::InternedVoucher voucher {};
};

// Called with mach_mutex held after validating the host capability. The
// caller installs a task-local send right or transfers it to a MIG reply.
[[nodiscard]] Creation create_locked(KernelSharedState& state,
    const ProcessContext& process, std::span<const std::byte> recipes);

} // namespace ilemu::mach_voucher
