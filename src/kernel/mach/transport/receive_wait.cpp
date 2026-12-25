// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "../support.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_mach_ipc.hpp"

namespace ilemu {

KernelSharedState::MachReceiveWaiters::Ticket*
KernelSharedState::preferred_mach_receive_waiter_locked(std::uint32_t destination)
{
    if (mach_receive_waiters.empty())
        return nullptr;
    auto* selected = mach_receive_waiters.first(destination);
    auto position =
        selected ? selected->receive.wait_queue_sequence : UINT64_MAX;
    if (const auto links = mach_port_set_links_by_member.find(destination);
        links != mach_port_set_links_by_member.end()) {
        for (const auto& link : links->second) {
            if (link.wait_queue_sequence >= position)
                continue;
            if (auto* receiver = mach_receive_waiters.first(link.set_object)) {
                selected = receiver;
                position = link.wait_queue_sequence;
            }
        }
    }
    return selected;
}

std::optional<XnuThreadId> KernelSharedState::handoff_mach_message_locked(
    std::uint32_t destination, MachMessage& message)
{
    if (mach_receive_waiters.empty())
        return std::nullopt;
    const auto queue = mach_queues.find(destination);
    // An older queued message must win over a newly arriving one.
    if (queue != mach_queues.end() && !queue->second.empty())
        return std::nullopt;
    const auto receiver = assign_mach_message_to_waiter_locked(destination, message);
    if (receiver)
        note_mach_message_dequeued_locked(destination);
    return receiver;
}

void KernelSharedState::handoff_queued_mach_messages_locked(
    std::uint32_t destination)
{
    if (mach_receive_waiters.empty())
        return;
    const auto queue = mach_queues.find(destination);
    if (queue == mach_queues.end())
        return;
    // XNU ipc_mqueue_add matches queued messages to new waiters immediately.
    // Once selected, delivery survives changes to the port's set membership.
    auto& messages = queue->second;
    while (!messages.empty() &&
           assign_mach_message_to_waiter_locked(destination, messages.front())) {
        messages.pop_front();
        note_mach_message_dequeued_locked(destination);
    }
}

std::optional<XnuThreadId> KernelSharedState::assign_mach_message_to_waiter_locked(
    std::uint32_t destination, MachMessage& message)
{
    using State = MachReceiveWaiters::State;
    for (;;) {
        auto* selected = preferred_mach_receive_waiter_locked(destination);
        if (!selected)
            return std::nullopt;
        const auto& receive = selected->receive;
        const auto object = *receive.receive_object;
        const auto right = receive.receive_is_port_set
                               ? xnu::ipc::Right::PortSet
                               : xnu::ipc::Right::Receive;
        if (!(receive.receive_is_port_set
                    ? mach_port_sets.contains(object)
                    : mach_port_objects.contains(object)) ||
            !mach_namespaces.owns_right(selected->task, object, right)) {
            mach_receive_waiters.complete(*selected, State::PortChanged);
            mach_queue_generation.note_enqueue(object);
            continue;
        }
        if (receive.deadline && clock.now() >= *receive.deadline) {
            mach_receive_waiters.complete(*selected, State::TimedOut);
            mach_queue_generation.note_enqueue(object);
            continue;
        }
        const auto message_size = selected->wide_descriptors
            ? mach_ipc::lp64_message_size(message.bytes)
            : message.bytes.size();
        selected->message_size = static_cast<std::uint32_t>(message_size);
        if ((receive.options & darwin::mach_message::option_receive_large) !=
                0 &&
            receive.receive_size <
                mach_ipc::receive_buffer_size(
                    message_size, receive.options, darwin_version)) {
            // LARGE reports size without consuming. Offer the same message
            // to the next waiter.
            mach_receive_waiters.complete(*selected, State::TooLarge);
            mach_queue_generation.note_enqueue(object);
            continue;
        }
        selected->destination = destination;
        selected->sequence_number =
            mach_port_objects.sequence_number(destination).value_or(0);
        static_cast<void>(
            mach_port_objects.increment_sequence_number(destination));
        selected->message.emplace(std::move(message));
        mach_receive_waiters.complete(*selected, State::MessageReady);
        mach_queue_generation.note_enqueue(object);
        const auto receiver = XnuThreadId { selected->task,
            static_cast<std::uint32_t>(receive.processor) };
        return receiver;
    }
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
