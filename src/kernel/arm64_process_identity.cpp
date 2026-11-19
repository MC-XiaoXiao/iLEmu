/* SPDX-License-Identifier: MPL-2.0 */
#include "kernel/arm64_darwin_kernel.hpp"

#include "bsd/process/groups.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"

#include <cstddef>
#include <mutex>
#include <utility>

namespace ilemu {

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::create_session()
{
    const std::lock_guard lock { shared_state_->mach_mutex };
    const auto result =
        kernel_bsd::ProcessGroups::create_session(*shared_state_, *process_);
    return result.error == 0 ? ReturnValue { result.value }
                             : ReturnValue::failure(result.error);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::set_login(
    std::uint64_t address)
{
    namespace error = darwin::error;
    if (process_->effective_uid != 0)
        return ReturnValue::failure(error::operation_not_permitted);

    // Darwin 13's setlogin passes MAXLOGNAME - 1 bytes to copyinstr.
    constexpr std::size_t login_buffer_size = 254;
    auto name = memory_.read_c_string(address, login_buffer_size);
    if (!name) {
        const auto failure = memory_.accessible(address, login_buffer_size,
                                 MemoryPermission::Read)
                                 ? error::invalid_argument
                                 : error::bad_address;
        return ReturnValue::failure(failure);
    }

    process_->login_name = std::move(*name);
    return { };
}

} // namespace ilemu
