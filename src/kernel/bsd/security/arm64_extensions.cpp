/* SPDX-License-Identifier: MPL-2.0 */
#include "sandbox.hpp"

#include "foundation/address_space64.hpp"
#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <array>
#include <span>

namespace ilemu {

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::sandbox_extension(
    std::uint32_t operation, std::uint64_t argument)
{
    namespace error = darwin::error;
    namespace sandbox = bsd::sandbox;

    SeatbeltLabel label;
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        if (shared_state_->darwin_kernel_identity.build_version != "11A470a")
            return ReturnValue::failure(error::no_syscall);
        const auto process = shared_state_->processes.find(pid());
        if (process == shared_state_->processes.end() || process->second.exited)
            return ReturnValue::failure(error::no_such_process);
        label = process->second.seatbelt_profile;
    }

    // Darwin 13 release does no work for a credential without a sandbox label.
    if (operation == sandbox::release_extension_operation)
        return ReturnValue::failure(label ? error::no_syscall : 0U);

    std::array<std::uint64_t, 3> request;
    if (argument == 0 || !memory_.copy_out(argument,
            std::as_writable_bytes(std::span { request })))
        return ReturnValue::failure(error::bad_address);
    if (label)
        return ReturnValue::failure(error::no_syscall);
    // The native kernel copies out a zero handle before looking at the
    // supplied string. No authorization record is installed on this path.
    return ReturnValue::failure(memory_.write64(request[2], 0)
        ? 0U : error::bad_address);
}

} // namespace ilemu
