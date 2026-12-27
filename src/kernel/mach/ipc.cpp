// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Deliver queued Mach messages and coordinate blocked receivers and
// port-set readiness.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/ipc/mach_msg.c
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/ipc/ipc_mqueue.c

#include "mach/bootstrap_mig_ids.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include "network/darwin_network_abi.hpp"
#include "kernel/darwin_resource_abi.hpp"
#include "network/darwin_route_socket.hpp"
#include "kernel/graphics_services_input.hpp"
#include "kernel/kernel.hpp"
#include "transport/message_importance.hpp"
#include "transport/message_trace.hpp"
#include "kernel/kernel_clock.hpp"
#include "kernel/kernel_iokit.hpp"
#include "kernel/kernel_mach_ipc.hpp"
#include "kernel/kernel_network.hpp"
#include "kernel/mach_clock_abi.hpp"
#include "mach/mach_host_mig_ids.hpp"
#include "mach/mach_port_mig_ids.hpp"
#include "kernel/mach_scheduler_abi.hpp"
#include "kernel/mach_thread_policy_abi.hpp"
#include "mach/mig_wire_abi.hpp"
#include "foundation/performance.hpp"
#include "mach/task_mig_ids.hpp"
#include "mach/thread_act_mig_ids.hpp"
#include "mach/vm_map_mig_ids.hpp"
#include "mach/xnu_mig_adapter.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "support.hpp"
#include "transport/port_copyout.hpp"
#include "transport/memory_copyout.hpp"

namespace ilemu {

using namespace mach_support;

namespace {

    [[nodiscard]] bool task_owns_mach_right_locked(
        const KernelSharedState& state, std::uint32_t task,
        std::uint32_t object, xnu::ipc::Right right)
    {
        return state.mach_namespaces.owns_right(task, object, right);
    }

