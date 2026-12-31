// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage guest host, task and thread exception-port masks and replies.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/mach/task.defs
// https://github.com/apple-oss-distributions/xnu/blob/xnu-3248.20.55/osfmk/kern/ipc_tt.c

#include "kernel/kernel.hpp"
#include "kernel/kernel_mach_task_identity.hpp"

#include "mach/mig_wire_abi.hpp"
#include "mach/host_priv_mig_ids.hpp"
#include "mach/task_mig_ids.hpp"
#include "mach/thread_act_mig_ids.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#include "support.hpp"
#include "task/exception_ports.hpp"
#include "transport/kernel_reply.hpp"

namespace ilemu {
namespace {

    using namespace mach_support;

    constexpr std::uint32_t mach_message_success = 0;
    constexpr std::uint32_t mach_receive_invalid_data = 0x10004008U;
    constexpr std::uint32_t kernel_resource_shortage = 3;
    constexpr std::uint32_t kernel_invalid_argument = 4;
    constexpr std::uint32_t kernel_invalid_right = 17;
    constexpr std::uint32_t kernel_invalid_capability = 20;
    constexpr std::uint32_t simple_reply_size = 36;
    constexpr std::uint32_t task_get_request_size = 36;
    constexpr std::uint32_t task_set_request_size = 60;
    constexpr std::size_t maximum_exception_handlers = 32;
    // Darwin 9 MIG reserves the complete array of 32 port descriptors before
    // NDR/masksCnt, then compacts only the three scalar arrays to masksCnt.
    constexpr std::uint32_t exception_reply_array_base_size =
        darwin::mig_wire::complex_descriptor_base +
        static_cast<std::uint32_t>(maximum_exception_handlers) *
            darwin::mig_wire::descriptor_size +
        darwin::mig_wire::ndr_record_size + sizeof(std::uint32_t);
    constexpr std::uint32_t exception_reply_entry_size =
        3U * sizeof(std::uint32_t);
    constexpr std::size_t first_exception_type = 1;
    constexpr std::uint32_t mach_exception_codes = 0x80000000U;
    // LP64 already includes EXC_RESOURCE and EXC_GUARD on Darwin 13.
    // Darwin 15 adds EXC_CORPSE_NOTIFY to both task and host interfaces.
    constexpr std::uint32_t valid_arm64_mask(DarwinVersion version)
    {
        return (1U << (version >= DarwinGeneration::Ios9 ? 14U : 13U)) - 2U;
    }

    bool valid_exception_behavior(std::uint32_t behavior)
    {
        const auto mode = behavior & ~mach_exception_codes;
        return mode >= 1U && mode <= 3U;
    }

    void replace_exception_actions_locked(KernelSharedState& state,
        KernelSharedState::TaskExceptionActions& actions, std::uint32_t mask,
        const KernelSharedState::TaskExceptionAction& replacement)
    {
        for (std::size_t type = first_exception_type;
            type < KernelSharedState::task_exception_type_count; ++type) {
            if ((mask & (1U << type)) == 0)
                continue;
            auto& action = actions[type];
            const auto previous_port = action.port_object;
            const bool changed = previous_port != replacement.port_object;
            if (changed && replacement.port_object != xnu::ipc::null_name &&
                replacement.port_object != xnu::ipc::dead_name) {
                state.exception_port_references.insert(replacement.port_object);
                retain_kernel_send_right_locked(state, replacement.port_object);
            }
            action = replacement;
            if (changed)
                release_kernel_send_right_locked(state, previous_port);
        }
    }

    [[nodiscard]] std::uint32_t valid_exception_mask(
        DarwinVersion version) noexcept
    {
        const auto count =
            (version >= DarwinGeneration::Ios9)   ? std::size_t { 14 }
            : (version == DarwinGeneration::Ios8) ? std::size_t { 13 }
                                                  : std::size_t { 11 };
        return (1U << count) - 2U;
    }

    static_assert(exception_reply_array_base_size == 424);
    static_assert(exception_reply_array_base_size +
                      maximum_exception_handlers * exception_reply_entry_size ==
                  808);

    struct ExceptionGroup {
        std::uint32_t mask { };
        KernelSharedState::TaskExceptionAction action;
    };

    bool write_words(AddressSpace& memory, std::uint32_t address,
        std::span<const std::uint32_t> words)
    {
        for (std::size_t index = 0; index < words.size(); ++index) {
            if (!memory.write32(address + static_cast<std::uint32_t>(
                                              index * sizeof(std::uint32_t)),
                    words[index])) {
                return false;
            }
        }
        return true;
    }

