/* SPDX-License-Identifier: MPL-2.0 */
#include "kernel/arm64_darwin_kernel.hpp"

#include "bsd/process/groups.hpp"
#include "bsd/security/sandbox.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/darwin_abi.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace ilemu {

namespace {
    namespace error = darwin::error;
    constexpr std::size_t maximum_login_name = 255U;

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
    record.credentials_changed = process_->credentials_changed;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::ptrace(const Arguments& args)
{
    namespace request = darwin::ptrace_request;
    const auto operation = static_cast<std::uint32_t>(args[0]);
    if (operation == request::deny_attach) {
        const std::lock_guard lock { shared_state_->mach_mutex };
        // XNU's P_LNOATTACH follows the process through exec. A new child
        // gets its own process record and starts without the flag.
        shared_state_->processes.at(process_->pid).ptrace_attach_denied = true;
        return { };
    }
    if (operation != request::attach && operation != request::attach_exception)
        return ReturnValue::failure(error::no_syscall);

    const auto target =
        std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(args[1]));
    if (target < 2)
        return ReturnValue::failure(error::operation_not_permitted);
    bool denied;
    auto result = error::no_syscall;
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto target_pid = static_cast<std::uint32_t>(target);
        const auto found = shared_state_->processes.find(target_pid);
        if (found == shared_state_->processes.end() || found->second.exited)
            return ReturnValue::failure(error::no_such_process);
        const auto& record = found->second;
        denied = record.ptrace_attach_denied;
        if (target_pid == process_->pid)
            result = error::invalid_argument;
        else if (process_->effective_uid != 0U &&
                 (process_->uid != record.uid || record.credentials_changed))
            result = error::operation_not_permitted;
        else if (denied)
            result = error::device_busy;
    }
    // Darwin delivers SIGSEGV to the would-be tracer after a failed attempt
    // to attach to a process that declared PT_DENY_ATTACH.
    if (denied)
        post_process_signal(darwin::signal::segmentation_fault, 0U, std::nullopt);
    return ReturnValue::failure(result);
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

void Arm64DarwinKernel::set_task_priority_handler(
    std::function<void(std::uint32_t, std::int32_t)> handler)
{
    task_priority_handler_ = std::move(handler);
}

std::int32_t Arm64DarwinKernel::task_base_priority() const
{
    const std::lock_guard lock { shared_state_->mach_mutex };
    return xnu::scheduler::default_base_priority -
           shared_state_->processes.at(process_->pid).nice_value;
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::process_priority(
    std::uint32_t number, const Arguments& args)
{
    constexpr auto prio_process = 0U;
    constexpr auto prio_group = 1U;
    constexpr auto prio_user = 2U;
    const auto selector = static_cast<std::uint32_t>(args[0]);
    auto who = static_cast<std::uint32_t>(args[1]);
    if (selector > prio_user ||
        who > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()))
        return ReturnValue::failure(error::invalid_argument);
    const auto requested =
        std::clamp(std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(args[2])),
            darwin::resource::priority_minimum, darwin::resource::priority_maximum);
    const bool writing = number != darwin::syscall::get_priority;
    std::vector<std::uint32_t> updated;
    std::uint32_t result = error::no_such_process;
    auto best = darwin::resource::priority_maximum;
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        if (writing)
            updated.reserve(shared_state_->processes.size());
        const auto uid = process_->uid;
        const auto euid = process_->effective_uid;
        if (who == 0U) {
            switch (selector) {
            case prio_process:
                who = process_->pid;
                break;
            case prio_group:
                who = process_->membership->group();
                break;
            case prio_user:
                who = euid;
                break;
            }
        }
        for (auto& [pid, target] : shared_state_->processes) {
            if (target.exited ||
                (selector == prio_process && pid != who) ||
                (selector == prio_group && target.membership->group() != who) ||
                (selector == prio_user && target.effective_uid != who))
                continue;
            result = 0;
            if (!writing) {
                best = std::min(best, target.nice_value);
                continue;
            }
            // donice(9) permits targeting the caller's real/effective UID
            // or any process under real/effective root. Raising priority
            // still requires the calling process's effective UID to be 0.
            if (euid != 0 && uid != 0 &&
                euid != target.effective_uid && uid != target.effective_uid) {
                result = error::operation_not_permitted;
            } else if (euid != 0 && requested < target.nice_value) {
                result = error::permission_denied;
            } else if (const auto denied = bsd::sandbox::enforce_locked(
                           *shared_state_, process_->pid,
                           { .operation = "system-sched" })) {
                result = denied;
            } else {
                updated.push_back(pid);
                target.nice_value = requested;
                if (pid == process_->pid) {
                    process_->nice_value = requested;
                    process_->thread_base_priority =
                        xnu::scheduler::default_base_priority - requested;
                }
            }
        }
    }
    if (task_priority_handler_) {
        for (const auto pid : updated)
            task_priority_handler_(
                pid, xnu::scheduler::default_base_priority - requested);
    }
    if (result != 0)
        return ReturnValue::failure(result);
    return writing ? ReturnValue { }
                   : ReturnValue { std::bit_cast<std::uint32_t>(best) };
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::create_session()
{
    const std::lock_guard lock { shared_state_->mach_mutex };
    const auto result =
        kernel_bsd::ProcessGroups::create_session(*shared_state_, *process_);
    return result.error == 0 ? ReturnValue { result.value }
                             : ReturnValue::failure(result.error);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::get_login(
    std::uint64_t address, std::uint32_t length)
{
    std::array<std::byte, maximum_login_name> buffer { };
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto& name = process_->membership->login_name();
        std::ranges::copy(
            std::as_bytes(std::span { name.data(), name.size() }), buffer.begin());
    }
    const auto count = std::min<std::size_t>(length, buffer.size());
    return memory_.copy_to_user(address, std::span { buffer }.first(count))
               ? ReturnValue { }
               : ReturnValue::failure(error::bad_address);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::set_login(
    std::uint64_t address)
{
    namespace error = darwin::error;
    if (process_->effective_uid != 0)
        return ReturnValue::failure(error::operation_not_permitted);

    // Darwin 13's setlogin passes MAXLOGNAME - 1 bytes to copyinstr.
    constexpr auto login_buffer_size = maximum_login_name - 1U;
    auto name = memory_.read_c_string(address, login_buffer_size);
    if (!name) {
        const auto failure = memory_.accessible(address, login_buffer_size,
                                 MemoryPermission::Read)
                                 ? error::invalid_argument
                                 : error::bad_address;
        return ReturnValue::failure(failure);
    }

    const std::lock_guard lock { shared_state_->mach_mutex };
    process_->membership->set_login_name(std::move(*name));
    return { };
}

} // namespace ilemu
