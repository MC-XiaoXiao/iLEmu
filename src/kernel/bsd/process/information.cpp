// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Return guest process metadata and resource-information records.

#include "kernel/kernel.hpp"
#include "../security/sandbox.hpp"
#include "../../mach/task/trace_memory.hpp"
#include "information.hpp"

#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_proc_info_abi.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <string>
#include <vector>

namespace ilemu {

namespace {
    // Internal memorystatus state, outside the proc_dirtycontrol flags that
    // the caller may set or read.
    constexpr std::uint32_t dirty_termination_requested = 0x8000'0000U;

    std::uint32_t execution_policy_flags(const ProcessExecutionPolicy& policy)
    {
        using namespace darwin::proc_info;
        auto flags = policy.importance()->donating() ? flag_importance_donor : 0U;
        if (policy.type() == DarwinProcessType::App ||
            policy.type() == DarwinProcessType::TalApp)
            flags |= flag_application;
        if (policy.type() == DarwinProcessType::AdaptiveDaemon) {
            flags |= flag_adaptive;
            if (policy.importance()->boosted())
                flags |= flag_adaptive_important;
        }
        return flags;
    }

    template <typename Value>
    void encode_integer(std::span<std::byte> output, std::size_t offset,
        Value value)
    {
        for (std::size_t byte = 0; byte < sizeof(value); ++byte)
            output[offset + byte] = static_cast<std::byte>(value >> (8U * byte));
    }

