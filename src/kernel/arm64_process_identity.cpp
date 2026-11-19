/* SPDX-License-Identifier: MPL-2.0 */
#include "kernel/arm64_darwin_kernel.hpp"

#include "bsd/process/groups.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/darwin_abi.hpp"

#include <array>
#include <cstddef>
#include <limits>
#include <mutex>
#include <span>
#include <utility>

namespace ilemu {

namespace {
    namespace error = darwin::error;

    std::uint32_t change_process_id(std::uint32_t requested,
        bool privileged, bool replace_ids, std::uint32_t& real,
        std::uint32_t& effective, std::uint32_t& saved, bool& changed)
    {
        if (!privileged && requested != real && requested != saved)
            return error::operation_not_permitted;
        // KAUTH_UID_NONE and KAUTH_GID_NONE denote unchanged fields when
        // kern_prot.c passes these values to kauth_cred_setresuid/setresgid.
        if (requested == std::numeric_limits<std::uint32_t>::max())
            return 0;
        changed |= effective != requested;
        effective = requested;
        if (privileged && replace_ids) {
            changed |= real != requested || saved != requested;
            real = saved = requested;
        }
        return 0;
    }
}

void Arm64DarwinKernel::publish_credentials_locked()
{
    auto& record = shared_state_->processes.at(process_->pid);
    record.uid = process_->uid;
    record.effective_uid = process_->effective_uid;
    record.saved_uid = process_->saved_uid;
    record.gid = process_->gid;
    record.effective_gid = process_->effective_gid;
    record.saved_gid = process_->saved_gid;
    record.groups = process_->groups;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::credential_call(
    std::uint32_t number, const Arguments& args)
{
    namespace syscall = darwin::syscall;
    const auto value = static_cast<std::uint32_t>(args[0]);
    const std::lock_guard lock { shared_state_->mach_mutex };

    if (number == CredentialGroups::get_syscall) {
        const auto count = process_->groups.count();
        if (value == 0U)
            return { count };
        if (value < count || value > std::numeric_limits<std::int32_t>::max())
            return ReturnValue::failure(error::invalid_argument);
        if (!memory_.accessible(
                args[1], count * sizeof(std::uint32_t), MemoryPermission::Write))
            return ReturnValue::failure(error::bad_address);
        for (std::uint32_t index = 0; index < count; ++index) {
            if (!memory_.write32(args[1] + index * sizeof(std::uint32_t),
                    process_->groups.at(index, process_->effective_gid)))
                return ReturnValue::failure(error::bad_address);
        }
        return { count };
    }

    if (number == syscall::get_thread_identity) {
        // XNU returns ESRCH before copyout when the calling uthread has
        // no temporary credential override. ARM64 has only process creds.
        return ReturnValue::failure(error::no_such_process);
    }

    const bool privileged = process_->effective_uid == 0U;
    if (number == syscall::set_groups || number == syscall::init_groups) {
        std::array<std::uint32_t, CredentialGroups::maximum_count> groups { };
        if (value > groups.size())
            return ReturnValue::failure(error::invalid_argument);
        if (value != 0 &&
            !memory_.accessible(
                args[1], value * sizeof(std::uint32_t), MemoryPermission::Read))
            return ReturnValue::failure(error::bad_address);
        for (std::uint32_t index = 0; index < value; ++index) {
            const auto group =
                memory_.read32(args[1] + index * sizeof(std::uint32_t));
            if (!group)
                return ReturnValue::failure(error::bad_address);
            groups[index] = *group;
        }
        if (!privileged)
            return ReturnValue::failure(error::operation_not_permitted);
        CredentialGroups replacement;
        replacement.assign(std::span { groups }.first(value));
        process_->credentials_changed |= replacement != process_->groups ||
                                        groups[0] != process_->effective_gid;
        process_->effective_gid = groups[0];
        process_->groups = replacement;
        publish_credentials_locked();
        return { };
    }

    const bool user = number == syscall::set_user_id ||
                      number == syscall::set_effective_user_id;
    const auto old_egid = process_->effective_gid;
    auto& real = user ? process_->uid : process_->gid;
    auto& effective = user ? process_->effective_uid : process_->effective_gid;
    auto& saved = user ? *process_->saved_uid : *process_->saved_gid;
    const auto replace_ids =
        number == syscall::set_user_id || number == syscall::set_group_id;
    const auto result = change_process_id(value, privileged, replace_ids, real,
        effective, saved, process_->credentials_changed);
    if (result != 0)
        return ReturnValue::failure(result);
    if (old_egid != process_->effective_gid)
        process_->groups.change_effective(old_egid, process_->effective_gid,
            shared_state_->darwin_version);
    publish_credentials_locked();
    return { };
}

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
