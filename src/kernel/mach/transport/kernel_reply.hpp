// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "../support.hpp"
#include "foundation/address_space.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/mig_wire_abi.hpp"
#include "memory_copyout.hpp"
#include <algorithm>
#include <array>
#include <cassert>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace ilemu::mach_ipc {
// ipc_kobject_server transfers the request reply right into a new message.
// The caller owns serial kernel dispatch; ordinary receive handles copyout and trailers.
inline std::optional<std::uint32_t> enqueue_kernel_reply_locked(
    KernelSharedState& state, MachMessage& request,
    std::uint32_t identifier, std::span<const std::uint32_t> payload,
    std::span<const MachMessage::PortTransfer> ports = { },
    std::span<const MachMessage::OolPortArray> arrays = { },
    bool complex = false,
    std::vector<MachMessage::OolPayload> memory = { })
{
    using namespace mach_support;
    const auto destination = request.reply_object;
    const auto right = request.reply_right;
    if (!destination || !right ||
        (*right != xnu::ipc::Right::Send &&
            *right != xnu::ipc::Right::SendOnce) ||
        !state.mach_port_objects.contains(*destination)) {
        // A produced send-once token must be destroyed even when the caller
        // supplied no usable reply port (ipc_kobject_server destroys reply).
        for (const auto& port : ports) {
            if (port.right == xnu::ipc::Right::SendOnce)
                enqueue_send_once_notification_locked(state, port.object);
            else if (port.right == xnu::ipc::Right::Receive)
                terminate_receive_object_locked(state, port.object);
        }
        discard_mach_message_rights_locked(state, request);
        return std::nullopt;
    }
    MachMessage reply;
    reply.bytes = std::move(request.bytes);
    reply.bytes.resize(
        darwin::mig_wire::message_header_size + payload.size_bytes());
    const auto disposition = *right == xnu::ipc::Right::Send ? 17U : 18U;
    const std::uint32_t header[] {
        disposition |
            (!complex && ports.empty() && arrays.empty() && memory.empty()
                    ? 0U
                    : darwin::mig_wire::message_complex_bit),
        static_cast<std::uint32_t>(reply.bytes.size()), *destination, 0, 0,
        identifier + 100U
    };
    for (std::size_t i = 0; i < 6; ++i)
        write_little_word(reply.bytes, i * 4U, header[i]);
    for (std::size_t i = 0; i < payload.size(); ++i)
        write_little_word(reply.bytes, 24U + i * 4U, payload[i]);
    reply.port_transfers.assign(ports.begin(), ports.end());
    reply.ool_port_arrays.assign(arrays.begin(), arrays.end());
    reply.ool_payloads = std::move(memory);
    for (const auto& port : ports) {
        // Newly produced Send rights become message-held only after a live
        // reply destination exists; receiver copyout installs the user refs.
        assert(port.right == xnu::ipc::Right::Send ||
               port.right == xnu::ipc::Right::SendOnce ||
               port.right == xnu::ipc::Right::Receive);
        if (port.right == xnu::ipc::Right::Send)
            ++state.mach_inflight_send_rights[port.object];
    }
    reply.destination = *destination;
    if (*right == xnu::ipc::Right::Send)
        reply.destination_send_object = destination;
    else
        reply.destination_send_once_object = destination;
    request.reply_object.reset();
    request.reply_right.reset();
    discard_mach_message_rights_locked(state, request);
    bool circular = false;
    for (const auto& port : ports) {
        if (port.right == xnu::ipc::Right::Receive &&
            state.mach_port_objects.check_circularity(port.object, *destination))
            circular = true;
    }
    if (circular) {
        // Destruction consumes the reply destination before its body, just
        // like ipc_kmsg_send for a circular kernel-produced message.
        discard_mach_message_rights_locked(state, reply);
        return std::nullopt;
    }
    state.enqueue_mach_message_locked(*destination, std::move(reply));
    return destination;
}
} // namespace ilemu::mach_ipc