    void encode_command(std::span<std::byte> output, std::string_view command)
    {
        const auto count = std::min(command.size(), output.size() - 1U);
        std::ranges::copy(std::as_bytes(std::span { command }).first(count),
            output.begin());
    }
}

kernel_bsd::process_information::PidList kernel_bsd::process_information::list_pids(
    KernelSharedState& state, std::uint32_t caller, std::uint32_t type,
    std::uint32_t type_info, std::optional<std::uint32_t> capacity)
{
    using namespace darwin::proc_info;
    constexpr auto pid_size = sizeof(std::uint32_t);
    constexpr auto extra_entries = 20U;
    PidList list;
    const std::lock_guard lock { state.mach_mutex };
    list.error = bsd::sandbox::enforce_locked(state, caller,
        { .operation = "process-info-listpids" });
    if (list.error)
        return list;
    if (!capacity) {
        list.result = static_cast<std::uint32_t>(
            (state.processes.size() + extra_entries) * pid_size);
        return list;
    }
    if (*capacity < pid_size) {
        list.error = darwin::error::no_memory;
        return list;
    }

    const auto matches = [&](const KernelSharedState::ProcessRecord& record) {
        switch (type) {
        case list_all:
            return true;
        case list_group:
            return record.membership->group() == type_info;
        case list_effective_uid:
            return record.effective_uid == type_info;
        case list_real_uid:
            return record.uid == type_info;
        case list_parent:
            return record.parent_pid == type_info;
        case list_terminal:
            // The guest process table has no controlling terminal assignments.
        default:
            return false;
        }
    };
    const auto limit = std::min(*capacity / pid_size, state.processes.size()) * pid_size;
    try {
        list.bytes.reserve(limit);
    } catch (const std::bad_alloc&) {
        list.error = darwin::error::no_memory;
        return list;
    }
    // Retained exits remain visible to libproc after the live process list.
    for (const auto exited : { false, true }) {
        for (auto entry = state.processes.rbegin(); entry != state.processes.rend(); ++entry) {
            if (list.bytes.size() == limit)
                break;
            const auto& [pid, record] = *entry;
            if (record.exited == exited && matches(record)) {
                const auto offset = list.bytes.size();
                list.bytes.resize(offset + pid_size);
                encode_integer(list.bytes, offset, pid);
            }
        }
    }
    list.result = static_cast<std::uint32_t>(list.bytes.size());
    return list;
}

void kernel_bsd::process_information::encode_short_bsd_info(
    std::span<std::byte, darwin::proc_info::short_bsd_info_size> output,
    std::uint32_t pid, const KernelSharedState::ProcessRecord& record,
    std::uint32_t extra_flags)
{
    encode_integer(output, 0, pid);
    encode_integer(output, 4, record.parent_pid);
    encode_integer(output, 8, record.membership->group());
    // BSD p_stat records job-control stops independently of task suspension.
    encode_integer(output, 12, record.exited ? 5U : record.signal_stopped ? 4U : 2U);
    encode_command(output.subspan<16, 16>(), record.command);
    encode_integer(output, 32, extra_flags | (record.exited ? 4U : 0U) |
            execution_policy_flags(*record.execution_policy));
    encode_integer(output, 36, record.effective_uid);
    encode_integer(output, 40, record.effective_gid);
    encode_integer(output, 44, record.uid);
    encode_integer(output, 48, record.gid);
    encode_integer(output, 52, record.saved_uid.value_or(record.effective_uid));
    encode_integer(output, 56, record.saved_gid.value_or(record.effective_gid));
}

void kernel_bsd::process_information::encode_bsd_info(
    std::span<std::byte, darwin::proc_info::bsd_info_size> output,
    std::uint32_t pid, const KernelSharedState::ProcessRecord& record,
    std::uint32_t extra_flags, std::uint32_t terminal_group)
{
    encode_integer(output, 0, extra_flags |
            execution_policy_flags(*record.execution_policy));
    encode_integer(output, 4, record.exited ? 5U : record.signal_stopped ? 4U : 2U);
    encode_integer(output, 12, pid);
    encode_integer(output, 16, record.parent_pid);
    encode_integer(output, 20, record.effective_uid);
    encode_integer(output, 24, record.effective_gid);
    encode_integer(output, 28, record.uid);
    encode_integer(output, 32, record.gid);
    encode_integer(output, 36, record.saved_uid.value_or(record.effective_uid));
    encode_integer(output, 40, record.saved_gid.value_or(record.effective_gid));
    encode_command(output.subspan<48, 16>(), record.command);
    encode_integer(output, 100, record.membership->group());
    encode_integer(output, 108, UINT32_MAX); // NODEV
    encode_integer(output, 112, terminal_group);
    encode_integer(output, 116, static_cast<std::uint32_t>(record.nice_value));
    encode_integer(output, 120, record.start_wall_nanoseconds / 1'000'000'000ULL);
    encode_integer(output, 128, record.start_wall_nanoseconds / 1'000U % 1'000'000U);
}

void kernel_bsd::process_information::encode_unique_identifier(
    std::span<std::byte, darwin::proc_info::unique_identifier_info_size> output,
    const KernelSharedState::ProcessRecord& record)
{
    std::ranges::copy(record.executable_uuid, output.begin());
    encode_integer(output, 16, record.incarnation);
    encode_integer(output, 24, record.parent_incarnation);
}

void kernel_bsd::process_information::encode_kinfo_proc64(
    std::span<std::byte, darwin::sysctl::arm64_kernel_process_info_size> output,
    std::uint32_t pid, const KernelSharedState::ProcessRecord& record,
    std::uint64_t user_stack)
{
    // XNU user64_kinfo_proc is a 296-byte extern_proc followed by a
    // 352-byte eproc. The kernel zeroes unused fields and pointer slots.
    constexpr std::uint32_t process_lp64 = 0x0000'0004U;
    constexpr std::uint32_t process_exiting = 0x0000'2000U;
    constexpr std::uint32_t process_no_remote_hang = 0x8000'0000U;
    constexpr std::uint32_t eproc_session_leader = 2U;
    auto flags = process_lp64;
    if (record.has_executed)
        flags |= darwin::sysctl::process_flag_exec;
    if (record.exited)
        flags |= process_exiting;
    if (record.vfs_no_remote_hang)
        flags |= process_no_remote_hang;
    const auto state = record.exited ? 5U : record.signal_stopped ? 4U : 2U;
    const auto exit = record.termination_signal != 0U
                          ? record.termination_signal & 0x7fU
                          : (record.exit_status & 0xffU) << 8U;
    const auto start = record.start_wall_nanoseconds;
    encode_integer(output, 0, start / 1'000'000'000U);
    encode_integer(output, 8,
        static_cast<std::uint32_t>(start / 1000U % 1'000'000U));
    encode_integer(output, 32, flags);
    output[36] = static_cast<std::byte>(state);
    encode_integer(output, 40, pid);
    encode_integer(output, 56, user_stack);
    output[242] = static_cast<std::byte>(record.nice_value);
    encode_command(output.subspan<243, 17>(), record.command);
    encode_integer(output, 280, static_cast<std::uint16_t>(exit));

    encode_integer(output, 392, record.uid); // e_pcred.p_ruid
    encode_integer(output, 396, record.effective_uid);
    encode_integer(output, 400, record.gid); // e_pcred.p_rgid
    encode_integer(output, 404, record.effective_gid);
    encode_integer(output, 420, record.effective_uid); // e_ucred.cr_uid
    const auto group_count = record.groups.count();
    encode_integer(output, 424, static_cast<std::uint16_t>(group_count));
    for (std::uint32_t index = 0; index < group_count; ++index) {
        encode_integer(output, 428U + 4U * index,
            record.groups.at(index, record.effective_gid));
    }
    encode_integer(output, 560, record.parent_pid);
    encode_integer(output, 564, record.membership->group());
    encode_integer(output, 572, UINT32_MAX); // e_tdev, NODEV
    if (record.membership->session == pid)
        encode_integer(output, 612, eproc_session_leader);
}

kernel_bsd::process_information::DirtyControlResult
kernel_bsd::process_information::dirty_control(KernelSharedState& state,
    const ProcessContext& caller, std::int32_t target_pid, std::uint32_t flavor,
    std::uint32_t flags)
{
    using namespace darwin::proc_info;
    std::uint32_t error { };
    std::uint32_t result { };
    std::uint32_t signal { };
    const std::lock_guard lock { state.mach_mutex };
    const auto target = target_pid > 0
        ? state.processes.find(static_cast<std::uint32_t>(target_pid))
        : state.processes.end();
    if (target == state.processes.end() ||
        (target->second.exited && flavor != dirty_control_get)) {
        error = darwin::error::no_such_process;
    } else {
        auto& record = target->second;
        const auto self = target_pid == static_cast<std::int32_t>(caller.pid);
        const auto parent = record.parent_pid == caller.pid;
        const auto root = caller.effective_uid == 0U;
        const auto owner = root || caller.effective_uid == record.effective_uid ||
            caller.uid == record.effective_uid;
        switch (flavor) {
        case dirty_control_track:
            if (!self && !parent && !root)
                error = darwin::error::operation_not_permitted;
            else if (((flags & dirty_allow_idle_exit) && !(flags & dirty_track)) ||
                     ((flags & dirty_launch_in_progress) && !(flags & dirty_track)) ||
                     ((flags & dirty_defer) && !(flags & dirty_allow_idle_exit)))
                error = darwin::error::invalid_argument;
            else
                record.dirty_tracking_flags |= flags &
                    (dirty_track | dirty_allow_idle_exit | dirty_defer |
                     dirty_launch_in_progress);
            break;
        case dirty_control_set:
            if (!owner)
                error = darwin::error::operation_not_permitted;
            else if (!(record.dirty_tracking_flags & dirty_track))
                error = darwin::error::invalid_argument;
            else if (flags != 0U &&
                     (record.dirty_tracking_flags & dirty_termination_requested))
                error = darwin::error::device_busy;
            else {
                auto& dirty = self ? record.dirty_self : record.dirty_shutdown;
                if (dirty == (flags != 0U))
                    error = darwin::error::already_in_progress;
                else {
                    dirty = flags != 0U;
                    if (self && !dirty &&
                        (record.dirty_tracking_flags & dirty_termination_requested))
                        signal = darwin::signal::kill;
                }
            }
            break;
        case dirty_control_get:
            if (record.dirty_tracking_flags & dirty_track) {
                result = record.dirty_tracking_flags &
                    (dirty_track | dirty_allow_idle_exit | dirty_launch_in_progress);
                if (record.dirty_self || record.dirty_shutdown)
                    result |= dirty_is_dirty;
            }
            break;
        case dirty_control_clear:
            if (!owner)
                error = darwin::error::operation_not_permitted;
            else if (!(record.dirty_tracking_flags & dirty_track) ||
                     !(flags & (dirty_defer | dirty_launch_in_progress)))
                error = darwin::error::invalid_argument;
            else
                record.dirty_tracking_flags &=
                    ~(flags & (dirty_defer | dirty_launch_in_progress));
            break;
        default:
            error = darwin::error::invalid_argument;
            break;
        }
    }
    return { result, error, signal };
}

kernel_bsd::process_information::TerminationRequest
kernel_bsd::process_information::request_termination(KernelSharedState& state,
    const ProcessContext& caller, std::int32_t target_pid)
{
    namespace error = darwin::error;
    if (target_pid <= 0)
        return { 0, error::invalid_argument };

    const std::lock_guard lock { state.mach_mutex };
    const auto pid = static_cast<std::uint32_t>(target_pid);
    const auto target = state.processes.find(pid);
    if (target == state.processes.end() || target->second.exited)
        return { 0, error::no_such_process };

    auto& record = target->second;
    // Darwin 13 proc_terminate uses cansignal(SIGKILL). The target's saved
    // UID remains relevant after it changes its effective UID.
    const auto saved = record.saved_uid.value_or(record.effective_uid);
    const auto matches = [&](std::uint32_t uid) {
        return uid == record.uid || uid == saved;
    };
    if (pid == caller.pid ||
        (caller.effective_uid != 0 && !matches(caller.uid) &&
            !matches(caller.effective_uid)) ||
        bsd::sandbox::enforce_locked(state, caller.pid,
            { .operation = "signal", .signal_self = false }) != 0) {
        return { 0, error::operation_not_permitted };
    }

    record.dirty_tracking_flags |= dirty_termination_requested;
    const auto clean = (record.dirty_tracking_flags & darwin::proc_info::dirty_track)
        && !record.dirty_self && !record.dirty_shutdown;
    return { clean ? darwin::signal::kill : darwin::signal::terminate, 0 };
}

bool CompatibilityKernel::dispatch_bsd_process_information(
    Cpu& cpu, std::uint32_t number)
{
    if (number == darwin::task_trace::inspect_syscall) {
        const auto& registers = cpu.registers();
        const auto pid = registers[0];
        const auto identity = std::uint64_t { registers[1] } |
            (std::uint64_t { registers[2] } << 32U);
        std::uint32_t error = 0;
        {
            std::lock_guard lock { shared_state_->mach_mutex };
            const auto target = shared_state_->processes.find(pid);
            if (process_.effective_uid != 0U)
                error = darwin::error::operation_not_permitted;
            else if (target == shared_state_->processes.end() ||
                     target->second.exited || target->second.incarnation != identity)
                error = darwin::error::no_entry;
            else if (!task_mig::TraceMemory::inspect_locked(*shared_state_, pid, identity))
                error = darwin::error::invalid_argument;
        }
        if (error)
            bsd_error(cpu, error);
        else
            bsd_success(cpu, 0U);
        return true;
    }

    if (number != darwin::proc_info::syscall_number)
        return false;

    const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
    const auto& registers = cpu.registers();
    const auto call = registers[0];
    const auto target_pid = static_cast<std::int32_t>(registers[1]);
    const auto flavor = registers[2];
    const auto output_address = registers[5];
    const auto output_size = registers[6];

    if (call == darwin::proc_info::call_dirty_control) {
        const auto control = kernel_bsd::process_information::dirty_control(
            *shared_state_, process_, target_pid, flavor, registers[3]);
        if (control.error != 0U || output_.verbose()) {
            output_.write("[process] dirty-control caller=" + std::to_string(process_.pid) +
                          " target=" + std::to_string(target_pid) +
                          " operation=" + std::to_string(flavor) +
                          " flags=" + std::to_string(registers[3]) +
                          " result=" + std::to_string(control.error) + "\n");
        }
        if (control.error != 0U)
            bsd_error(cpu, control.error);
        else
            bsd_success(cpu, control.result);
        return true;
    }

    if (call == darwin::proc_info::call_pid_info &&
        flavor == darwin::proc_info::flavor_pid_short_bsd_info) {
        constexpr auto size = darwin::proc_info::short_bsd_info_size;
        if (output_size < size) {
            bsd_error(cpu, darwin::error::no_memory);
            return true;
        }
        std::array<std::byte, size> output { };
        {
            std::lock_guard lock { shared_state_->mach_mutex };
            const auto target = shared_state_->processes.find(
                static_cast<std::uint32_t>(target_pid));
            if (target_pid <= 0 || target == shared_state_->processes.end()) {
                bsd_error(cpu, darwin::error::no_such_process);
                return true;
            }
            kernel_bsd::process_information::encode_short_bsd_info(output,
                static_cast<std::uint32_t>(target_pid), target->second);
        }
        if (output_address == 0 || !memory_.copy_to_user(output_address, output)) {
            bsd_error(cpu, darwin::error::bad_address);
            return true;
        }
        bsd_success(cpu, size);
        return true;
    }


    const auto include_bsd =
        flavor == darwin::proc_info::flavor_pid_bsd_info ||
        flavor == darwin::proc_info::flavor_pid_bsd_info_with_identity;
    const auto include_identity =
        flavor == darwin::proc_info::flavor_pid_unique_identifier_info ||
        flavor == darwin::proc_info::flavor_pid_bsd_info_with_identity;
    if (call == darwin::proc_info::call_pid_info &&
        (include_bsd || include_identity)) {
        const auto identity_offset = include_bsd
            ? darwin::proc_info::bsd_info_size : 0U;
        const auto size = identity_offset + (include_identity
            ? darwin::proc_info::unique_identifier_info_size : 0U);
        if (output_size < size) {
            bsd_error(cpu, darwin::error::no_memory);
            return true;
        }
        std::array<std::byte, darwin::proc_info::bsd_info_size +
                darwin::proc_info::unique_identifier_info_size>
            output { };
        {
            std::lock_guard lock { shared_state_->mach_mutex };
            const auto target = shared_state_->processes.find(
                static_cast<std::uint32_t>(target_pid));
            if (target_pid <= 0 || target == shared_state_->processes.end() ||
                target->second.exited) {
                bsd_error(cpu, darwin::error::no_such_process);
                return true;
            }
            if (include_identity) {
                const auto span = std::span { output }.subspan(identity_offset);
                kernel_bsd::process_information::encode_unique_identifier(
                    span.first<darwin::proc_info::unique_identifier_info_size>(),
                    target->second);
            }
            if (include_bsd)
                kernel_bsd::process_information::encode_bsd_info(
                    std::span { output }.first<darwin::proc_info::bsd_info_size>(),
                    static_cast<std::uint32_t>(target_pid), target->second);
        }
        if (output_address == 0 ||
            !memory_.copy_to_user(output_address, std::span { output }.first(size))) {
            bsd_error(cpu, darwin::error::bad_address);
            return true;
        }
        bsd_success(cpu, size);
        return true;
    }

    if (call != darwin::proc_info::call_pid_info ||
        flavor != darwin::proc_info::flavor_pid_path_info) {
        bsd_error(cpu, darwin::error::invalid_argument);
        return true;
    }
    if (output_size < darwin::proc_info::path_info_size) {
        bsd_error(cpu, darwin::error::no_memory);
        return true;
    }
    if (output_size > darwin::proc_info::path_info_max_size) {
        bsd_error(cpu, darwin::error::value_too_large);
        return true;
    }

    std::string executable_path;
    {
        std::lock_guard lock { shared_state_->mach_mutex };
        const auto target = target_pid > 0
                                ? shared_state_->processes.find(
                                      static_cast<std::uint32_t>(target_pid))
                                : shared_state_->processes.end();
        if (target == shared_state_->processes.end() || target->second.exited ||
            target->second.executable_path.empty()) {
            bsd_error(cpu, darwin::error::no_such_process);
            return true;
        }
        executable_path = target->second.executable_path;
    }

    if (executable_path.size() >= output_size) {
        bsd_error(cpu, darwin::error::no_memory);
        return true;
    }
    std::vector<std::byte> output(output_size, std::byte { 0 });
    for (std::size_t index = 0; index < executable_path.size(); ++index) {
        output[index] = static_cast<std::byte>(
            static_cast<unsigned char>(executable_path[index]));
    }
    if (output_address == 0 || !memory_.copy_to_user(output_address, output)) {
        bsd_error(cpu, darwin::error::bad_address);
        return true;
    }

    if (output_.verbose()) {
        output_.write("[process] pid-path caller=" + std::to_string(process_.pid) +
                      " target=" + std::to_string(target_pid) +
                      " path=" + executable_path + "\n");
    }
    bsd_success(cpu, 0);
    return true;
}

} // namespace ilemu
