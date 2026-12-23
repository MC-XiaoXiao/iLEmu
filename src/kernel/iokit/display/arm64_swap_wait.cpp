// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_swap_wait.hpp"

#include "../../mach/transport/kernel_reply.hpp"
#include "../connect_method.hpp"
#include "kernel/arm64_display_resources.hpp"
#include "kernel/iokit_abi.hpp"

#include <algorithm>
#include <limits>
#include <new>

namespace ilemu::kernel_iokit::display {
namespace {

    using SwapWait = Arm64DisplayResources::SwapWait;
    using Message = KernelSharedState::MachMessage;
    constexpr auto method_mig =
        static_cast<std::uint32_t>(iokit_abi::Message::ConnectMethod);

    void reply_locked(KernelSharedState& state, Message& request,
        std::uint32_t status)
    {
        const auto payload = ConnectMethodCodec::encode_reply_payload(
            { status, { }, { } }, { .wide = true, .scalar_first = false }, 0);
        static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(
            state, request, method_mig, payload));
    }

    template<class Predicate>
    void finish_matching_locked(KernelSharedState& state, Predicate matches,
        std::optional<std::uint32_t> status)
    {
        if (!state.arm64_display || state.arm64_display->swap_waits().pending.empty())
            return;
        auto& waits = state.arm64_display->swap_waits();
        waits.earliest.reset();
        std::list<SwapWait> ready;
        for (auto it = waits.pending.begin(); it != waits.pending.end();) {
            const auto current = it++;
            if (matches(*current)) {
                ready.splice(ready.end(), waits.pending, current);
            } else if (current->deadline &&
                       (!waits.earliest || *current->deadline < *waits.earliest)) {
                waits.earliest = current->deadline;
            }
        }
        // Remove the waiters before consuming their capabilities. Releasing
        // a right may itself tear down a port and cancel other waits.
        for (const auto& wait : ready) {
            Message request;
            request.reply_object = wait.reply_object;
            request.reply_right = wait.reply_right;
            if (status)
                reply_locked(state, request, *status);
            else
                mach_support::discard_mach_message_rights_locked(state, request);
        }
    }

} // namespace

bool arm64_swap_wait_pending_locked(const KernelSharedState& state,
    Arm64DisplayResources::SwapWaitKind kind, std::uint32_t token)
{
    using Kind = Arm64DisplayResources::SwapWaitKind;
    if (!state.arm64_display ||
        !state.arm64_display->display().powered_on())
        return false;
    if (kind == Kind::Drain)
        return state.arm64_display->has_queued_swap(std::nullopt);
    if (token == 0)
        return false;
    if (state.arm64_display->has_queued_swap(token))
        return true;
    if (kind == Kind::Submission)
        return false;
    if (state.arm64_display->current_swap_token() == token)
        return true;
    return std::ranges::any_of(state.iokit_display_connections,
        [token](const auto& entry) {
            return entry.second.pending_swap_token == token;
        });
}

void defer_arm64_swap_wait_locked(KernelSharedState& state, Message& request,
    std::uint32_t token, Arm64DisplayResources::SwapWaitKind kind,
    std::uint32_t timeout_ms)
{
    if (!request.reply_object || !request.reply_right ||
        !state.mach_port_objects.contains(*request.reply_object) ||
        (*request.reply_right != xnu::ipc::Right::Send &&
            *request.reply_right != xnu::ipc::Right::SendOnce)) {
        mach_support::discard_mach_message_rights_locked(state, request);
        return;
    }

    std::optional<std::uint64_t> deadline;
    if (timeout_ms != 0) {
        constexpr std::uint64_t nanoseconds_per_millisecond = 1'000'000;
        const auto now = state.clock.now();
        const auto duration = timeout_ms * nanoseconds_per_millisecond;
        deadline = now + std::min(duration,
            std::numeric_limits<std::uint64_t>::max() - now);
    }
    auto& waits = state.arm64_display->swap_waits();
    try {
        waits.pending.push_back({ request.destination, token, kind, deadline,
            *request.reply_object, *request.reply_right });
    } catch (const std::bad_alloc&) {
        reply_locked(state, request, iokit_abi::no_memory);
        return;
    }
    if (deadline && (!waits.earliest || *deadline < *waits.earliest))
        waits.earliest = deadline;

    // Move the already captured reply right to the waiter. The request's
    // destination send is released now so no-senders can close the client.
    request.reply_object.reset();
    request.reply_right.reset();
    mach_support::discard_mach_message_rights_locked(state, request);
}