    std::uint32_t write_simple_reply(AddressSpace& memory,
        std::uint32_t address, std::uint32_t local_port,
        std::uint32_t message_id, std::uint32_t kernel_result)
    {
        const std::array<std::uint32_t,
            simple_reply_size / sizeof(std::uint32_t)>
            reply {
                darwin::mig_wire::message_bits(
                    darwin::mig_wire::disposition_move_send_once),
                simple_reply_size,
                local_port,
                0,
                0,
                message_id + 100,
                0,
                1,
                kernel_result,
            };
        return write_words(memory, address, reply) ? mach_message_success
                                                   : mach_receive_invalid_data;
    }

    std::string hexadecimal(std::uint32_t value)
    {
        std::ostringstream stream;
        stream << std::hex << value;
        return stream.str();
    }

    std::optional<std::uint32_t> task_object_for_name_locked(
        const KernelSharedState& state, std::uint32_t caller,
        std::uint32_t name)
    {
        const auto object = resolve_name_with_right(
            state, caller, name, xnu::ipc::Right::Send);
        if (!object || !state.task_port_pids.contains(*object))
            return std::nullopt;
        return object;
    }

    std::optional<std::uint32_t> thread_object_for_name_locked(
        const KernelSharedState& state, std::uint32_t caller,
        std::uint32_t name)
    {
        const auto object = resolve_name_with_right(
            state, caller, name, xnu::ipc::Right::Send);
        if (!object || !find_thread_owner(state, *object))
            return std::nullopt;
        return object;
    }

    std::optional<std::uint32_t> host_object_for_name_locked(
        const KernelSharedState& state, std::uint32_t caller,
        std::uint32_t name)
    {
        const auto object = resolve_name_with_right(
            state, caller, name, xnu::ipc::Right::Send);
        if (!object || *object != mach_task_identity::initial_host_self_name)
            return std::nullopt;
        return object;
    }

    std::vector<ExceptionGroup> group_exception_actions(
        const KernelSharedState::TaskExceptionActions& actions,
        std::uint32_t mask)
    {
        std::vector<ExceptionGroup> groups;
        for (std::size_t type = first_exception_type;
            type < KernelSharedState::task_exception_type_count; ++type) {
            const auto type_mask = 1U << type;
            if ((mask & type_mask) == 0)
                continue;
            const auto existing = std::find_if(
                groups.begin(), groups.end(), [&](const auto& group) {
                    return group.action == actions[type];
                });
            if (existing == groups.end()) {
                groups.push_back(ExceptionGroup { type_mask, actions[type] });
            } else {
                existing->mask |= type_mask;
            }
        }
        return groups;
    }

