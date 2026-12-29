// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "../transport/kernel_reply.hpp"
#include "mach/task_mig_ids.hpp"

#include <array>
#include <optional>
#include <vector>

namespace ilemu::task_mig {

// The task service receives canonical descriptors. The transport expands the
// out-of-line port-array reply and allocates its guest storage on copyout.
class RegisteredPorts {
public:
    static bool handles(std::uint32_t identifier)
    {
        using namespace xnu::mig::task;
        return identifier == id(Routine::mach_ports_lookup) ||
               identifier == id(Routine::mach_ports_register);
    }

    static std::optional<std::uint32_t> dispatch_locked(
        KernelSharedState& state, std::uint32_t object,
        KernelSharedState::MachMessage& request)
    {
        using namespace darwin::mig_wire;
        using namespace mach_support;
        using namespace xnu::mig::task;

        const auto identifier =
            read_little_word(request.bytes, header_identifier_offset);
        const auto result = [&](std::uint32_t error) {
            const std::array<std::uint32_t, 3> payload { 0, 1, error };
            return mach_ipc::enqueue_kernel_reply_locked(
                state, request, identifier, payload);
        };
        const auto target = state.task_port_pids.find(object);
        if (target == state.task_port_pids.end())
            return result(darwin::mach::invalid_argument);
        const auto record = state.processes.find(target->second);
        if (record == state.processes.end() || record->second.exited)
            return result(darwin::mach::invalid_argument);

        const auto complex =
            (read_little_word(request.bytes, header_bits_offset) &
                message_complex_bit) != 0U;
        if (identifier == id(Routine::mach_ports_register)) {
            constexpr auto request_size = complex_descriptor_base +
                                          descriptor_size + ndr_record_size +
                                          word_size;
            if (!complex || request.bytes.size() != request_size ||
                read_little_word(
                    request.bytes, complex_descriptor_count_offset) != 1U)
                return result(darwin::mig::bad_arguments);
            const auto count =
                read_little_word(request.bytes, request_size - word_size);
            const auto metadata =
                read_little_word(request.bytes, descriptor_metadata_offset(0));
            const auto disposition =
                (metadata >> descriptor_disposition_shift) & 0xffU;
            if ((metadata >> descriptor_type_shift) !=
                    ool_ports_descriptor_type ||
                received_port_disposition(disposition) != disposition_move_send)
                return result(darwin::mig::type_error);
            if (count != read_little_word(
                             request.bytes, descriptor_offset(0) + word_size) ||
                count > PortSlots { }.size())
                return result(darwin::mach::invalid_argument);
            const auto ports = copy_in_registered(request, count);
            if (!ports)
                return result(darwin::mach::invalid_argument);

            // Keep the new right before releasing the old right, including
            // when the same port is registered again.
            auto& slots = state.mach_registered_ports[target->second];
            for (const auto new_object : *ports) {
                if (state.mach_port_objects.contains(new_object))
                    retain_kernel_send_right_locked(state, new_object);
            }
            const auto previous = slots;
            slots = *ports;
            for (const auto previous_object : previous) {
                if (state.mach_port_objects.contains(previous_object))
                    release_kernel_send_right_locked(state, previous_object);
            }
            return result(darwin::mach::success);
        }
        if (complex || request.bytes.size() != message_header_size)
            return result(darwin::mig::bad_arguments);

        PortSlots slots { };
        if (const auto found = state.mach_registered_ports.find(target->second);
            found != state.mach_registered_ports.end()) {
            slots = found->second;
        }
        constexpr auto count = static_cast<std::uint32_t>(PortSlots { }.size());
        KernelSharedState::MachMessage::OolPortArray array {
            .descriptor_offset = complex_descriptor_base,
            .count = count,
            .dead_elements = { }
        };
        std::vector<KernelSharedState::MachMessage::PortTransfer> transfers;
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto entry = slots[index];
            if (entry == xnu::ipc::null_name)
                continue;
            if (!state.mach_port_objects.contains(entry)) {
                array.dead_elements.push_back(index);
                continue;
            }
            transfers.push_back({ complex_descriptor_base, 0, index, entry,
                xnu::ipc::Right::Send, disposition_move_send });
        }
        const std::array<std::uint32_t, 7> payload { 1, 0, count,
            ool_ports_descriptor_metadata(
                disposition_move_send, false, ool_copy_physical),
            0, 1, count };
        return mach_ipc::enqueue_kernel_reply_locked(state, request, identifier,
            payload, transfers, std::span { &array, 1U });
    }

private:
    using PortSlots = std::array<std::uint32_t, 3>;

    static std::optional<PortSlots> copy_in_registered(
        const KernelSharedState::MachMessage& request, std::uint32_t count)
    {
        using namespace darwin::mig_wire;
        PortSlots slots { };
        if (count == 0U)
            return slots;
        if (request.ool_port_arrays.size() != 1U ||
            request.ool_port_arrays.front().descriptor_offset !=
                complex_descriptor_base ||
            request.ool_port_arrays.front().count != count)
            return std::nullopt;
        for (const auto index : request.ool_port_arrays.front().dead_elements) {
            if (index >= count)
                return std::nullopt;
            slots[index] = xnu::ipc::dead_name;
        }
        for (const auto& transfer : request.port_transfers) {
            if (transfer.descriptor_offset != complex_descriptor_base ||
                transfer.right != xnu::ipc::Right::Send ||
                !transfer.array_index || *transfer.array_index >= count ||
                slots[*transfer.array_index] != xnu::ipc::null_name)
                return std::nullopt;
            slots[*transfer.array_index] = transfer.object;
        }
        return slots;
    }
};

} // namespace ilemu::task_mig
