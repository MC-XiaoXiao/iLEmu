// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"

#include "bsd/process/information.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"

#include <array>
#include <bit>
#include <limits>
#include <span>

namespace ilemu {

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::process_information(
    const Arguments& args)
{
    using namespace darwin::proc_info;
    namespace error = darwin::error;
    namespace info = kernel_bsd::process_information;

    const auto pid = static_cast<std::uint32_t>(args[1]);
    const auto target_pid = std::bit_cast<std::int32_t>(pid);
    const auto call = static_cast<std::uint32_t>(args[0]);
    const auto flavor = static_cast<std::uint32_t>(args[2]);
    if (call == call_terminate) {
        Arm64ProcessSignal request { 0, { pid }, std::nullopt };
        const auto result =
            info::request_termination(*shared_state_, *process_, target_pid);
        if (result.error)
            return ReturnValue::failure(result.error);
        request.number = result.signal;
        pending_process_signal_ = std::move(request);
        return { result.signal };
    }
    if (call == call_dirty_control) {
        const auto result = info::dirty_control(*shared_state_, *process_,
            target_pid, flavor, static_cast<std::uint32_t>(args[3]));
        if (result.signal != 0) {
            pending_process_signal_ =
                Arm64ProcessSignal { result.signal, { pid }, std::nullopt };
        }
        return result.error ? ReturnValue::failure(result.error)
                            : ReturnValue { result.result };
    }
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

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::sysctl_process_table(
    const Arguments& args)
{
    using namespace darwin::sysctl;
    namespace error = darwin::error;
    if (args[1] != 3U && args[1] != 4U)
        return ReturnValue::failure(error::invalid_argument);
    if (args[4] != 0U)
        return ReturnValue::failure(error::operation_not_permitted);
    const auto selector = memory_.read32(args[0] + 8U);
    const auto filter = args[1] == 4U ? memory_.read32(args[0] + 12U)
                                     : std::optional<std::uint32_t> { 0U };
    if (!selector || !filter)
        return ReturnValue::failure(error::bad_address);
    if (*selector != kernel_process_all && args[1] != 4U)
        return ReturnValue::failure(error::invalid_argument);
    switch (*selector) {
    case kernel_process_all:
    case kernel_process_id:
    case kernel_process_pgrp:
    case kernel_process_tty:
    case kernel_process_uid:
    case kernel_process_ruid:
        break;
    default:
        return ReturnValue::failure(error::not_supported);
    }
    if (args[3] == 0U)
        return args[2] == 0U ? ReturnValue { }
                             : ReturnValue::failure(error::bad_address);
    const auto capacity = args[2] != 0U
        ? memory_.read64(args[3])
        : std::optional<std::uint64_t> { 0U };
    if (!capacity)
        return ReturnValue::failure(error::bad_address);

    const auto matches = [&](std::uint32_t pid,
                             const KernelSharedState::ProcessRecord& record) {
        switch (*selector) {
        case kernel_process_all:
            return true;
        case kernel_process_id:
            return pid == *filter;
        case kernel_process_pgrp:
            return record.membership->group() == *filter;
        case kernel_process_uid:
            return record.effective_uid == *filter;
        case kernel_process_ruid:
            return record.uid == *filter;
        default:
            // The guest has no controlling-terminal device assignments.
            return false;
        }
    };
    constexpr auto record_size = arm64_kernel_process_info_size;
    std::uint64_t required = 0;
    std::uint64_t copied = 0;
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        for (const auto& [pid, record] : shared_state_->processes) {
            if (!matches(pid, record))
                continue;
            required += record_size;
            if (*capacity - copied < record_size)
                continue;
            if (copied > std::numeric_limits<std::uint64_t>::max() - args[2])
                return ReturnValue::failure(error::bad_address);
            std::array<std::byte, record_size> bytes { };
            kernel_bsd::process_information::encode_kinfo_proc64(bytes, pid,
                record, pid == process_->pid ? user_stack_top_ : 0U);
            if (!memory_.copy_to_user(args[2] + copied, bytes))
                return ReturnValue::failure(error::bad_address);
            copied += record_size;
        }
    }

    // XNU's process table size probe adds space for five new entries.
    const auto length = args[2] == 0U ? required + 5U * record_size : copied;
    if (!memory_.write64(args[3], length))
        return ReturnValue::failure(error::bad_address);
    return args[2] != 0U && copied < required
        ? ReturnValue::failure(error::no_memory)
        : ReturnValue { };
}

} // namespace ilemu