    [[nodiscard]] bool pending_mach_receive_is_usable_locked(
        const KernelSharedState& state, std::uint32_t task,
        const PendingMachReceive& pending)
    {
        if (!pending.receive_object)
            return false;

        const auto object = *pending.receive_object;
        if (pending.receive_is_port_set) {
            return state.mach_port_sets.contains(object) &&
                   task_owns_mach_right_locked(
                       state, task, object, xnu::ipc::Right::PortSet);
        }

        // A direct receiver remains attached to the cached port object across a
        // rename and later port-set insertion. It must stop only when the
        // receive right is gone or the object is otherwise invalidated.
        return state.mach_port_objects.contains(object) &&
               task_owns_mach_right_locked(
                   state, task, object, xnu::ipc::Right::Receive);
    }

} // namespace

bool CompatibilityKernel::deliver_pending_mach(Cpu& cpu)
{
    std::lock_guard kernel_lock { mutex_ };
    const auto delivered = deliver_pending_mach_if_ready_locked(cpu, true);
    if (delivered)
        note_timer_deadline_transition();
    return delivered;
}

std::optional<std::uint32_t>
CompatibilityKernel::next_display_vsync_process() const
{
    const auto owner = shared_state_->next_display_vsync_owner_pid.load(std::memory_order_acquire);
    return owner ? std::optional { owner } : std::nullopt;
}

void KernelSharedState::publish_display_schedule_locked()
{
    std::uint64_t enabled = 0;
    const IOKitDisplayVSync* pending = nullptr;
    for (const auto& [connection, registration] : iokit_display_vsync) {
        if (!registration.enabled)
            continue;
        enabled |= display_owner_bit(registration.owner_pid);
        if (registration.callback_sequence < registration.sequence &&
            (!pending || registration.notification_queued_at < pending->notification_queued_at))
            pending = &registration;
    }
    auto deadline = UINT64_MAX;
    if (!iokit_display_vsync_deadlines.empty()) {
        const auto& first = *iokit_display_vsync_deadlines.begin();
        deadline = first.first;
        if (!pending) {
            const auto it = iokit_display_vsync.find(first.second);
            if (it != iokit_display_vsync.end())
                pending = &it->second;
        }
    }
    display_vsync_enabled_mask.store(enabled, std::memory_order_release);
    next_display_vsync_owner_pid.store(pending ? pending->owner_pid : 0, std::memory_order_release);
    next_display_vsync_deadline_ns.store(deadline, std::memory_order_release);
    display_vsync_generation.fetch_add(1, std::memory_order_release);
}

std::optional<std::size_t>
CompatibilityKernel::display_vsync_receiver_processor()
{
    std::lock_guard kernel_lock { mutex_ };
    std::lock_guard mach_lock { shared_state_->mach_mutex };
    for (const auto& [connection_object, registration] :
        shared_state_->iokit_display_vsync) {
        static_cast<void>(connection_object);
        if (!registration.enabled || registration.owner_pid != process_.pid)
            continue;
        if (const auto receiver = preferred_pending_mach_receiver_locked(
                registration.notification_port)) {
            return receiver;
        }
    }
    return std::nullopt;
}

std::optional<std::size_t>
CompatibilityKernel::display_vsync_callback_processor()
{
    std::lock_guard kernel_lock { mutex_ };
    std::lock_guard mach_lock { shared_state_->mach_mutex };

    std::optional<std::size_t> fallback;
    for (const auto& [connection_object, registration] :
        shared_state_->iokit_display_vsync) {
        static_cast<void>(connection_object);
        if (!registration.enabled || registration.owner_pid != process_.pid ||
            registration.callback_sequence >= registration.receiver_sequence ||
            !shared_state_->display_callback_current_locked(registration)) {
            continue;
        }
        // Prefer the registration whose receive is currently pending. Multiple
        // display connections can coexist during a foreground handoff; this
        // keeps a stale callback observation from winning over the active one.
        if (preferred_pending_mach_receiver_locked(
                registration.notification_port)) {
            return static_cast<std::size_t>(
                *registration.last_callback_processor);
        }
        if (!fallback) {
            fallback =
                static_cast<std::size_t>(*registration.last_callback_processor);
        }
    }
    return fallback;
}

CompatibilityKernel::DisplayVSyncSchedulingSnapshot
CompatibilityKernel::display_vsync_scheduling_snapshot()
{
    if (!(shared_state_->display_vsync_enabled_mask.load(std::memory_order_acquire) &
            KernelSharedState::display_owner_bit(process_.pid)))
        return {};
    std::lock_guard kernel_lock { mutex_ };
    std::lock_guard mach_lock { shared_state_->mach_mutex };
    DisplayVSyncSchedulingSnapshot snapshot;
    std::optional<std::size_t> blocked_dependency;
    const KernelSharedState::IOKitDisplayVSync* delivered = nullptr;
    const KernelSharedState::IOKitDisplayVSync* unread = nullptr;
    bool preferred_callback = false;
    for (const auto& [connection_object, registration] :
        shared_state_->iokit_display_vsync) {
        if (!registration.enabled || registration.owner_pid != process_.pid)
            continue;
        const auto callback_pending =
            registration.callback_sequence < registration.receiver_sequence;
        snapshot.callback_pending = snapshot.callback_pending || callback_pending;
        const bool current = shared_state_->display_callback_current_locked(registration);
        if (current && registration.swap_sequence < registration.callback_sequence) {
            snapshot.inflight.push_back({ *registration.last_callback_processor,
                registration.callback_sequence, registration.registration_generation,
                connection_object, registration.callback_thread_object,
                registration.callback_image_epoch, registration.callback_started,
                registration.callback_pulse });
        }
        const auto awaiting_callback =
            registration.callback_sequence < registration.sequence;
        const auto pulse = callback_pending ? registration.receiver_pulse
                                            : registration.notification_pulse;
        if (awaiting_callback && (!snapshot.queued_at || pulse.queued < *snapshot.queued_at)) {
            snapshot.queued_at = pulse.queued;
            snapshot.pending_pulse = pulse;
        }
        // Each receiver lookup walks the compound Mach wait queue. Resolve it
        // once for all hints that inspect this registration, retaining their
        // independent first-match and fallback ordering.
        const auto receiver =
            (awaiting_callback && !blocked_dependency) ||
                    (callback_pending &&
                        current && !preferred_callback)
                ? preferred_pending_mach_receiver_locked(
                      registration.notification_port)
                : std::nullopt;
        if (callback_pending && current) {
            if (!snapshot.callback || (receiver && !preferred_callback))
                snapshot.callback = *registration.last_callback_processor;
            if (receiver)
                preferred_callback = true;
        }
        if (!awaiting_callback || blocked_dependency)
            continue;
        if (receiver) {
            blocked_dependency = receiver;
            continue;
        }
        // A copied-out callback can outlive its receiver just as an unread
        // notification can. A recycled slot is not the original dependency.
        if (!registration.last_receiver_processor || !registration.last_receiver_thread_object ||
            shared_state_->display_thread_object_locked(process_.pid, *registration.last_receiver_processor) !=
                registration.last_receiver_thread_object)
            continue;
        if (!delivered && registration.receiver_sequence > registration.callback_sequence)
            delivered = &registration;
        if (!unread && registration.sequence > registration.receiver_sequence) {
            const auto queue =
                shared_state_->mach_queues.find(registration.notification_port);
            if (queue != shared_state_->mach_queues.end() &&
                std::any_of(queue->second.begin(), queue->second.end(),
                    [&](const auto& message) {
                        return message.display_vsync_connection_object ==
                                   connection_object &&
                               message.display_vsync_registration_generation ==
                                   registration.registration_generation &&
                               message.display_vsync_sequence ==
                                   registration.sequence;
                    }))
                unread = &registration;
        }
    }
    if (blocked_dependency) {
        snapshot.dependency = blocked_dependency;
    } else if (delivered) {
        snapshot.dependency = delivered->last_receiver_processor;
        // A receiver awakened by copyout can overtake an earlier queue
        // entry on another connection. Compare only the current messages
        // on the same panel edge. Sequence numbers are per registration.
        if (unread && delivered->sequence == delivered->receiver_sequence &&
            unread->callback_sequence == unread->receiver_sequence &&
            delivered->next_deadline &&
            delivered->next_deadline == unread->next_deadline &&
            unread->notification_queued_at < delivered->notification_queued_at)
            snapshot.preceding_receiver = unread->last_receiver_processor;
    } else if (unread) {
        snapshot.dependency = unread->last_receiver_processor;
    }
    return snapshot;
}

std::optional<std::size_t> CompatibilityKernel::pending_mach_receiver_processor(
    std::uint32_t object)
{
    std::lock_guard kernel_lock { mutex_ };
    std::lock_guard mach_lock { shared_state_->mach_mutex };
    return preferred_pending_mach_receiver_locked(object);
}

std::vector<std::uint32_t> mach_ipc_dependency_providers_locked(
    KernelSharedState& state, std::uint32_t sender)
{
    std::vector<std::uint32_t> result;
    mach_ipc_dependency_providers_locked(state, sender, result);
    return result;
}

void mach_ipc_dependency_providers_locked(KernelSharedState& state,
    std::uint32_t sender, std::vector<std::uint32_t>& dependencies)
{
    dependencies.clear();
    if (!state.queued_mach_dependencies.has_sender(sender))
        return;
    const auto client = state.processes.find(sender);
    if (client == state.processes.end() || client->second.exited) {
        state.queued_mach_dependencies.erase_sender(sender);
        return;
    }
    const auto background = [](const ProcessExecutionPolicy& policy) {
        const auto qos = policy.qos_policy();
        return qos.background || (qos.clamp != XnuQosTier::Unspecified &&
                                    qos.clamp <= XnuQosTier::Background);
    };
    if (client->second.pid_suspended || client->second.signal_stopped ||
        background(*client->second.execution_policy))
        return;

    const auto client_importance = client->second.execution_policy->importance();
    const auto provider = [&](std::uint32_t object,
                              const xnu::ipc::PortObject& initial_port)
        -> std::pair<std::uint32_t, decltype(state.processes)::const_iterator> {
        std::array<std::uint32_t, 32> visited { };
        std::size_t count = 0;
        const xnu::ipc::PortObject* port_ptr = &initial_port;
        std::optional<xnu::ipc::PortObject> hop_port;
        while (object != 0U && count < visited.size()) {
            const auto prefix = std::span { visited }.first(count);
            if (std::find(prefix.begin(), prefix.end(), object) != prefix.end())
                return { 0U, state.processes.end() };
            visited[count++] = object;
            if (!port_ptr) {
                hop_port = state.mach_port_objects.lookup(object);
                if (!hop_port)
                    return { 0U, state.processes.end() };
                port_ptr = &*hop_port;
            }
            if (port_ptr->transit_destination != 0U) {
                object = port_ptr->transit_destination;
                port_ptr = nullptr;
                continue;
            }
            auto receiver = port_ptr->receive_owner;
            if (port_ptr->temporary_owner) {
                const auto binding = state.mach_importance_watch_tasks.find(object);
                if (binding == state.mach_importance_watch_tasks.end())
                    return { 0U, state.processes.end() };
                receiver = binding->second;
            }
            if (receiver == 0U)
                return { 0U, state.processes.end() };
            const auto task = state.processes.find(receiver);
            if (task == state.processes.end() ||
                task->second.execution_policy->importance() !=
                    port_ptr->importance->receiver_task())
                return { 0U, state.processes.end() };
            return { receiver, task };
        }
        return { 0U, state.processes.end() };
    };
    try {
        state.queued_mach_dependencies.visit(sender,
            [&](const auto& entry, const auto& importance) {
                const auto destination = state.mach_port_objects.lookup(entry.destination);
                const auto reply = entry.reply != 0U
                    ? state.mach_port_objects.lookup(entry.reply) : std::nullopt;
                if (entry.sender_task.lock() != client_importance ||
                    !destination || importance.target() != destination->importance ||
                    (entry.reply != 0U &&
                        (!reply || entry.reply_port.lock() != reply->importance)))
                    return false;
                if (!importance.donating() || (reply && reply->receive_owner != sender))
                    return true;
                const auto [target, server] = provider(entry.destination, *destination);
                if (target == 0U || server == state.processes.end() ||
                    server->second.exited || server->second.pid_suspended ||
                    server->second.signal_stopped ||
                    background(*server->second.execution_policy))
                    return true;
                if (std::find(dependencies.begin(), dependencies.end(), target) ==
                    dependencies.end())
                    dependencies.push_back(target);
                return true;
            });
    } catch (const std::bad_alloc&) {
        dependencies.clear();
    }
}

std::vector<std::uint32_t> CompatibilityKernel::queued_mach_dependency_providers()
{
    std::vector<std::uint32_t> result;
    queued_mach_dependency_providers(result);
    return result;
}

void CompatibilityKernel::queued_mach_dependency_providers(
    std::vector<std::uint32_t>& providers)
{
    if (!shared_state_->queued_mach_dependencies.may_have_sender(process_.pid)) {
        providers.clear();
        return;
    }
    std::lock_guard mach_lock { shared_state_->mach_mutex };
    mach_ipc_dependency_providers_locked(*shared_state_, process_.pid, providers);
}

bool CompatibilityKernel::mach_receive_poll_required_locked(
    const PendingMachReceive& pending, std::uint64_t now) const
{
    // Only enqueues visible to this receive (including port-set members),
    // receive-right invalidation and topology changes require another locked
    // query. Unrelated messages leave an empty receive's snapshot valid.
    return !pending.receive_object ||
        pending.observed_queue_generation !=
            shared_state_->mach_receive_generation_snapshot(
                *pending.receive_object) ||
        (pending.deadline && now >= *pending.deadline);
}

bool CompatibilityKernel::deliver_pending_mach_if_ready_locked(
    Cpu& cpu, bool waking_blocked_receiver)
{
    const auto pending = pending_mach_receives_.find(cpu.processor_id());
    if (pending == pending_mach_receives_.end() ||
        !mach_receive_poll_required_locked(
            pending->second, shared_state_->clock.now())) {
        return false;
    }

    // The receive implementation validates the original object and right under
    // this same lock, including MACH_RCV_PORT_CHANGED after right loss. Reuse
    // that completion path instead of walking the namespace twice per poll.
    std::lock_guard mach_lock { shared_state_->mach_mutex };
    return deliver_pending_mach_locked(cpu, waking_blocked_receiver);
}

void CompatibilityKernel::PendingMachReceives::insert_or_assign(
    const PendingMachReceive& receive)
{
    kernel_.note_timer_deadline_transition(false);
    const auto slot = receive.processor;
    const auto object = receive.receive_object.value();
    const auto [it, inserted] = receives_.try_emplace(slot, receive);
    try {
        by_object_.emplace(object, slot);
    } catch (...) {
        if (inserted)
            receives_.erase(it);
        throw;
    }
    if (!inserted) {
        const auto previous = *it->second.receive_object;
        if (previous != object)
            by_object_.erase({ previous, slot });
        it->second = receive;
    }
}

void CompatibilityKernel::PendingMachReceives::erase(Receives::iterator it)
{
    if (it == receives_.end())
        return;
    by_object_.erase({ *it->second.receive_object, it->first });
    receives_.erase(it);
    kernel_.note_timer_deadline_transition(false);
}

std::optional<std::size_t>
CompatibilityKernel::preferred_pending_mach_receiver_locked(
    std::uint32_t queued_port, bool include_completed)
{
    struct Candidate {
        std::uint64_t port_queue_sequence { };
        std::uint64_t receiver_sequence { };
        std::size_t processor { };
    };
    std::optional<Candidate> selected;
    const auto consider = [&](Candidate candidate) {
        if (!selected ||
            candidate.port_queue_sequence < selected->port_queue_sequence ||
            (candidate.port_queue_sequence == selected->port_queue_sequence &&
                candidate.receiver_sequence < selected->receiver_sequence)) {
            selected = candidate;
        }
    };

    // XNU represents a receive port as a compound FIFO wait queue. Direct
    // waiters are queue elements, while each containing port set contributes a
    // persistent link whose own FIFO contains that set's waiters. Posting to
    // the port walks those elements recursively and wakes the first receiver.
    // Reconstruct that choice here so host CPU polling order cannot redirect a
    // shared-port message to a later port set.
    const auto visit = [&](std::uint32_t object, bool is_set, std::uint64_t link_sequence) {
        pending_mach_receives_.visit(object, [&](const PendingMachReceive& pending) {
            if (pending.receive_is_port_set != is_set)
                return;
            if (!include_completed) {
                const auto* ticket = shared_state_->mach_receive_waiters.find(
                    pending.wait_queue_sequence);
                if (ticket && ticket->state != KernelSharedState::MachReceiveWaiters::State::Waiting)
                    return;
            }
            if (pending_mach_receive_is_usable_locked(*shared_state_, process_.pid, pending))
                consider({ is_set ? link_sequence : pending.wait_queue_sequence,
                    pending.wait_queue_sequence, pending.processor });
        });
    };
    visit(queued_port, false, 0);
    if (const auto links = shared_state_->mach_port_set_links_by_member.find(queued_port);
        links != shared_state_->mach_port_set_links_by_member.end()) {
        for (const auto& link : links->second) {
            if (!selected || link.wait_queue_sequence <= selected->port_queue_sequence)
                visit(link.set_object, true, link.wait_queue_sequence);
        }
    }
    if (!selected)
        return std::nullopt;
    return selected->processor;
}

bool CompatibilityKernel::deliver_pending_mach_locked(
    Cpu& cpu, bool waking_blocked_receiver)
{
    const auto pending = pending_mach_receives_.find(cpu.processor_id());
    if (pending == pending_mach_receives_.end())
        return false;
    const auto outcome = receive_mach_message_locked(
        pending->second, true, waking_blocked_receiver);
    if (!outcome)
        return false;
    cpu.registers()[0] = outcome->status;
    const auto sequence = pending->second.wait_queue_sequence;
    if (auto* ticket = shared_state_->mach_receive_waiters.find(sequence);
        ticket && ticket->message) {
        auto discarded = std::move(*ticket->message);
        shared_state_->mach_receive_waiters.retire(sequence);
        if (discarded.destination_send_once_object) {
            shared_state_->mach_port_objects.release_send_once(*discarded.destination_send_once_object);
            discarded.destination_send_once_object.reset();
        }
        discard_mach_message_rights_locked(*shared_state_, discarded);
    } else {
        shared_state_->mach_receive_waiters.retire(sequence);
    }
    pending_mach_receives_.erase(pending);
    process_.waiting_for_events =
        outcome->status == darwin::mach_message::receive_port_changed &&
        !pending_mach_receives_.empty();
    cpu.clear_halt();
    return true;
}

std::optional<CompatibilityKernel::MachReceiveResult>
CompatibilityKernel::receive_mach_message_locked(PendingMachReceive& receive,
    bool queued_receiver, bool waking_blocked_receiver)
{
    MachReceiveResult outcome;
    using ReceiveState = KernelSharedState::MachReceiveWaiters::State;
    auto* delivery = receive.wait_queue_sequence
        ? shared_state_->mach_receive_waiters.find(receive.wait_queue_sequence) : nullptr;
    if (delivery && delivery->state == ReceiveState::Waiting)
        delivery = nullptr;
    if (delivery && delivery->state != ReceiveState::MessageReady) {
        if (delivery->state == ReceiveState::TooLarge) {
            outcome.message_size = delivery->message_size;
            outcome.status = darwin::mach_message::receive_too_large;
            if (receive.receive_size >= darwin::mig_wire::header_remote_port_offset &&
                !memory_.write32(receive.message_address + darwin::mig_wire::header_size_offset,
                    delivery->message_size))
                outcome.status = darwin::mach_message::receive_invalid_data;
        } else {
            outcome.status = delivery->state == ReceiveState::TimedOut
                ? darwin::mach_message::receive_timed_out
                : darwin::mach_message::receive_port_changed;
        }
        return outcome;
    }
    if (!delivery && !pending_mach_receive_is_usable_locked(
            *shared_state_, process_.pid, receive)) {
        outcome.status = darwin::mach_message::receive_port_changed;
        return outcome;
    }
    auto queued_port = delivery ? delivery->destination : *receive.receive_object;
    auto queue = shared_state_->mach_queues.end();
    bool has_visible_message = false;
    std::optional<std::uint32_t> selected_port_set;
    const auto select_queue = [&](std::uint32_t candidate_port) {
        const auto candidate = shared_state_->mach_queues.find(candidate_port);
        if (candidate == shared_state_->mach_queues.end() ||
            candidate->second.empty()) {
            return false;
        }
        has_visible_message = true;
        // A sole direct waiter has already passed the ownership and ticket
        // checks above. Competing waiters still require compound FIFO order.
        if (!pending_mach_receives_.empty() &&
            !(queued_receiver && !receive.receive_is_port_set &&
                candidate_port == receive.receive_object && pending_mach_receives_.size() == 1U)) {
            const auto receiver =
                preferred_pending_mach_receiver_locked(candidate_port, false);
            if (queued_receiver ? (!receiver || *receiver != receive.processor)
                                : receiver.has_value())
                return false;
        }
        queued_port = candidate_port;
        queue = candidate;
        return true;
    };

    if (!delivery && !select_queue(queued_port) && receive.receive_is_port_set) {
        const auto port_set_object = queued_port;
        if (const auto port_set =
                shared_state_->mach_port_set_preposts.find(port_set_object);
            port_set != shared_state_->mach_port_set_preposts.end()) {
            for (const auto member : port_set->second) {
                if (select_queue(member)) {
                    selected_port_set = port_set_object;
                    break;
                }
            }
        }
    }
    if (!delivery && (queue == shared_state_->mach_queues.end() || queue->second.empty())) {
        if (receive.deadline &&
            shared_state_->clock.now() >= *receive.deadline) {
            outcome.status = darwin::mach_message::receive_timed_out;
            return outcome;
        }
        // If another FIFO waiter owns an already-queued message, do not cache
        // the current generation as empty. Once that waiter consumes the front
        // item, this receiver may become eligible for the next item without an
        // enqueue.
        if (!has_visible_message) {
            receive.observed_queue_generation =
                shared_state_->mach_receive_generation_snapshot(
                    *receive.receive_object);
        }
        return std::nullopt;
    }

    if (!delivery && receive.wait_queue_sequence)
        shared_state_->mach_receive_waiters.retire(receive.wait_queue_sequence);
    auto& pending_message = delivery ? *delivery->message : queue->second.front();
    const auto remove_selected = [&] {
        if (delivery)
            delivery->message.reset();
        else {
            shared_state_->mach_queues.at(queued_port).pop_front();
            shared_state_->note_mach_message_dequeued_locked(queued_port);
        }
    };
    if (selected_port_set) {
        // XNU's prepost linkage is a FIFO. Keep the selected member at the
        // tail while the message is being copied out so the next receive on
        // this set starts at the following ready source.
        const auto preposts =
            shared_state_->mach_port_set_preposts.find(*selected_port_set);
        if (preposts != shared_state_->mach_port_set_preposts.end() &&
            preposts->second.size() > 1U) {
            const auto member = std::find(preposts->second.begin(),
                preposts->second.end(), queued_port);
            if (member != preposts->second.end()) {
                const auto selected_member = *member;
                preposts->second.erase(member);
                preposts->second.push_back(selected_member);
                // MACH_RCV_LARGE can leave the selected message queued.
                shared_state_->mach_queue_generation.note_enqueue(*selected_port_set);
            }
        }
    }
    const auto sequence_number = delivery ? delivery->sequence_number :
        shared_state_->mach_port_objects.sequence_number(queued_port)
            .value_or(0);
    const auto context = shared_state_->mach_port_contexts.empty()
        ? shared_state_->mach_port_contexts.end() : shared_state_->mach_port_contexts.find(queued_port);
    // Keep the queued representation intact for LARGE retries, descriptor
    // translation and input observers. Only the copyout scratch is transient.
    std::array<std::byte, 256> local;
    std::span<std::byte> storage = local;
    std::unique_ptr<std::byte[]> large;
    const auto size = mach_ipc::receive_buffer_size(
        pending_message.bytes.size(), receive.options, shared_state_->darwin_version);
    if (size > local.size()) {
        large = std::make_unique_for_overwrite<std::byte[]>(size);
        storage = { large.get(), size };
    }
    auto received = mach_ipc::prepare_received_message(pending_message,
        storage, queued_port, receive.options, sequence_number,
        context != shared_state_->mach_port_contexts.end() ? context->second
                                                           : 0U,
        shared_state_->darwin_version);
    if (!received) {
        if (!delivery)
            static_cast<void>(shared_state_->mach_port_objects.increment_sequence_number(queued_port));

        auto discarded = std::move(pending_message);
        remove_selected();
        if (discarded.destination_send_once_object) {
            shared_state_->mach_port_objects.release_send_once(
                *discarded.destination_send_once_object);
            discarded.destination_send_once_object.reset();
        }
        discard_mach_message_rights_locked(*shared_state_, discarded);
        outcome.status = 0x10004008U; // MACH_RCV_INVALID_DATA
        return outcome;
    }
    outcome.message_size = static_cast<std::uint32_t>(received->message_size);
    outcome.copied_size = static_cast<std::uint32_t>(received->bytes.size());
    if (received->bytes.size() > receive.receive_size) {
        const auto report_only =
            (receive.options &
                darwin::mach_message::option_receive_large) != 0U;
        if (report_only) {
            // MACH_RCV_LARGE leaves the message queued and reports the
            // message-proper size through the fake header's msgh_size field.
            // libdispatch and the old GraphicsServices receiver use that
            // value to grow their buffer before retrying the same message.
            const auto capacity = receive.receive_size;
            if (capacity >=
                    darwin::mig_wire::header_remote_port_offset &&
                !memory_.write32(receive.message_address +
                                     darwin::mig_wire::header_size_offset,
                    static_cast<std::uint32_t>(received->message_size))) {
                outcome.status =
                    darwin::mach_message::receive_invalid_data;
            } else {
                outcome.status = darwin::mach_message::receive_too_large;
            }
        } else {
            // Without MACH_RCV_LARGE XNU consumes and destroys the oversized
            // message, returning only the receive error. Leaving it queued
            // would make a caller retry forever with the same capacity.
            if (!delivery)
                static_cast<void>(shared_state_->mach_port_objects.increment_sequence_number(queued_port));
            auto discarded = std::move(pending_message);
            remove_selected();
            if (discarded.destination_send_once_object) {
                shared_state_->mach_port_objects.release_send_once(
                    *discarded.destination_send_once_object);
                discarded.destination_send_once_object.reset();
            }
            discard_mach_message_rights_locked(*shared_state_, discarded);
            outcome.status = darwin::mach_message::receive_too_large;
        }
        return outcome;
    }

    // XNU assigns the receive sequence when it removes a message, even if
    // subsequent right or user-buffer copyout fails. LARGE probing above
    // does not consume the message and therefore keeps the sequence.
    if (!delivery)
        static_cast<void>(shared_state_->mach_port_objects.increment_sequence_number(queued_port));

    const mach_transport::PortCopyout copyout_received_right {
        *shared_state_, process_.pid };

    const auto discard_queued_message = [&] {
        auto discarded = std::move(pending_message);
        remove_selected();
        if (discarded.destination_send_once_object) {
            shared_state_->mach_port_objects.release_send_once(
                *discarded.destination_send_once_object);
            discarded.destination_send_once_object.reset();
        }
        discard_mach_message_rights_locked(*shared_state_, discarded);
    };
    const auto fail_receive = [&](std::uint32_t error) {
        discard_queued_message();
        outcome.status = error;
        return outcome;
    };

    if (!delivery && !shared_state_->mach_port_objects.contains(queued_port)) {
        // A stale queue entry must not be copied out through a dead
        // destination.
        return fail_receive(0x10004008U); // MACH_RCV_INVALID_DATA
    }

    const auto send_bits = read_little_word(pending_message.bytes, 0);
    const auto sender_reply_name = read_little_word(pending_message.bytes, 12);
    std::optional<std::uint32_t> reply_object;
    std::optional<xnu::ipc::Right> reply_right;
    if (sender_reply_name != xnu::ipc::null_name &&
        sender_reply_name != xnu::ipc::dead_name) {
        reply_object = pending_message.reply_object
                           ? pending_message.reply_object
                           : resolve_message_object(*shared_state_,
                                 pending_message.sender_pid, sender_reply_name);
        reply_right = pending_message.reply_right
                          ? pending_message.reply_right
                          : right_for_disposition((send_bits >> 8U) & 0xffU);
        // Preflight receive rights before destination copyout. This keeps a
        // malformed/dead transfer from partially mutating the receiver's
        // namespace and then failing halfway through delivery.
        if (reply_right &&
            ((!reply_object) || (*reply_right == xnu::ipc::Right::Receive &&
                                    !shared_state_->mach_port_objects.contains(
                                        *reply_object)))) {
            return fail_receive(0x10004008U); // MACH_RCV_INVALID_DATA
        }
    }
    if (pending_message.voucher_object && pending_message.voucher_right &&
        *pending_message.voucher_right == xnu::ipc::Right::Receive &&
        !shared_state_->mach_port_objects.contains(
            *pending_message.voucher_object)) {
        return fail_receive(darwin::mach_message::receive_invalid_data);
    }
    for (const auto& transfer : pending_message.port_transfers) {
        if (transfer.right == xnu::ipc::Right::Receive &&
            !shared_state_->mach_port_objects.contains(transfer.object)) {
            return fail_receive(0x10004008U); // MACH_RCV_INVALID_DATA
        }
    }

    // A committed receive survives destruction or transfer of its port.
    // Destination copyout reports DEAD or NULL; it must never recreate a
    // receive capability in a task that no longer owns the port.
    auto destination_name = shared_state_->mach_namespaces.receive_name_for(process_.pid, queued_port);
    if (delivery && !shared_state_->mach_port_objects.contains(queued_port))
        destination_name = xnu::ipc::dead_name;
    else if (!destination_name && delivery)
        destination_name = xnu::ipc::null_name;
    else if (!destination_name)
        destination_name = shared_state_->mach_namespaces.copyout(process_.pid, queued_port,
            xnu::ipc::type_mask(xnu::ipc::Right::Receive));
    if (!destination_name) {
        outcome.status = 0x10004008U;
        return outcome;
    }
    // Mach copyout exposes the sender's reply capability in msgh_remote_port;
    // the receive name is returned in msgh_local_port.  This is the wire-level
    // swap that lets a MIG server reply using request.msgh_remote_port.
    write_little_word(received->bytes, 12, *destination_name);

    if (sender_reply_name != xnu::ipc::null_name &&
        sender_reply_name != xnu::ipc::dead_name) {
        if (reply_right) {
            if (!reply_object) {
                outcome.status = 0x10004008U;
                return outcome;
            }
            const auto reply_name =
                copyout_received_right(*reply_object, *reply_right);
            if (!reply_name) {
                outcome.status = 0x10004008U;
                return outcome;
            }
            write_little_word(received->bytes, 8, *reply_name);
            if (*reply_right == xnu::ipc::Right::Send) {
                release_inflight_send_right_locked(
                    *shared_state_, *reply_object);
            }
            if (delivery) {
                pending_message.reply_object.reset();
                pending_message.reply_right.reset();
            }
        }
    }
    mach_transport::trace_foreground_message(*shared_state_, output_, pending_message,
        process_.pid, receive.processor, receive.options, "receive");
    mach_transport::ReceiveImportance importance { *shared_state_, process_,
        pending_message, receive.options, received->bytes };
    if (importance.error() != 0U)
        return fail_receive(importance.error());
    mach_transport::trace_foreground_message(*shared_state_, output_, pending_message,
        process_.pid, receive.processor, receive.options, "receive-importance");

    if (pending_message.voucher_object && pending_message.voucher_right) {
        if ((receive.options & darwin::mach_message::option_receive_voucher) != 0U) {
            const auto voucher_name = copyout_received_right(
                *pending_message.voucher_object, *pending_message.voucher_right);
            if (!voucher_name)
                return fail_receive(darwin::mach_message::receive_invalid_data);
            write_little_word(received->bytes,
                darwin::mig_wire::header_voucher_offset, *voucher_name);
        }
        // The receiver either owns the send right now or explicitly declined
        // it. In both cases the message relinquishes its voucher reference.
        release_inflight_send_right_locked(*shared_state_,
            *pending_message.voucher_object);
        pending_message.voucher_object.reset();
        pending_message.voucher_right.reset();
    }

    // Descriptor copyout consumes the semantic rights of a committed receive.
    // Retain bootstrap metadata until the receiver owns those rights and the
    // reply has reached its guest buffer.
    const auto bootstrap_reply_object = pending_message.destination;
    const auto bootstrap_transfers = pending_message.sender_pid == 1U && !pending_message.port_transfers.empty()
        ? pending_message.port_transfers
        : std::vector<KernelSharedState::MachMessage::PortTransfer> { };

    if ((send_bits & 0x80000000U) != 0 && pending_message.bytes.size() >= 28U) {
        const auto descriptor_count =
            read_little_word(pending_message.bytes, 24);
        for (std::uint32_t index = 0; index < descriptor_count; ++index) {
            const auto offset = 28U + static_cast<std::size_t>(index) * 12U;
            if (offset + 12U > pending_message.bytes.size())
                break;
            const auto descriptor_word =
                read_little_word(pending_message.bytes, offset + 8U);
            if ((descriptor_word >> darwin::mig_wire::descriptor_type_shift) !=
                0) {
                continue;
            }
            const auto disposition =
                (descriptor_word >>
                    darwin::mig_wire::descriptor_disposition_shift) &
                0xffU;
            const auto sender_name =
                read_little_word(pending_message.bytes, offset);
            if (sender_name == xnu::ipc::null_name ||
                sender_name == xnu::ipc::dead_name) {
                // ipc_kmsg_copyout always exposes a port descriptor using its
                // receive-side type, including descriptors that carry
                // MACH_PORT_NULL or MACH_PORT_DEAD. Neither sentinel owns a
                // capability. MIG validates the descriptor type before
                // looking at the name, so retaining COPY_SEND/MAKE_SEND here
                // incorrectly rejects a valid null result.
                write_little_word(received->bytes, offset + 8U,
                    darwin::mig_wire::replace_descriptor_disposition(
                        descriptor_word,
                        darwin::mig_wire::received_port_disposition(
                            disposition)));
                continue;
            }
            const auto captured =
                std::find_if(pending_message.port_transfers.begin(),
                    pending_message.port_transfers.end(),
                    [&](const auto& transfer) {
                        return transfer.descriptor_offset == offset &&
                               !transfer.array_index;
                    });
            const auto right = captured != pending_message.port_transfers.end()
                                   ? std::optional { captured->right }
                                   : right_for_disposition(disposition);
            if (!right)
                continue;
            const auto object =
                captured != pending_message.port_transfers.end()
                    ? std::optional { captured->object }
                    : resolve_message_object(*shared_state_,
                          pending_message.sender_pid, sender_name);
            if (!object) {
                outcome.status = 0x10004008U;
                return outcome;
            }
            const auto receiver_name = copyout_received_right(*object, *right);
            if (!receiver_name) {
                outcome.status = 0x10004008U;
                return outcome;
            }
            write_little_word(received->bytes, offset, *receiver_name);
            write_little_word(received->bytes, offset + 8U,
                darwin::mig_wire::replace_descriptor_disposition(
                    descriptor_word,
                    darwin::mig_wire::received_port_disposition(disposition)));
            if (*right == xnu::ipc::Right::Send) {
                release_inflight_send_right_locked(*shared_state_, *object);
            }
            if (*right == xnu::ipc::Right::Receive) {
                // Legacy uncaptured descriptors can revoke the sender's
                // receive right at copyout without another enqueue.
                shared_state_->note_mach_queue_topology_change_locked(*object);
                static_cast<void>(
                    shared_state_->remove_mach_port_set_member_from_all_locked(
                        *object));
                static_cast<void>(
                    shared_state_->mach_port_objects.set_receive_owner(
                        *object, process_.pid));
                if (captured == pending_message.port_transfers.end() &&
                    pending_message.sender_pid != 0) {
                    static_cast<void>(
                        shared_state_->mach_namespaces.remove_type(
                            pending_message.sender_pid, sender_name,
                            xnu::ipc::type_mask(
                                xnu::ipc::Right::Receive)));
                }
            }
            if (delivery && captured != pending_message.port_transfers.end())
                captured->right = xnu::ipc::Right::DeadName;
        }
    }

    for (const auto& array : pending_message.ool_port_arrays) {
        if (array.descriptor_offset + darwin::mig_wire::descriptor_size >
                received->bytes.size() ||
            array.count > maximum_message_io / darwin::mig_wire::word_size) {
            outcome.status = 0x10004008U;
            return outcome;
        }
        const auto byte_size = array.count * darwin::mig_wire::word_size;
        std::vector<std::byte> names(byte_size);
        for (const auto element : array.dead_elements) {
            if (element >= array.count) {
                outcome.status = 0x10004008U;
                return outcome;
            }
            write_little_word(names, element * darwin::mig_wire::word_size,
                xnu::ipc::dead_name);
        }
        for (auto& transfer : pending_message.port_transfers) {
            if (transfer.descriptor_offset != array.descriptor_offset ||
                !transfer.array_index) {
                continue;
            }
            if (*transfer.array_index >= array.count) {
                outcome.status = 0x10004008U;
                return outcome;
            }
            const auto receiver_name =
                copyout_received_right(transfer.object, transfer.right);
            if (!receiver_name) {
                outcome.status = 0x10004008U;
                return outcome;
            }
            write_little_word(names,
                *transfer.array_index * darwin::mig_wire::word_size,
                *receiver_name);
            if (transfer.right == xnu::ipc::Right::Send) {
                release_inflight_send_right_locked(
                    *shared_state_, transfer.object);
            } else if (transfer.right == xnu::ipc::Right::Receive) {
                static_cast<void>(
                    shared_state_->remove_mach_port_set_member_from_all_locked(
                        transfer.object));
                static_cast<void>(
                    shared_state_->mach_port_objects.set_receive_owner(
                        transfer.object, process_.pid));
            }
            if (delivery)
                transfer.right = xnu::ipc::Right::DeadName;
        }
        const auto descriptor_word =
            read_little_word(received->bytes, array.descriptor_offset + 8U);
        const auto disposition =
            (descriptor_word >>
                darwin::mig_wire::descriptor_disposition_shift) &
            0xffU;
        write_little_word(received->bytes, array.descriptor_offset + 8U,
            darwin::mig_wire::replace_descriptor_disposition(descriptor_word,
                darwin::mig_wire::received_port_disposition(disposition)));

        const auto copied = mach_ipc::copyout_memory(memory_, names);
        if (!copied) {
            outcome.status = darwin::mach_message::receive_invalid_data;
            return outcome;
        }
        const auto copied_address = *copied;
        write_little_word(
            received->bytes, array.descriptor_offset, copied_address);
        if (output_.enabled("[mach]")) {
            output_.write(
                "[mach] ool-ports-copy receiver=" + std::to_string(process_.pid) +
                " count=" + std::to_string(array.count) +
                " address=" + std::to_string(copied_address) + "\n");
        }
    }

    for (const auto& payload : pending_message.ool_payloads) {
        if (payload.descriptor_offset + 4U > received->bytes.size()) {
            outcome.status = 0x10004008U; // MACH_RCV_INVALID_DATA
            return outcome;
        }
        const auto copied = mach_ipc::copyout_memory(memory_, payload.bytes);
        if (!copied) {
            outcome.status = darwin::mach_message::receive_invalid_data;
            return outcome;
        }
        const auto copied_address = *copied;
        for (std::size_t byte = 0; byte < 4; ++byte) {
            received->bytes[payload.descriptor_offset + byte] =
                static_cast<std::byte>(copied_address >> (byte * 8U));
        }
        if (output_.enabled("[mach]")) {
            output_.write(
                "[mach] ool-copy receiver=" + std::to_string(process_.pid) +
                " bytes=" + std::to_string(payload.bytes.size()) +
                " address=" + std::to_string(copied_address) + "\n");
        }

    }

    if (!mach_ipc::apply_receive_pointer_fixups(pending_message,
            receive.message_address, received->bytes)) {
        auto discarded = std::move(pending_message);
        remove_selected();
        if (discarded.destination_send_once_object) {
            shared_state_->mach_port_objects.release_send_once(
                *discarded.destination_send_once_object);
            discarded.destination_send_once_object.reset();
        }
        discard_mach_message_rights_locked(*shared_state_, discarded);
        outcome.status = 0x10004008U; // MACH_RCV_INVALID_DATA
        return outcome;
    }

    const auto delivered_sender_pid = pending_message.sender_pid;
    const auto delivered_graphics_event_type =
        graphics_services_input::event_type(pending_message.bytes);
    const auto delivered_input_sequence =
        pending_message.graphics_input_sequence;
    const auto delivered_input_kind = pending_message.graphics_input_kind;
    const bool forwarded_touch = waking_blocked_receiver &&
        delivered_graphics_event_type &&
        graphics_services_input::forwarded_touch_locked(
            *shared_state_, pending_message, queued_port, process_.pid);
    const auto delivered_destination_send_object =
        pending_message.destination_send_object;
    const auto delivered_destination_send_once_object =
        pending_message.destination_send_once_object;
    const auto delivered_vsync_connection =
        pending_message.display_vsync_connection_object;
    const auto delivered_vsync_generation =
        pending_message.display_vsync_registration_generation;
    const auto delivered_vsync_sequence =
        pending_message.display_vsync_sequence;
    if (pending_message.host_enqueue_nanoseconds != 0U &&
        performance_counters().cpu_source_diagnostics_configured()) {
        const auto dispatch_nanoseconds = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
        const auto elapsed =
            dispatch_nanoseconds >= pending_message.host_enqueue_nanoseconds
                ? dispatch_nanoseconds -
                      pending_message.host_enqueue_nanoseconds
                : 0U;
        performance_counters().record_latency(
            PerfLatencyKind::MachMessageSendToReceive, elapsed);
    }
    remove_selected();
    if (delivered_destination_send_once_object)
        shared_state_->mach_port_objects.release_send_once(
            *delivered_destination_send_once_object);
    if (delivered_destination_send_object) {
        release_inflight_send_right_locked(
            *shared_state_, *delivered_destination_send_object);
    }
    if (output_.enabled("[mach]")) {
        output_.write(
            "[mach] deliver sender=" + std::to_string(delivered_sender_pid) +
            " receiver=" + std::to_string(process_.pid) +
            " port=" + std::to_string(queued_port) +
            " id=" + std::to_string(received->message_id) +
            mig_message_label(shared_state_->mig_reference, received->message_id) +
            " header=" + std::to_string(received->caller_header_size) +
            " bytes=" + std::to_string(received->message_size) +
            " trailer=" + std::to_string(received->trailer_size) + "\n");
    }
    const auto copied =
        memory_.accessible(receive.message_address, received->bytes.size(),
            MemoryPermission::Write) &&
        memory_.copy_in(receive.message_address, received->bytes);
    if (copied) {
        importance.commit();
        // Publish bootstrap services after successful copyout. In particular,
        // pending input must use the process that now owns the receive right.
        if (delivered_sender_pid == 1U) {
            const auto service_resolution =
                graphics_services_input::record_bootstrap_reply_locked(
                    *shared_state_, bootstrap_reply_object,
                    bootstrap_transfers, process_.pid,
                    scene_coordinator_.get());
            if (service_resolution.object != 0 &&
                (service_resolution.application_event_port ||
                    service_resolution.service_name ==
                        graphics_services_input::system_event_service)) {
                output_.write(
                    "[input] resolved service=" + service_resolution.service_name +
                    " object=" + std::to_string(service_resolution.object) +
                    " flushed=" +
                    std::to_string(service_resolution.flushed_events) +
                    (service_resolution.application_event_port
                            ? " application-event-port"
                            : "") +
                    "\n");
            }
        }

        if (delivered_vsync_connection) {
            shared_state_->observe_display_vsync_receive_locked(process_.pid,
                *delivered_vsync_connection, delivered_vsync_generation,
                delivered_vsync_sequence,
                static_cast<std::uint32_t>(receive.processor));
            performance_counters().record_vsync_receiver(process_.pid,
                static_cast<std::uint32_t>(receive.processor),
                delivered_vsync_sequence);
        }
        if (delivered_input_sequence != 0U &&
            delivered_input_kind !=
                KernelSharedState::MachMessage::GraphicsInputKind::None) {
            const auto entered_at = std::chrono::steady_clock::now();
            performance_counters().record_diagnostic_input_guest(
                delivered_input_sequence, process_.pid,
                static_cast<std::uint32_t>(receive.processor), entered_at);
            if (waking_blocked_receiver) {
                last_delivered_graphics_inputs_[receive.processor] =
                    GraphicsInputWake { delivered_input_sequence };
            } else {
                // The receive found a message while this thread was already
                // executing. It has no later Waiting -> Runnable transition;
                // attributing a future host-side delivery to this sequence
                // creates a false input stall.
                performance_counters().record_diagnostic_input_runnable(
                    delivered_input_sequence, process_.pid,
                    static_cast<std::uint32_t>(receive.processor), entered_at);
                performance_counters().record_diagnostic_input_execute(
                    process_.pid,
                    static_cast<std::uint32_t>(receive.processor), entered_at);
            }
        }
        if (forwarded_touch)
            last_delivered_graphics_inputs_[receive.processor] = GraphicsInputWake {};
        if (delivered_graphics_event_type) {
            const auto pending_before = shared_state_->pending_application_launch_touch_sequence;
            const auto foreground_before = shared_state_->foreground_application_attempt_process_id;
            if (delivered_input_sequence == 0U) {
                graphics_services_input::record_system_event_delivery_locked(
                    *shared_state_, queued_port, *delivered_graphics_event_type,
                    scene_coordinator_.get());
            }
            // Bootstrap service ports remain owned by launchd while a cold app
            // is starting. Observe lifecycle delivery only after the receive
            // right has reached its real process, so the route is bound to the
            // receiver that actually consumed the firmware event rather than
            // its temporary launchd owner.
            graphics_services_input::record_application_event_delivery_locked(
                *shared_state_, delivered_sender_pid, queued_port,
                *delivered_graphics_event_type, scene_coordinator_.get());
            if (performance_counters().cpu_source_diagnostics_enabled() &&
                (pending_before != shared_state_->pending_application_launch_touch_sequence ||
                    foreground_before != shared_state_->foreground_application_attempt_process_id)) {
                output_.line("[perf] launch-intent action=native-gs sender=" +
                    std::to_string(delivered_sender_pid) + " receiver=" + std::to_string(process_.pid) +
                    " event=" + std::to_string(*delivered_graphics_event_type) +
                    " physical-sequence=" + std::to_string(delivered_input_sequence) +
                    " pending=" + std::to_string(pending_before.value_or(0U)) + "/" +
                    std::to_string(shared_state_->pending_application_launch_touch_sequence.value_or(0U)) +
                    " foreground=" + std::to_string(foreground_before.value_or(0U)) + "/" +
                    std::to_string(shared_state_->foreground_application_attempt_process_id.value_or(0U)));
            }
        }
    }
    outcome.status = copied ? 0U : 0x10004008U; // MACH_RCV_INVALID_DATA
    return outcome;
}

} // namespace ilemu
