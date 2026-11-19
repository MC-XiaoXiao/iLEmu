// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"

#include "bsd/process/information.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"

#include <array>
#include <span>

namespace ilemu {

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::process_information(
    const Arguments& args)
{
    using namespace darwin::proc_info;
    namespace error = darwin::error;
    namespace info = kernel_bsd::process_information;

    const auto pid = static_cast<std::uint32_t>(args[1]);
    const auto flavor = static_cast<std::uint32_t>(args[2]);
    const auto output_address = args[4];
    const auto output_size = static_cast<std::uint32_t>(args[5]);
    const auto short_bsd = flavor == flavor_pid_short_bsd_info;
    const auto full_bsd = flavor == flavor_pid_bsd_info ||
                          flavor == flavor_pid_bsd_info_with_identity;
    const auto identity = flavor == flavor_pid_unique_identifier_info ||
                          flavor == flavor_pid_bsd_info_with_identity;
    if (!short_bsd && !full_bsd && !identity)
        return ReturnValue::failure(error::invalid_argument);

    const auto identity_offset = full_bsd ? bsd_info_size : 0U;
    const auto size =
        short_bsd
            ? short_bsd_info_size
            : identity_offset + (identity ? unique_identifier_info_size : 0U);
    if (output_size < size)
        return ReturnValue::failure(error::no_memory);

    std::array<std::byte, bsd_info_size + unique_identifier_info_size>
        output { };
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto target = shared_state_->processes.find(pid);
        if (target == shared_state_->processes.end() ||
            (target->second.exited && args[3] == 0))
            return ReturnValue::failure(error::no_such_process);
        const auto& record = target->second;
        if (full_bsd && process_->effective_uid != 0U &&
            process_->effective_uid != record.effective_uid)
            return ReturnValue::failure(error::operation_not_permitted);

        auto flags = flag_lp64;
        if (record.has_executed)
            flags |= flag_exec;
        if (short_bsd) {
            info::encode_short_bsd_info(
                std::span { output }.first<short_bsd_info_size>(), pid, record,
                flags);
        } else {
            if (full_bsd) {
                info::encode_bsd_info(
                    std::span { output }.first<bsd_info_size>(), pid, record,
                    flags | (record.exited ? 4U : 0U), 0U);
            }
            if (identity) {
                const auto bytes =
                    std::span { output }.subspan(identity_offset);
                info::encode_unique_identifier(
                    bytes.first<unique_identifier_info_size>(), record);
            }
        }
    }

    return memory_.copy_to_user(
               output_address, std::span { output }.first(size))
               ? ReturnValue { size }
               : ReturnValue::failure(error::bad_address);
}

} // namespace ilemu
