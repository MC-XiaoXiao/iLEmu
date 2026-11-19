// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "../support.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_mach_ipc.hpp"

namespace ilemu {

std::shared_ptr<KernelSharedState::MachMqueue> KernelSharedState::make_mach_queue(
    std::uint32_t object, bool set)
{
    return std::make_shared<MachMqueue>(object, set,
        [version = darwin_version](const MachMessage& message, const PendingMachReceive& receive) {
            return static_cast<std::uint32_t>(mach_ipc::receive_buffer_size(
                message.bytes.size(), receive.options, version));
        },
        [this](std::uint32_t changed) { mach_queue_generation.note_enqueue(changed); });
}

void KernelSharedState::service_mach_receivers_locked(std::uint32_t object)
{
    const auto queue = mach_queue_locked(object);
    if (!queue)
        return;
    queue->service(clock.now());
    if (!queue->is_set)
        notify_send_possible_locked(object);
    else
        for (const auto member : mach_ready_members_locked(object))
            notify_send_possible_locked(member);
}

void KernelSharedState::cancel_mach_receives_locked(
    std::uint32_t task, std::optional<std::uint32_t> processor)
{
    mach_receive_waiters.cancel(task, processor, [&](MachMessage& message) {
        if (message.destination_send_once_object) {
            mach_port_objects.release_send_once(
                *message.destination_send_once_object);
            message.destination_send_once_object.reset();
        }
        mach_support::discard_mach_message_rights_locked(*this, message);
    });
}
} // namespace ilemu
