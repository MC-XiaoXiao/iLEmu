// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_darwin_kernel.hpp"

#include "bsd/process/information.hpp"
#include "bsd/security/sandbox.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/darwin_errno.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <span>
#include <string>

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
    const auto output_address = args[4];
    const auto output_size = static_cast<std::uint32_t>(args[5]);
    if (call == call_list_pids) {
        const auto list = info::list_pids(*shared_state_, process_->pid, pid,
            flavor, output_address == 0U ? std::nullopt : std::optional { output_size });
        if (list.error)
            return ReturnValue::failure(list.error);
        if (!list.bytes.empty() && !memory_.copy_to_user(output_address, list.bytes))
            return ReturnValue::failure(error::bad_address);
        return { list.result };
    }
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
    if (call == call_pid_info && flavor == flavor_pid_workqueue_info)
        return process_workqueue_information(args);
    if (call == call_pid_info && flavor == flavor_pid_path_info) {
        if (output_size < path_info_size)
            return ReturnValue::failure(error::no_memory);
        if (output_size > path_info_max_size)
            return ReturnValue::failure(error::value_too_large);

        std::array<char, path_info_max_size> path;
        std::size_t length;
        {
            const std::lock_guard lock { shared_state_->mach_mutex };
            const auto target = shared_state_->processes.find(pid);
            if (target_pid <= 0 || target == shared_state_->processes.end() ||
                target->second.exited || target->second.executable_path.empty())
                return ReturnValue::failure(error::no_such_process);
            if (const auto denied = bsd::sandbox::enforce_locked(*shared_state_,
                    process_->pid, { .operation = "process-info-pidinfo",
                        .signal_self = pid == process_->pid }))
                return ReturnValue::failure(denied);
            const auto& executable = target->second.executable_path;
            if (executable.size() >= output_size)
                return ReturnValue::failure(error::no_space_on_device);
            length = executable.size() + 1;
            std::copy_n(executable.c_str(), length, path.begin());
        }
        // The syscall copies the terminated path. libproc computes its length.
        const auto bytes = std::as_bytes(std::span { path }.first(length));
        return memory_.copy_to_user(output_address, bytes)
            ? ReturnValue { } : ReturnValue::failure(error::bad_address);
    }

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

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::process_workqueue_information(
    const Arguments& args) const
{
    using namespace darwin::proc_info;
    namespace error = darwin::error;
    const auto target_pid = static_cast<std::uint32_t>(args[1]);
    if (target_pid == 0)
        return ReturnValue::failure(error::invalid_argument);
    if (static_cast<std::uint32_t>(args[5]) < workqueue_info_size)
        return ReturnValue::failure(error::no_memory);

    std::array<std::uint32_t, 4> words {};
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto target = shared_state_->processes.find(target_pid);
        if (target == shared_state_->processes.end() || target->second.exited)
            return ReturnValue::failure(error::no_such_process);
        if (const auto denied = bsd::sandbox::enforce_locked(*shared_state_, pid(),
                { .operation = "process-info-pidinfo", .signal_self = target_pid == pid() }))
            return ReturnValue::failure(denied);
        const auto uid = current_posix_identity().effective_uid;
        if (uid != 0 && uid != target->second.effective_uid)
            return ReturnValue::failure(error::operation_not_permitted);

        const auto entry = shared_state_->arm64_workqueues.find(target_pid);
        if (entry == shared_state_->arm64_workqueues.end() || !entry->second->workqueue_open())
            return ReturnValue::failure(error::no_such_process);
        const auto& queue = *entry->second;
        const auto is_running = [&](std::uint32_t slot) {
            const auto* thread = scheduler_ ? scheduler_->find_info({ target_pid, slot }) : nullptr;
            return thread && (thread->state == XnuThreadState::Runnable ||
                thread->state == XnuThreadState::Running);
        };
        std::size_t scheduled = 0;
        std::size_t running = 0;
        const auto count = [&](const auto& slots) {
            scheduled += slots.size();
            running += static_cast<std::size_t>(std::ranges::count_if(slots, is_running));
        };
        if (&queue == &pthread_runtime_) {
            for (const auto& bucket : dispatch_classes_)
                count(bucket.workers);
        } else {
            count(queue.active_worker_processors());
        }
        words = { static_cast<std::uint32_t>(queue.workqueue_worker_count()),
            static_cast<std::uint32_t>(running),
            static_cast<std::uint32_t>(scheduled - running),
            queue.workqueue_limit_flags() };
    }

    static_assert(sizeof(words) == workqueue_info_size);
    return memory_.copy_to_user(args[4], std::as_bytes(std::span { words }))
        ? ReturnValue { workqueue_info_size }
        : ReturnValue::failure(error::bad_address);
}

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::process_resource_information(
    const Cpu64& cpu, const Arguments& args)
{
    using namespace darwin::proc_info;
    namespace error = darwin::error;
    const auto pid = static_cast<std::uint32_t>(args[1]);
    const auto flavor = static_cast<std::uint32_t>(args[2]);
    std::array<std::byte, rusage_info_v1_size> bytes;
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto target = shared_state_->processes.find(pid);
        if (target == shared_state_->processes.end())
            return ReturnValue::failure(error::no_such_process);
        const auto& record = target->second;
        if (const auto denied = bsd::sandbox::enforce_locked(*shared_state_, this->pid(),
                { .operation = "process-info-rusage", .signal_self = pid == this->pid() }))
            return ReturnValue::failure(denied);
        const auto uid = current_posix_identity().effective_uid;
        if (uid != 0 && uid != record.effective_uid)
            return ReturnValue::failure(error::operation_not_permitted);
        if (flavor != rusage_info_v0 && flavor != rusage_info_v1)
            return ReturnValue::failure(error::invalid_argument);

        auto task = record.arm64_pid_rusage.exit_task;
        if (!record.exited) {
            const auto memory = shared_state_->arm64_task_address_spaces.find(pid);
            if (memory == shared_state_->arm64_task_address_spaces.end())
                return ReturnValue::failure(error::no_such_process);
            task = Arm64PidRusage::collect(*memory->second,
                process_task_statistics(cpu, pid));
        }
        bytes = record.arm64_pid_rusage.encode(record.executable_uuid,
            task, cpu.counter_frequency(), cpu.execution_frequency());
    }
    // proc_pid_rusage uses a fixed buffer width selected by flavor. The
    // generic proc_info argument and size do not participate in this call.
    return memory_.copy_to_user(args[4], std::span { bytes }.first(
               flavor == rusage_info_v0 ? rusage_info_v0_size : rusage_info_v1_size))
        ? ReturnValue { } : ReturnValue::failure(error::bad_address);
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

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::sysctl_process_arguments(
    const Arguments& args)
{
    namespace error = darwin::error;
    namespace sysctl = darwin::sysctl;
    constexpr auto argc_size = sizeof(std::uint32_t);
    constexpr auto maximum_capacity =
        sysctl::maximum_exec_argument_bytes + argc_size;
    if (args[4] != 0 && args[5] != 0)
        return ReturnValue::failure(error::operation_not_permitted);
    if (args[1] < 3)
        return ReturnValue::failure(error::invalid_argument);
    const auto target_pid = memory_.read32(args[0] + 8U);
    if (!target_pid)
        return ReturnValue::failure(error::bad_address);

    const bool reading = args[2] != 0;
    const auto capacity = args[3] != 0 ? memory_.read64(args[3])
                                       : std::optional<std::uint64_t> { 0 };
    if (!capacity)
        return ReturnValue::failure(error::bad_address);
    if (reading && (*capacity <= argc_size || *capacity > maximum_capacity))
        return ReturnValue::failure(error::invalid_argument);

    std::vector<std::byte> bytes;
    std::size_t length = 0;
    {
        const std::lock_guard lock { shared_state_->mach_mutex };
        const auto target = shared_state_->processes.find(*target_pid);
        if (target == shared_state_->processes.end() || target->second.exited ||
            target->second.executable_path.empty())
            return ReturnValue::failure(error::invalid_argument);
        const auto& record = target->second;
        // XNU checks the caller and target effective identities before copying
        // any process strings. A sizing query returns only their aligned size.
        const auto effective_uid = current_posix_identity().effective_uid;
        if (reading && effective_uid != 0 &&
            effective_uid != record.effective_uid)
            return ReturnValue::failure(error::invalid_argument);
        if (reading)
            bytes = sysctl::encode_process_arguments2_64(
                record.executable_path, record.arguments, record.environment);
        else
            length = sysctl::process_arguments2_64_size(
                record.executable_path, record.arguments, record.environment);
    }

    if (reading) {
        // A short buffer reads the suffix of the argument area below the
        // downward-growing user stack top, with argc still at byte zero.
        const auto count = std::min<std::size_t>(
            *capacity - argc_size, bytes.size() - argc_size);
        const std::span<const std::byte> data { bytes };
        if (args[2] > std::numeric_limits<std::uint64_t>::max() - argc_size ||
            !memory_.copy_to_user(args[2], data.first(argc_size)) ||
            !memory_.copy_to_user(args[2] + argc_size, data.last(count)))
            return ReturnValue::failure(error::bad_address);
        length = argc_size + count;
    }
    if (args[3] != 0 && !memory_.write64(args[3], length))
        return ReturnValue::failure(error::bad_address);
    return { };
}

} // namespace ilemu
