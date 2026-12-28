// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "../transport/kernel_reply.hpp"
#include "kernel/kernel_mach_ipc.hpp"

#include <iterator>

namespace ilemu::port_mig {

class Peek {
public:
    static constexpr std::uint32_t identifier = 3209;

    // XNU 2422 mach_port_peek and ipc_mqueue_peek. The caller holds mach_mutex.
    static std::optional<std::uint32_t> dispatch_arm64_locked(
        KernelSharedState& state, KernelSharedState::MachMessage& request)
    {
        using namespace darwin::mig_wire;
        using mach_support::read_little_word;
        const auto error_reply = [&](std::uint32_t result) {
            return mach_ipc::enqueue_kernel_reply_locked(
                state, request, identifier, std::array { 0U, 1U, result });
        };
        const auto& bytes = request.bytes;
        if (bytes.size() != 48U ||
            (read_little_word(bytes, header_bits_offset) &
                message_complex_bit) != 0U)
            return error_reply(darwin::mig::bad_arguments);
        const auto target = state.task_port_pids.find(request.destination);
        if (target == state.task_port_pids.end() ||
            !state.mach_namespaces.contains_task(target->second))
            return error_reply(darwin::mach::invalid_task);
        const auto process = state.processes.find(target->second);
        if (process == state.processes.end() || process->second.exited)
            return error_reply(darwin::mach::invalid_task);
        const auto name = read_little_word(bytes, 32);
        if (name == xnu::ipc::null_name || name == xnu::ipc::dead_name)
            return error_reply(darwin::mach::invalid_right);
        const auto elements =
            (read_little_word(bytes, 36) >> trailer_elements_shift) &
            trailer_elements_mask;
        constexpr std::array trailer_sizes { trailer_minimum_size,
            trailer_sequence_size, trailer_sender_size, trailer_audit_size };
        const auto capacity = read_little_word(bytes, 44);
        if (elements >= trailer_sizes.size() ||
            trailer_sizes[elements] > capacity)
            return error_reply(darwin::mach::invalid_value);

        const auto entry = state.mach_namespaces.lookup(target->second, name);
        if (!entry)
            return error_reply(darwin::mach::invalid_name);
        if ((entry->type & xnu::ipc::type_mask(xnu::ipc::Right::Receive)) == 0)
            return error_reply(darwin::mach::invalid_right);
        const auto start =
            state.mach_port_objects.sequence_number(entry->object);
        if (!start)
            return error_reply(darwin::mach::invalid_right);
        const auto queue = state.mach_queues.find(entry->object);
        if (queue == state.mach_queues.end() || queue->second.empty())
            return error_reply(darwin::mach::failure);

        const auto sequence = read_little_word(bytes, 40);
        const auto offset = sequence == 0 ? 0 : sequence - *start;
        if ((sequence != 0 && sequence < *start) ||
            offset >= queue->second.size())
            return error_reply(darwin::mach::failure);
        const auto& message = *std::next(queue->second.cbegin(), offset);
        // The kernel exposes the queued kmsg size before user copyout.
        // Apple widens both header ports and uses 16-byte kernel descriptors.
        constexpr std::uint32_t kernel_header_delta = 8;
        constexpr std::uint32_t kernel_descriptor_delta = 4;
        const auto descriptors =
            (read_little_word(message.bytes, header_bits_offset) &
                message_complex_bit) != 0
                ? read_little_word(
                      message.bytes, complex_descriptor_count_offset)
                : 0U;
        const auto size = static_cast<std::uint32_t>(message.bytes.size()) +
                          kernel_header_delta +
                          descriptors * kernel_descriptor_delta;
        const auto selected = sequence == 0 ? *start : sequence;
        const auto trailer = mach_ipc::format_zero_trailer(
            message, selected, trailer_minimum_size);
        const auto trailer_size = trailer_sizes[elements];
        std::array<std::uint32_t,
            7U + trailer_audit_size / sizeof(std::uint32_t)>
            payload { 0U, 1U, darwin::mach::success, selected, size,
                read_little_word(message.bytes, header_identifier_offset),
                trailer_size };
        const auto words = trailer_size / sizeof(std::uint32_t);
        std::copy_n(trailer.begin(), words, payload.begin() + 7);
        return mach_ipc::enqueue_kernel_reply_locked(state, request, identifier,
            std::span { payload }.first(7U + words));
    }
};
} // namespace ilemu::port_mig
