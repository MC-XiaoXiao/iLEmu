// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "calendar_notifications.hpp"

#include "../transport/kernel_reply.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_mach_task_identity.hpp"
#include "mach/mach_host_mig_ids.hpp"
#include "mach/mig_wire_abi.hpp"

namespace ilemu::host_mig {

std::uint32_t CalendarNotifications::register_locked(KernelSharedState& state,
    std::uint32_t process_id, std::uint32_t name, std::uint32_t type)
{
    if (type > calendar_set)
        return darwin::mach::invalid_argument;
    const auto object = mach_support::resolve_receive_object(
        state, process_id, name);
    if (!object)
        return darwin::mach::invalid_capability;
    const auto result = register_object_locked(state, *object, type);
    if (result == darwin::mach::success)
        state.mach_port_objects.make_send_once(*object);
    return result;
}

std::uint32_t CalendarNotifications::register_object_locked(
    KernelSharedState& state, std::uint32_t object, std::uint32_t type)
{
    const auto port = state.mach_port_objects.lookup(object);
    if (!port)
        return darwin::mach::invalid_capability;
    if (type > calendar_set)
        return darwin::mach::invalid_argument;
    if (port->kernel_owned ||
        !state.host_calendar_notifications.emplace(object, type).second)
        return darwin::mach::failure;
    return darwin::mach::success;
}

std::optional<std::uint32_t> CalendarNotifications::dispatch_locked(
    KernelSharedState& state, KernelSharedState::MachMessage& request)
{
    using namespace darwin::mig_wire;
    using mach_support::read_little_word;
    using namespace xnu::mig::mach_host;
    constexpr auto identifier = id(Routine::host_request_notification);
    constexpr auto name = host_request_notification_arguments[2].request_offset;
    constexpr auto flavor = host_request_notification_arguments[1].request_offset;
    const auto reply = [&](std::uint32_t result) {
        const std::array<std::uint32_t, 3> words { 0U, 1U, result };
        return mach_ipc::enqueue_kernel_reply_locked(
            state, request, identifier, words);
    };
    if (request.destination != mach_task_identity::initial_host_self_name)
        return reply(darwin::mach::invalid_argument);
    if (request.bytes.size() != flavor + 4U ||
        (read_little_word(request.bytes, 0U) & message_complex_bit) == 0U ||
        read_little_word(request.bytes, 24U) != 1U ||
        read_little_word(request.bytes, name + 8U) !=
            (disposition_make_send_once << 16U))
        return reply(darwin::mig::bad_arguments);
    if (request.port_transfers.size() != 1U ||
        request.port_transfers.front().right != xnu::ipc::Right::SendOnce)
        return reply(darwin::mach::invalid_capability);
    const auto result = register_object_locked(state,
        request.port_transfers.front().object,
        read_little_word(request.bytes, flavor));
    if (result == darwin::mach::success) {
        // Registration now holds the token made by Mach message copyin.
        request.port_transfers.clear();
    }
    return reply(result);
}

void CalendarNotifications::clock_set_locked(KernelSharedState& state)
{
    for (const auto& [object, type] : state.host_calendar_notifications) {
        if (!state.mach_port_objects.contains(object))
            continue;
        KernelSharedState::MachMessage message;
        message.bytes.resize(darwin::mig_wire::message_header_size);
        mach_support::write_little_word(message.bytes, 0U,
            darwin::mig_wire::message_bits(
                darwin::mig_wire::disposition_move_send_once));
        mach_support::write_little_word(message.bytes, 4U,
            darwin::mig_wire::message_header_size);
        mach_support::write_little_word(message.bytes, 8U, object);
        mach_support::write_little_word(message.bytes, 20U,
            type == calendar_change ? 950U : 951U);
        message.destination = object;
        message.destination_send_once_object = object;
        state.enqueue_mach_message_locked(object, std::move(message));
    }
    state.host_calendar_notifications.clear();
}

void CalendarNotifications::port_destroyed_locked(
    KernelSharedState& state, std::uint32_t object)
{
    if (state.host_calendar_notifications.erase(object) != 0U)
        state.mach_port_objects.release_send_once(object);
}

} // namespace ilemu::host_mig