void complete_arm64_swap_waits_locked(KernelSharedState& state)
{
    finish_matching_locked(state, [&](const SwapWait& wait) {
        return !arm64_swap_wait_pending_locked(state, wait.kind, wait.token);
    }, iokit_abi::success);
}

std::uint32_t signal_arm64_swap_locked(KernelSharedState& state,
    std::uint32_t display_service, std::uint32_t token, std::uint32_t layer)
{
    if (!state.arm64_display || display_service == 0 ||
        display_service != state.mobile_framebuffer_service || layer >= 4)
        return iokit_abi::bad_argument;
    if (const auto status = state.arm64_display->signal_queued_swap(token, layer)) {
        complete_arm64_swap_waits_locked(state);
        return *status;
    }
    if (token != 0) {
        for (auto& [connection, swap] : state.iokit_display_connections) {
            if (swap.pending_swap_token == token) {
                swap.signaled_swap_layers |= 1U << layer;
                return iokit_abi::success;
            }
        }
    }
    return iokit_abi::error;
}

void fail_arm64_swap_locked(KernelSharedState& state, std::uint32_t display_service,
    std::uint32_t token, std::uint32_t layer)
{
    if (!state.arm64_display || !display_service || display_service != state.mobile_framebuffer_service ||
        !token || layer >= 4)
        return;
    // Retire only the transaction waiting for this missing layer. Later
    // ready transactions and other clients' swaps must continue normally.
    bool canceled = state.arm64_display->cancel_queued_swap(token, layer);
    for (auto& [_, swap] : state.iokit_display_connections) {
        if (swap.pending_swap_token == token && !(swap.signaled_swap_layers & (1U << layer))) {
            swap.pending_swap_token = 0;
            swap.signaled_swap_layers = 0;
            canceled = true;
            break;
        }
    }
    if (canceled) {
        finish_matching_locked(state, [token](const SwapWait& wait) {
            return wait.kind != Arm64DisplayResources::SwapWaitKind::Drain && wait.token == token;
        }, iokit_abi::ipc_error);
        complete_arm64_swap_waits_locked(state);
    }
}

std::optional<std::uint64_t> next_arm64_swap_wait_deadline_locked(
    const KernelSharedState& state)
{
    return state.arm64_display ? state.arm64_display->swap_waits().earliest
                              : std::nullopt;
}

void deliver_due_arm64_swap_waits_locked(KernelSharedState& state, std::uint64_t now)
{
    const auto earliest = next_arm64_swap_wait_deadline_locked(state);
    if (earliest && *earliest <= now) {
        finish_matching_locked(state, [now](const SwapWait& wait) {
            return wait.deadline && *wait.deadline <= now;
        }, iokit_abi::timeout);
    }
}

void cancel_arm64_swap_waits_locked(KernelSharedState& state, std::uint32_t connection)
{
    finish_matching_locked(state, [connection](const SwapWait& wait) {
        return wait.connection == connection;
    }, iokit_abi::timeout);
}

void discard_arm64_swap_waits_for_reply_locked(KernelSharedState& state, std::uint32_t object)
{
    finish_matching_locked(state, [object](const SwapWait& wait) {
        return wait.reply_object == object;
    }, std::nullopt);
}

bool has_arm64_swap_waits_for_connection_locked(
    const KernelSharedState& state, std::uint32_t connection)
{
    return state.arm64_display && std::ranges::any_of(
        state.arm64_display->swap_waits().pending,
        [connection](const SwapWait& wait) { return wait.connection == connection; });
}

} // namespace ilemu::kernel_iokit::display
