// SPDX-License-Identifier: GPL-3.0-or-later
//

#include "kernel/kernel.hpp"
#include "queries.hpp"

namespace ilemu {
bool CompatibilityKernel::dispatch_mach_port_query_message(
    Cpu& cpu, const MachMessageRequest& request)
{
    if (!port_mig::Queries::handles(request.identifier))
        return false;
    auto& registers = cpu.registers();
    std::lock_guard lock { shared_state_->mach_mutex };
    const auto status = port_mig::Queries::try_synchronous_locked(memory_,
        *shared_state_, process_, registers, request.bits, request.local_port,
        request.identifier, registers[0]);
    if (!status)
        return false;
    registers[0] = *status;
    return true;
}
} // namespace ilemu