    void append_query_reply(std::vector<std::uint32_t>& words,
        std::span<const ExceptionGroup> groups,
        std::span<const std::uint32_t> names)
    {
        // Darwin MIG reserves all handler descriptors and compacts the
        // three scalar arrays to the actual number of grouped handlers.
        words.push_back(maximum_exception_handlers);
        for (std::size_t index = 0; index < maximum_exception_handlers;
            ++index) {
            words.push_back(
                index < names.size() ? names[index] : xnu::ipc::null_name);
            words.push_back(0);
            words.push_back(darwin::mig_wire::port_descriptor_metadata(
                darwin::mig_wire::disposition_move_send));
        }
        words.push_back(0);
        words.push_back(1);
        words.push_back(static_cast<std::uint32_t>(groups.size()));
        for (const auto& group : groups)
            words.push_back(group.mask);
        for (const auto& group : groups)
            words.push_back(group.action.behavior);
        for (const auto& group : groups)
            words.push_back(group.action.flavor);
    }

} // namespace

std::optional<std::uint32_t> mach_exception_ports::get_locked(
    KernelSharedState& state, KernelSharedState::MachMessage& request)
{
    using namespace darwin::mig_wire;
    using namespace mach_support;
    using namespace xnu::mig::task;
    constexpr auto thread_id = xnu::mig::thread_act::id(
        xnu::mig::thread_act::Routine::thread_get_exception_ports);
    static_assert(xnu::mig::thread_act::thread_get_exception_ports_arguments[1].request_offset ==
        task_get_exception_ports_arguments[1].request_offset);
    const bool thread = read_little_word(request.bytes, header_identifier_offset) == thread_id;
    const bool host = !thread && request.destination == mach_task_identity::initial_host_self_name;
    const auto identifier = thread ? thread_id : host
        ? xnu::mig::host_priv::id(xnu::mig::host_priv::Routine::host_get_exception_ports)
        : id(Routine::task_get_exception_ports);
    const auto reply_error = [&](std::uint32_t error) {
        return mach_ipc::enqueue_kernel_reply_locked(state, request, identifier,
            std::array<std::uint32_t, 3> { 0, 1, error });
    };
    if (request.bytes.size() != task_get_request_size ||
        (read_little_word(request.bytes, header_bits_offset) &
            message_complex_bit) != 0)
        return reply_error(darwin::mig::bad_arguments);

    const auto mask = read_little_word(
        request.bytes, task_get_exception_ports_arguments[1].request_offset);
    if ((mask & ~valid_arm64_mask(state.darwin_version)) != 0)
        return reply_error(darwin::mach::invalid_argument);
    if (thread) {
        if (request.destination_send_object != request.destination ||
            !find_thread_owner(state, request.destination))
            return reply_error(darwin::mach::invalid_argument);
    } else if (!host) {
        const auto target = state.task_port_pids.find(request.destination);
        if (target == state.task_port_pids.end())
            return reply_error(darwin::mach::invalid_argument);
        const auto process = state.processes.find(target->second);
        if (process == state.processes.end() || process->second.exited)
            return reply_error(darwin::mach::failure);
    }

    const KernelSharedState::TaskExceptionActions defaults { };
    const auto actions = state.exception_port_actions.find(request.destination);
    const auto& selected = host ? state.host_exception_actions
        : actions == state.exception_port_actions.end() ? defaults : actions->second;
    // Thread actions are allocated lazily. A thread with no overrides
    // reports zero handlers, unlike a task with a default null handler.
    const auto groups = thread && actions == state.exception_port_actions.end()
        ? std::vector<ExceptionGroup> {} : group_exception_actions(selected, mask);
    std::vector<std::uint32_t> names;
    std::vector<KernelSharedState::MachMessage::PortTransfer> ports;
    for (const auto& group : groups) {
        const auto object = group.action.port_object;
        if (object != xnu::ipc::null_name &&
            state.mach_port_objects.contains(object)) {
            ports.push_back({ descriptor_offset(names.size()), 0, std::nullopt,
                object, xnu::ipc::Right::Send, disposition_move_send });
            names.push_back(object);
        } else {
            names.push_back(object == xnu::ipc::dead_name ? object
                                                        : xnu::ipc::null_name);
        }
    }
    std::vector<std::uint32_t> payload;
    append_query_reply(payload, groups, names);
    return mach_ipc::enqueue_kernel_reply_locked(
        state, request, identifier, payload, ports, { }, true);
}

namespace {

std::optional<std::uint32_t> set_exception_ports_locked(
    KernelSharedState& state, KernelSharedState::MachMessage& request,
    std::uint32_t identifier, bool host)
{
    using namespace darwin::mig_wire;
    using namespace xnu::mig::task;
    namespace ipc = xnu::ipc;

    const auto reply = [&](std::uint32_t status) {
        return mach_ipc::enqueue_kernel_reply_locked(state, request, identifier,
            std::array<std::uint32_t, 3> { 0, 1, status });
    };
    constexpr auto& arguments = task_set_exception_ports_arguments;
    constexpr auto& host_arguments = xnu::mig::host_priv::host_set_exception_ports_arguments;
    static_assert(host_arguments[1].request_offset == arguments[1].request_offset);
    static_assert(host_arguments[2].request_offset == arguments[2].request_offset);
    static_assert(host_arguments[3].request_offset == arguments[3].request_offset);
    static_assert(host_arguments[4].request_offset == arguments[4].request_offset);
    constexpr auto port_offset = arguments[2].request_offset;
    const auto& bytes = request.bytes;
    const auto metadata = read_little_word(bytes, port_offset + 8U);
    if (bytes.size() != task_set_request_size ||
        (read_little_word(bytes, header_bits_offset) & message_complex_bit) == 0 ||
        read_little_word(bytes, complex_descriptor_count_offset) != 1U ||
        metadata >> descriptor_type_shift != port_descriptor_type)
        return reply(darwin::mig::bad_arguments);
    const auto disposition = (metadata >> descriptor_disposition_shift) & 0xffU;
    if (right_for_disposition(disposition) != ipc::Right::Send)
        return reply(darwin::mig::type_error);

    const auto mask = read_little_word(bytes, arguments[1].request_offset);
    const auto behavior = read_little_word(bytes, arguments[3].request_offset);
    const auto flavor = read_little_word(bytes, arguments[4].request_offset);
    if ((mask & ~valid_arm64_mask(state.darwin_version)) != 0)
        return reply(darwin::mach::invalid_argument);
    if (identifier == xnu::mig::thread_act::id(
            xnu::mig::thread_act::Routine::thread_set_exception_ports)) {
        if (request.destination_send_object != request.destination ||
            !mach_support::find_thread_owner(state, request.destination))
            return reply(darwin::mach::invalid_argument);
    } else if (!host) {
        const auto target = state.task_port_pids.find(request.destination);
        if (target == state.task_port_pids.end())
            return reply(darwin::mach::invalid_argument);
        const auto process = state.processes.find(target->second);
        if (process == state.processes.end() || process->second.exited)
            return reply(darwin::mach::failure);
    }

    const auto name = read_little_word(bytes, port_offset);
    auto object = name;
    if (name != ipc::null_name && name != ipc::dead_name) {
        // Mach copyin already consumed moved user references and retained
        // this right in the message. Install a distinct send reference for
        // every selected action before reply construction drops copyin.
        const auto& transfers = request.port_transfers;
        if (transfers.size() != 1U ||
            transfers.front().descriptor_offset != port_offset ||
            transfers.front().array_index ||
            transfers.front().right != ipc::Right::Send ||
            !state.mach_port_objects.contains(transfers.front().object))
            return reply(kernel_invalid_capability);
        if (!valid_exception_behavior(behavior))
            return reply(darwin::mach::invalid_argument);
        object = transfers.front().object;
    }
    if (mask != 0U)
        replace_exception_actions_locked(state, host ? state.host_exception_actions
                : state.exception_port_actions[request.destination], mask,
            { object, behavior, flavor });
    return reply(darwin::mach::success);
}

} // namespace

std::optional<std::uint32_t> mach_exception_ports::thread_set_locked(
    KernelSharedState& state, KernelSharedState::MachMessage& request)
{
    using namespace xnu::mig::thread_act;
    constexpr auto& task = xnu::mig::task::task_set_exception_ports_arguments;
    static_assert(thread_set_exception_ports_arguments[1].request_offset == task[1].request_offset);
    static_assert(thread_set_exception_ports_arguments[2].request_offset == task[2].request_offset);
    static_assert(thread_set_exception_ports_arguments[3].request_offset == task[3].request_offset);
    static_assert(thread_set_exception_ports_arguments[4].request_offset == task[4].request_offset);
    return set_exception_ports_locked(
        state, request, id(Routine::thread_set_exception_ports), false);
}

std::optional<std::uint32_t> mach_exception_ports::task_set_locked(
    KernelSharedState& state, KernelSharedState::MachMessage& request)
{
    using namespace xnu::mig::task;
    return set_exception_ports_locked(
        state, request, id(Routine::task_set_exception_ports), false);
}

std::optional<std::uint32_t> mach_exception_ports::host_set_locked(
    KernelSharedState& state, KernelSharedState::MachMessage& request)
{
    using namespace xnu::mig::host_priv;
    return set_exception_ports_locked(
        state, request, id(Routine::host_set_exception_ports), true);
}

bool CompatibilityKernel::dispatch_mach_exception_ports_message(
    Cpu& cpu, const MachMessageRequest& request)
{
    const auto valid_mask = valid_exception_mask(shared_state_->darwin_version);
    const auto task_set_id =
        mig_message_id(xnu::mig::task::Routine::task_set_exception_ports);
    const auto task_get_id =
        mig_message_id(xnu::mig::task::Routine::task_get_exception_ports);
    const auto thread_set_id = mig_message_id(
        xnu::mig::thread_act::Routine::thread_set_exception_ports);
    const auto thread_get_id = mig_message_id(
        xnu::mig::thread_act::Routine::thread_get_exception_ports);
    const auto is_thread = request.identifier == thread_set_id ||
                           request.identifier == thread_get_id;
    const auto host_set_id = mig_message_id(
        xnu::mig::host_priv::Routine::host_set_exception_ports);
    const auto host_get_id = mig_message_id(
        xnu::mig::host_priv::Routine::host_get_exception_ports);
    const auto is_host = request.identifier == host_set_id ||
                         request.identifier == host_get_id;
    const auto is_set = request.identifier == task_set_id ||
                        request.identifier == host_set_id ||
                        request.identifier == thread_set_id;
    if (!is_thread && !is_host && request.identifier != task_set_id &&
        request.identifier != task_get_id)
        return false;

    // Host-privileged MIG numbers overlap bootstrap routines. Determine the
    // service before interpreting its request or writing an inline reply.
    if (is_host) {
        const std::lock_guard lock { shared_state_->mach_mutex };
        if (!host_object_for_name_locked(*shared_state_, process_.pid,
                request.remote_port))
            return false;
    }

    const auto target_for_name = [&](const KernelSharedState& state,
                                     std::uint32_t caller, std::uint32_t name) {
        if (is_host)
            return host_object_for_name_locked(state, caller, name);
        if (is_thread)
            return thread_object_for_name_locked(state, caller, name);
        return task_object_for_name_locked(state, caller, name);
    };
    const std::string target_kind = is_host ? "host" : is_thread ? "thread" : "task";

    auto& registers = cpu.registers();
    if (registers[3] < simple_reply_size) {
        registers[0] = mach_receive_invalid_data;
        return true;
    }

    if (is_set) {
        const auto& arguments = is_thread
            ? xnu::mig::thread_act::thread_set_exception_ports_arguments
            : xnu::mig::task::task_set_exception_ports_arguments;
        const auto descriptor_count =
            memory_.read32(request.address +
                           darwin::mig_wire::complex_descriptor_count_offset);
        const auto port_name =
            memory_.read32(request.address + arguments[2].request_offset);
        const auto descriptor =
            memory_.read32(request.address + arguments[2].request_offset +
                           2U * sizeof(std::uint32_t));
        const auto exception_mask =
            memory_.read32(request.address + arguments[1].request_offset);
        const auto behavior =
            memory_.read32(request.address + arguments[3].request_offset);
        const auto flavor =
            memory_.read32(request.address + arguments[4].request_offset);
        const auto descriptor_type =
            descriptor ? *descriptor >> darwin::mig_wire::descriptor_type_shift
                       : std::numeric_limits<std::uint32_t>::max();
        const auto disposition =
            descriptor ? (*descriptor >>
                             darwin::mig_wire::descriptor_disposition_shift) &
                             0xffU
                       : 0U;
        const auto received_right = right_for_disposition(disposition);
        const auto source_right = source_right_for_disposition(disposition);
        std::uint32_t result = mach_message_success;
        std::uint32_t target_object = 0;
        std::uint32_t port_object = 0;
        {
            std::lock_guard mach_lock { shared_state_->mach_mutex };
            const auto target = target_for_name(
                *shared_state_, process_.pid, request.remote_port);
            target_object = target.value_or(0);
            const auto port =
                port_name && *port_name == xnu::ipc::null_name
                    ? std::optional<std::uint32_t> { xnu::ipc::null_name }
                : port_name && source_right
                    ? resolve_name_with_right(*shared_state_, process_.pid,
                          *port_name, *source_right)
                    : std::nullopt;
            port_object = port.value_or(0);
            const auto valid_wire =
                registers[2] >= task_set_request_size &&
                (request.bits & darwin::mig_wire::message_complex_bit) != 0 &&
                descriptor_count && *descriptor_count == 1 && descriptor &&
                descriptor_type == darwin::mig_wire::port_descriptor_type;
            const auto valid_behavior =
                port_object == xnu::ipc::null_name ||
                (behavior && valid_exception_behavior(*behavior));
            const auto valid_port_right =
                port_object == xnu::ipc::null_name ||
                (received_right && source_right &&
                    *received_right == xnu::ipc::Right::Send);
            if (!valid_wire || !exception_mask || !behavior || !flavor ||
                !target || (*exception_mask & ~valid_mask) != 0) {
                result = kernel_invalid_argument;
            } else if (!port || !valid_port_right) {
                result = kernel_invalid_capability;
            } else if (!valid_behavior) {
                result = kernel_invalid_argument;
            } else if (disposition == darwin::mig_wire::disposition_move_send &&
                       *port_name != xnu::ipc::null_name &&
                       !consume_moved_right_locked(*shared_state_, process_.pid,
                           *port_name, xnu::ipc::Right::Send, true)) {
                result = kernel_invalid_right;
            } else {
                auto& actions = is_host
                                    ? shared_state_->host_exception_actions
                                    : shared_state_->exception_port_actions[*target];
                replace_exception_actions_locked(*shared_state_, actions,
                    *exception_mask, { port_object, *behavior, *flavor });
                if (disposition == darwin::mig_wire::disposition_make_send &&
                    port_object != xnu::ipc::null_name) {
                    static_cast<void>(shared_state_->mach_port_objects
                            .increment_make_send_count(port_object));
                }
            }
        }
        registers[0] = write_simple_reply(memory_, request.address,
            request.local_port, request.identifier, result);
        output_.write("[mach] " + target_kind + "_set_exception_ports caller=" +
                      std::to_string(process_.pid) +
                      " target=" + std::to_string(target_object) + " mask=0x" +
                      hexadecimal(exception_mask.value_or(0)) +
                      " port=" + std::to_string(port_object) +
                      " behavior=" + std::to_string(behavior.value_or(0)) +
                      " flavor=" + std::to_string(flavor.value_or(0)) +
                      " result=" + std::to_string(result) + "\n");
        return true;
    }

    const auto& arguments = is_thread
        ? xnu::mig::thread_act::thread_get_exception_ports_arguments
        : xnu::mig::task::task_get_exception_ports_arguments;
    const auto exception_mask =
        memory_.read32(request.address + arguments[1].request_offset);
    std::uint32_t target_object = 0;
    std::uint32_t result = mach_message_success;
    std::vector<ExceptionGroup> groups;
    std::vector<std::uint32_t> handler_names;
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        const auto target = target_for_name(
                *shared_state_, process_.pid, request.remote_port);
        target_object = target.value_or(0);
        if (registers[2] < task_get_request_size || !exception_mask || !target ||
            (*exception_mask & ~valid_mask) != 0) {
            result = kernel_invalid_argument;
        } else {
            const KernelSharedState::TaskExceptionActions defaults { };
            const auto actions = shared_state_->exception_port_actions.find(*target);
            // XNU allocates per-thread actions lazily. An untouched thread
            // reports zero entries, rather than a group of null handlers.
            if (!is_thread || actions != shared_state_->exception_port_actions.end()) {
                groups = group_exception_actions(is_host
                        ? shared_state_->host_exception_actions
                        : actions == shared_state_->exception_port_actions.end()
                            ? defaults
                            : actions->second,
                    *exception_mask);
            }
            const auto reply_size = exception_reply_array_base_size +
                                    static_cast<std::uint32_t>(groups.size()) *
                                        exception_reply_entry_size;
            if (registers[3] < reply_size) {
                registers[0] = mach_receive_invalid_data;
                return true;
            }
            handler_names.reserve(groups.size());
            for (const auto& group : groups) {
                if (group.action.port_object == xnu::ipc::null_name ||
                    group.action.port_object == xnu::ipc::dead_name) {
                    handler_names.push_back(group.action.port_object);
                    continue;
                }
                const auto name = shared_state_->mach_namespaces.copyout(
                    process_.pid, group.action.port_object,
                    xnu::ipc::type_mask(xnu::ipc::Right::Send));
                if (!name) {
                    result = kernel_resource_shortage;
                    handler_names.clear();
                    groups.clear();
                    break;
                }
                handler_names.push_back(*name);
            }
        }
    }
    if (result != mach_message_success) {
        registers[0] = write_simple_reply(memory_, request.address,
            request.local_port, request.identifier, result);
    } else {
        const auto count = static_cast<std::uint32_t>(groups.size());
        const auto reply_size = exception_reply_array_base_size +
                                count * exception_reply_entry_size;
        std::vector<std::uint32_t> reply {
            darwin::mig_wire::message_bits(
                darwin::mig_wire::disposition_move_send_once, 0, true),
            reply_size,
            request.local_port,
            0,
            0,
            request.identifier + 100,
        };
        append_query_reply(reply, groups, handler_names);
        registers[0] = write_words(memory_, request.address, reply)
                           ? mach_message_success
                           : mach_receive_invalid_data;
    }
    output_.write("[mach] " + target_kind + "_get_exception_ports caller=" +
                  std::to_string(process_.pid) +
                  " remote=" + std::to_string(request.remote_port) +
                  " target=" + std::to_string(target_object) + " mask=0x" +
                  hexadecimal(exception_mask.value_or(0)) +
                  " count=" + std::to_string(groups.size()) +
                  " result=" + std::to_string(result) + "\n");
    return true;
}

} // namespace ilemu
