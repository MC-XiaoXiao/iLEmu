// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "port/notifications.hpp"
#include "transport/kernel_reply.hpp"
#include "transport/port_copyout.hpp"

namespace ilemu::port_mig {
using namespace mach_support;

std::optional<std::uint32_t> Notifications::dispatch_locked(
    KernelSharedState& state, std::uint32_t object,
    MachMessage& request)
{
    return reply_locked(state, request, evaluate_locked(state, object, request));
}

Notifications::Result Notifications::evaluate_locked(KernelSharedState& state,
    std::uint32_t object, MachMessage& request)
{
    Result result { darwin::mig::bad_arguments, 0U };
    if (request.bytes.size() == 60U &&
        (read_little_word(request.bytes, 0U) &
            darwin::mig_wire::message_complex_bit) != 0U &&
        read_little_word(request.bytes, 24U) == 1U) {
        const auto descriptor = read_little_word(request.bytes, 36U);
        if ((descriptor >> 24U) != 0U ||
            darwin::mig_wire::received_port_disposition(
                (descriptor >> 16U) & 0xffU) != 18U) {
            result.error = darwin::mig::type_error;
        } else {
            auto notify = read_little_word(request.bytes, 28U);
            for (const auto& transfer : request.port_transfers) {
                if (transfer.descriptor_offset == 28U)
                    notify = transfer.object;
            }
            result = register_locked(state, object,
                read_little_word(request.bytes, 48U),
                read_little_word(request.bytes, 52U),
                read_little_word(request.bytes, 56U), notify);
            if (result.error == 0U) {
                // The request now owns (or has delivered) this send-once
                // token. Failed calls leave it for ordinary IPC destruction.
                std::erase_if(request.port_transfers, [](const auto& port) {
                    return port.descriptor_offset == 28U;
                });
            }
        }
    }
    return result;
}

std::optional<std::uint32_t> Notifications::reply_locked(KernelSharedState& state,
    MachMessage& request, Result result)
{
    const auto identifier = read_little_word(request.bytes, 20U);
    if (result.error != 0U) {
        const std::array<std::uint32_t, 3> payload { 0U, 1U, result.error };
        return mach_ipc::enqueue_kernel_reply_locked(
            state, request, identifier, payload);
    }
    auto previous = result.previous;
    if (previous != 0U && !state.mach_port_objects.contains(previous))
        previous = xnu::ipc::dead_name;
    const std::array<std::uint32_t, 4> payload {
        1U, previous, 0U, 18U << 16U };
    const std::array<MachMessage::PortTransfer, 1> ports {
        { { 28U, 0U, std::nullopt, previous, xnu::ipc::Right::SendOnce, 18U } }
    };
    return mach_ipc::enqueue_kernel_reply_locked(state, request, identifier,
        payload, std::span { ports }.first(
            previous != 0U && previous != xnu::ipc::dead_name ? 1U : 0U),
        { }, true);
}
Notifications::Result Notifications::register_locked(KernelSharedState& state,
    std::uint32_t object, std::uint32_t name, std::uint32_t kind,
    std::uint32_t sync, std::uint32_t notify)
{
    // mach_port_request_notification: validation precedes request replacement.
    const auto target = state.task_port_pids.find(object);
    if (target == state.task_port_pids.end())
        return { darwin::mach::invalid_task };
    const auto task = target->second;
    const auto process = state.processes.find(task);
    if (process == state.processes.end() || process->second.exited ||
        !state.mach_namespaces.contains_task(task))
        return { darwin::mach::invalid_task };
    if (notify == xnu::ipc::dead_name)
        return { 20U }; // KERN_INVALID_CAPABILITY
    const bool modern = (state.darwin_version >= DarwinGeneration::Ios4);
    const bool send_possible = kind == mach_notify_send_possible;
    const bool name_request = kind == mach_notify_dead_name || send_possible;
    if ((!name_request && kind != mach_notify_port_destroyed &&
            kind != mach_notify_no_senders) || (send_possible && !modern))
        return { 18U }; // KERN_INVALID_VALUE
    if (kind == mach_notify_port_destroyed && sync != 0U)
        return { 18U };
    if (name == xnu::ipc::null_name || name == xnu::ipc::dead_name)
        return { name_request ? darwin::mach::invalid_argument :
                                darwin::mach::invalid_right };
    const auto entry = state.mach_namespaces.lookup(task, name);
    if (!entry)
        return { darwin::mach::invalid_name };
    const auto receive = xnu::ipc::type_mask(xnu::ipc::Right::Receive);
    if (!name_request) {
        if ((entry->type & receive) == 0U)
            return { darwin::mach::invalid_right };
        const auto key = std::pair { entry->object, kind };
        Result result;
        if (const auto old = state.mach_notifications.find(key);
            old != state.mach_notifications.end()) {
            result.previous = old->second.notify_object;
            state.mach_notifications.erase(old);
        }
        if (notify != 0U) {
            state.mach_notifications.emplace(key,
                KernelSharedState::MachNotificationRequest { notify, sync });
            if (kind == mach_notify_no_senders)
                static_cast<void>(enqueue_no_senders_notification_locked(
                    state, entry->object));
        }
        return result;
    }
    const auto key = std::pair { task, name };
    const auto old = state.mach_dead_name_notifications.find(key);
    // XNU1699 checks empty cancellation before the entry type; XNU792 does not.
    if (modern && notify == 0U && old == state.mach_dead_name_notifications.end())
        return { };
    const auto port_rights = receive |
        xnu::ipc::type_mask(xnu::ipc::Right::Send) |
        xnu::ipc::type_mask(xnu::ipc::Right::SendOnce);
    if ((entry->type & port_rights) == 0U) {
        if ((entry->type & xnu::ipc::type_mask(xnu::ipc::Right::DeadName)) == 0U)
            return { darwin::mach::invalid_right };
        if ((!send_possible && sync == 0U) || notify == 0U)
            return { darwin::mach::invalid_argument };
        // The supported XNU792–2782 contracts reject an overflowing uref.
        if (!state.mach_namespaces.modify_references(
                task, name, xnu::ipc::Right::DeadName, 1))
            return { 19U }; // KERN_UREFS_OVERFLOW
        enqueue_dead_name_notification_locked(state, notify, name);
        return { };
    }
    const auto port = state.mach_port_objects.lookup(entry->object);
    if (!port)
        return { darwin::mach::invalid_right };
    const bool immediate = send_possible && sync != 0U &&
        ((entry->type & xnu::ipc::type_mask(xnu::ipc::Right::SendOnce)) != 0U ||
            port->kernel_owned ||
            state.mach_message_count_locked(entry->object) < port->queue_limit);
    const bool needs_slot = notify != 0U && !immediate;
    Result result;
    {
        const auto locked = state.mach_port_objects.lock(entry->object);
        if (old != state.mach_dead_name_notifications.end()) {
            result.previous = old->second.notify_object;
            state.mach_dead_name_notifications.erase(old);
            if (!needs_slot)
                locked->requests.release();
        } else if (needs_slot) {
            const auto allocated = locked->requests.allocate();
            if (allocated != xnu::ipc::PortRequestTable::Result::Success)
                return { static_cast<std::uint32_t>(allocated) };
        }
    }
    if (notify != 0U && immediate) {
        enqueue_send_possible_notification_locked(state, notify, name);
    } else if (needs_slot) {
        state.mach_dead_name_notifications.emplace(key,
            KernelSharedState::MachDeadNameNotificationRequest {
                entry->object, notify, sync, send_possible, sync != 0U });
        if (send_possible && sync != 0U) {
            state.mach_send_possible_armed_destinations.insert(entry->object);
            state.notify_send_possible_locked(entry->object);
        }
    }
    return result;
}
} // namespace ilemu::port_mig
