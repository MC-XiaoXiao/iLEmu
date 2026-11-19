// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/output.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <bit>

namespace ilemu {
namespace {
    namespace error = darwin::error;
    using Guard = DarwinFileGuard;

    // XNU 2422 requires GUARD_DUP and permits close, socket IPC, and
    // fileport restrictions. GUARD_WRITE first appeared in later kernels.
    constexpr auto native_guard_flags =
        Guard::close | Guard::duplicate | Guard::socket_ipc | Guard::fileport;
}

bool Arm64DarwinKernel::reject_guarded_descriptor(
    int fd, std::uint32_t requested_flags)
{
    const auto guard = descriptor_guards_.find(fd);
    if (guard == descriptor_guards_.end() ||
        (guard->second.flags & requested_flags) == 0U)
        return false;
    output_.line("[guard] fatal descriptor violation pid=" +
                 std::to_string(process_->pid) + " fd=" + std::to_string(fd));
    // XNU follows the EXC_GUARD notification with SIGKILL.
    terminate_process(0U, darwin::signal::kill);
    return true;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::guarded_descriptor(
    std::uint32_t number, const Arguments& args)
{
    if (number == 443U) {
        const auto flags = static_cast<std::uint32_t>(args[1]);
        if ((flags & Guard::duplicate) == 0U ||
            (flags & ~native_guard_flags) != 0U)
            return ReturnValue::failure(error::invalid_argument);
        const auto token = memory_.read64(args[0]);
        if (!token || *token == 0U)
            return ReturnValue::failure(
                token ? error::invalid_argument : error::bad_address);
        const auto result = kqueue();
        if (result.error == 0U) {
            const auto fd = static_cast<int>(result.first);
            descriptor_guards_.emplace(fd, Guard { *token, flags });
        }
        return result;
    }

    const auto token = memory_.read64(args[1]);
    if (!token)
        return ReturnValue::failure(error::bad_address);
    const auto fd =
        std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(args[0]));
    const auto guard = descriptor_guards_.find(fd);
    if (guard == descriptor_guards_.end()) {
        const bool valid = files_.contains(fd) || console_fds_.contains(fd) ||
                           sockets_.contains(fd) || kqueues_.contains(fd);
        return ReturnValue::failure(
            valid ? error::invalid_argument : error::bad_file_descriptor);
    }
    // This syscall treats a bad guard token as EPERM. An ordinary close
    // without an allowed guard instead follows the fatal EXC_GUARD path.
    if (*token != guard->second.identifier)
        return ReturnValue::failure(error::operation_not_permitted);
    return close(fd);
}

} // namespace ilemu
