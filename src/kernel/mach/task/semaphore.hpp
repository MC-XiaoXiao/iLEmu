// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "../transport/kernel_reply.hpp"
#include "mach/task_mig_ids.hpp"

#include <bit>

namespace ilemu::task_mig {

// Hold mach_mutex while creating the semaphore and publishing its send right.
inline std::optional<std::uint32_t> create_semaphore_locked(
    KernelSharedState& state, std::uint32_t owner, std::int32_t count)
{
    const auto object = state.allocate_mach_object();
    state.mach_semaphores.emplace(
        object, KernelSharedState::MachSemaphore { count, owner, { } });
    if (!state.mach_port_objects.create(object)) {
        state.mach_semaphores.erase(object);
        return std::nullopt;
    }
    return object;
}

class Semaphore {
public:
    static bool handles(std::uint32_t identifier)
    {
        using namespace xnu::mig::task;
        return identifier == id(Routine::semaphore_create) ||
               identifier == id(Routine::semaphore_destroy);
    }

    static std::optional<std::uint32_t> dispatch_locked(
        KernelSharedState& state, std::uint32_t task,
        KernelSharedState::MachMessage& request)
    {
        using namespace darwin::mig_wire;
        using namespace mach_support;
        using namespace xnu::mig::task;
        const auto identifier =
            read_little_word(request.bytes, header_identifier_offset);
        const auto owner = state.task_port_pids.find(task);
        const auto fail = [&](std::uint32_t error) {
            const std::array<std::uint32_t, 3> payload { 0, 1, error };
            return mach_ipc::enqueue_kernel_reply_locked(
                state, request, identifier, payload);
        };
        if (owner == state.task_port_pids.end())
            return fail(darwin::mach::invalid_argument);
        const auto complex =
            (read_little_word(request.bytes, header_bits_offset) &
                message_complex_bit) != 0;
        if (identifier == id(Routine::semaphore_destroy)) {
            if (!complex ||
                request.bytes.size() !=
                    complex_descriptor_base + descriptor_size ||
                read_little_word(
                    request.bytes, complex_descriptor_count_offset) != 1 ||
                read_little_word(
                    request.bytes, descriptor_metadata_offset(0)) !=
                    port_descriptor_metadata(disposition_move_send))
                return fail(darwin::mig::bad_arguments);
            if (request.port_transfers.size() != 1)
                return fail(darwin::mach::invalid_argument);
            const auto object = request.port_transfers.front().object;
            const auto semaphore = state.mach_semaphores.find(object);
            if (semaphore == state.mach_semaphores.end() ||
                semaphore->second.owner_pid != owner->second)
                return fail(darwin::mach::invalid_argument);
            terminate_receive_object_locked(state, object);
            return fail(darwin::mach::success);
        }
        if (complex ||
            request.bytes.size() != simple_request_payload_base + 2 * word_size)
            return fail(darwin::mig::bad_arguments);
        const auto policy = read_little_word(
            request.bytes, semaphore_create_arguments[2].request_offset);
        const auto count = std::bit_cast<std::int32_t>(read_little_word(
            request.bytes, semaphore_create_arguments[3].request_offset));
        if (policy > 7 || count < 0)
            return fail(darwin::mach::invalid_argument);
        const auto semaphore =
            create_semaphore_locked(state, owner->second, count);
        if (!semaphore)
            return fail(darwin::mach::resource_shortage);
        const std::array<std::uint32_t, 4> payload { 1, *semaphore, 0,
            port_descriptor_metadata(disposition_move_send) };
        const std::array ports { KernelSharedState::MachMessage::PortTransfer {
            complex_descriptor_base, 0, std::nullopt, *semaphore,
            xnu::ipc::Right::Send, disposition_move_send } };
        const auto reply = mach_ipc::enqueue_kernel_reply_locked(
            state, request, identifier, payload, ports);
        if (!reply)
            terminate_receive_object_locked(state, *semaphore);
        return reply;
    }
};

} // namespace ilemu::task_mig
