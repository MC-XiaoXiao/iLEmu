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

    // Darwin 13 requires GUARD_DUP. It supports close, socket IPC and fileport
    // restrictions. GUARD_WRITE belongs to later versions.
    constexpr auto native_guard_flags =
        Guard::close | Guard::duplicate | Guard::socket_ipc | Guard::fileport;
    constexpr auto descriptor_flag_mask =
        Guard::descriptor_close_on_exec | Guard::descriptor_close_on_fork;

    bool valid_guard_flags(std::uint32_t flags, DarwinVersion version)
    {
        const auto allowed = version >= DarwinGeneration::Ios8
            ? Guard::supported_flags : native_guard_flags;
        return (flags & Guard::duplicate) != 0U && (flags & ~allowed) == 0U;
    }

    int descriptor_number(std::uint64_t number)
    {
        return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(number));
    }
}

bool Arm64DarwinKernel::valid_descriptor(int fd) const
{
    return files_.contains(fd) || sockets_.contains(fd) ||
           console_fds_.contains(fd) || kqueues_.contains(fd);
}

std::uint32_t Arm64DarwinKernel::descriptor_flags(int fd) const
{
    const auto extra = extra_descriptor_flags_.find(fd);
    auto flags = extra != extra_descriptor_flags_.end() ? extra->second
                 : kqueues_.contains(fd)                ? descriptor_flag_mask
                                                        : 0U;
    if (const auto file = files_.find(fd); file != files_.end()) {
        if (file->second.close_on_exec)
            flags |= Guard::descriptor_close_on_exec;
        if (file->second.confined)
            flags |= Guard::descriptor_close_on_fork;
    }
    if (const auto socket = sockets_.find(fd);
        socket != sockets_.end() && socket->second.close_on_exec)
        flags |= Guard::descriptor_close_on_exec;
    return flags;
}

void Arm64DarwinKernel::set_descriptor_flags(int fd, std::uint32_t flags)
{
    flags &= descriptor_flag_mask;
    const bool close_on_exec = (flags & Guard::descriptor_close_on_exec) != 0;
    if (const auto file = files_.find(fd); file != files_.end()) {
        file->second.close_on_exec = close_on_exec;
        flags &= Guard::descriptor_close_on_fork;
    } else if (const auto socket = sockets_.find(fd);
        socket != sockets_.end()) {
        socket->second.close_on_exec = close_on_exec;
        flags &= Guard::descriptor_close_on_fork;
    }
    const auto default_flags =
        kqueues_.contains(fd) ? descriptor_flag_mask : 0U;
    if (flags == default_flags)
        extra_descriptor_flags_.erase(fd);
    else
        extra_descriptor_flags_.insert_or_assign(fd, flags);
}

bool Arm64DarwinKernel::descriptor_has_guard(
    int fd, std::uint32_t requested_flags) const
{
    const auto guard = descriptor_guards_.find(fd);
    return guard != descriptor_guards_.end() &&
           (guard->second.flags & requested_flags) != 0U;
}

bool Arm64DarwinKernel::reject_guarded_descriptor(
    int fd, std::uint32_t requested_flags)
{
    if (!descriptor_has_guard(fd, requested_flags))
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
    if (number == 444U)
        return change_descriptor_guard(args);

    if (number == 441U || number == 443U || number == 484U) {
        const bool queue = number == 443U;
        const auto flags = static_cast<std::uint32_t>(args[queue ? 1 : 2]);
        if (!valid_guard_flags(flags, shared_state_->darwin_version) ||
            (!queue && (args[3] & darwin::open_flag::close_on_exec) == 0))
            return ReturnValue::failure(error::invalid_argument);
        const auto token = memory_.read64(args[queue ? 0 : 1]);
        if (!token || *token == 0U)
            return ReturnValue::failure(
                token ? error::invalid_argument : error::bad_address);

        const auto result = queue ? kqueue()
            : number == 484U ? open_data_protected(
                  Arguments { args[0], args[3], args[4], args[5], args[6] })
                             : open(Arguments { args[0], args[3], args[4] });
        if (result.error == 0U) {
            const auto fd = static_cast<int>(result.first);
            descriptor_guards_.emplace(fd, Guard { *token, flags });
            set_descriptor_flags(fd, descriptor_flag_mask);
        }
        return result;
    }

    const auto token = memory_.read64(args[1]);
    if (!token)
        return ReturnValue::failure(error::bad_address);
    const auto fd = descriptor_number(args[0]);
    const auto guard = descriptor_guards_.find(fd);
    if (guard == descriptor_guards_.end())
        return ReturnValue::failure(valid_descriptor(fd)
                                        ? error::invalid_argument
                                        : error::bad_file_descriptor);

    // XNU's explicit guarded close reports a bad token as EPERM.
    if (*token != guard->second.identifier)
        return ReturnValue::failure(error::operation_not_permitted);
    if (number == 485U)
        return write(fd, args[2], args[3]);
    if (number == 486U)
        return write(fd, args[2], args[3], args[4]);
    if (number == 487U)
        return write_vectors(Arguments { args[0], args[2], args[3] });
    return close(fd);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::change_descriptor_guard(
    const Arguments& args)
{
    const auto fd = descriptor_number(args[0]);
    const auto old_token = args[1] ? memory_.read64(args[1]) : std::nullopt;
    const auto new_token = args[3] ? memory_.read64(args[3]) : std::nullopt;
    const auto requested_flags =
        args[5] ? memory_.read32(args[5]) : std::optional<std::uint32_t> { 0 };
    if ((args[1] && !old_token) || (args[3] && !new_token) || !requested_flags)
        return ReturnValue::failure(error::bad_address);
    if (!valid_descriptor(fd))
        return ReturnValue::failure(error::bad_file_descriptor);
    auto fd_flags = descriptor_flags(fd);
    if (args[5] && !memory_.write32(args[5], fd_flags))
        return ReturnValue::failure(error::bad_address);

    const auto old_flags = static_cast<std::uint32_t>(args[2]);
    const auto new_flags = static_cast<std::uint32_t>(args[4]);
    const auto entry = descriptor_guards_.find(fd);
    const bool guarded = entry != descriptor_guards_.end();
    if (guarded) {
        if (!old_token || old_flags == 0)
            return ReturnValue::failure(error::invalid_argument);
        if (*old_token != entry->second.identifier ||
            old_flags != entry->second.flags)
            return ReturnValue::failure(error::permission_denied);
    } else if (old_token || old_flags != 0) {
        return ReturnValue::failure(error::invalid_argument);
    }

    if (!new_token) {
        if (!guarded || new_flags != 0)
            return ReturnValue::failure(error::invalid_argument);
        set_descriptor_flags(fd, *requested_flags);
        descriptor_guards_.erase(entry);
        return { };
    }
    if (*new_token == 0 || !valid_guard_flags(new_flags, shared_state_->darwin_version))
        return ReturnValue::failure(error::invalid_argument);

    if (guarded && (old_flags & Guard::close) != 0)
        fd_flags &= ~Guard::descriptor_close_on_fork;
    if ((new_flags & Guard::close) != 0 ||
        (guarded && (*requested_flags & Guard::descriptor_close_on_fork) != 0))
        fd_flags |= Guard::descriptor_close_on_fork;
    set_descriptor_flags(fd, fd_flags | Guard::descriptor_close_on_exec);
    descriptor_guards_.insert_or_assign(fd, Guard { *new_token, new_flags });
    return { };
}

} // namespace ilemu
