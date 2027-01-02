// SPDX-License-Identifier: GPL-3.0-or-later
//
#include "kernel/kernel.hpp"
#include "kernel/kernel_shared_state.hpp"

namespace ilemu {
void CompatibilityKernel::dispatch_mach(Cpu& cpu, std::uint32_t trap)
{
    shared_state_->mach_dispatch_table.dispatch(*this, cpu, trap);
}
} // namespace ilemu
