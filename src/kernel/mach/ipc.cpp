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

    [[nodiscard]] bool pending_mach_receive_is_usable_locked(
        const KernelSharedState& state, std::uint32_t task,
        const PendingMachReceive& pending)
    {
        if (!pending.receive_object)
            return false;

        const auto object = *pending.receive_object;
        if (pending.receive_is_port_set) {
            return state.mach_port_sets.contains(object) &&
                   state.mach_namespaces.ipc_task(task).owns_right(
                       object, xnu::ipc::Right::PortSet);
        }

        // A direct receiver remains attached to the cached port object across a
        // rename and later port-set insertion. It must stop only when the
        // receive right is gone or the object is otherwise invalidated.
        return state.mach_port_objects.contains(object) &&
               state.mach_namespaces.ipc_task(task).owns_right(
                   object, xnu::ipc::Right::Receive);
    }

    // Preserve FIFO order. A bit miss is exact, and a collision must
    // compare full PIDs. Repeated requests usually share the last server.
    class ProviderList {
    public:
        explicit ProviderList(std::vector<std::uint32_t>& pids) : pids_(pids)
        {
            for (const auto pid : pids)
                seen_ |= bit(pid);
        }
        bool contains(std::uint32_t pid) const
        {
            return (seen_ & bit(pid)) && (pids_.back() == pid ||
                std::find(pids_.begin(), pids_.end() - 1, pid) != pids_.end() - 1);
        }
        void push_back(std::uint32_t pid)
        {
            pids_.push_back(pid);
            seen_ |= bit(pid);
        }
        std::size_t size() const { return pids_.size(); }
    private:
        static std::uint64_t bit(std::uint32_t pid) { return std::uint64_t { 1 } << (pid & 63U); }
        std::vector<std::uint32_t>& pids_;
        std::uint64_t seen_ {};
    };

    void append_reply_recipients_locked(KernelSharedState& state, std::uint32_t sender,
        ProviderList& out)
    {
        auto& hints = state.queued_mach_dependencies.reply_recipients;
        const auto initial = hints.occupied.load(std::memory_order_relaxed);
        auto occupied = initial;
        std::optional<std::uint64_t> guest_now;
        // A run of UI requests often shares one client. These borrows
        // never survive the IPC lock or a mutation of the process table.
        auto client = state.processes.end();
        auto server = state.processes.end();
        xnu::ipc::MachNamespaceTable::TaskLookup names;
        using xnu::ipc::Right;
        for (auto bits = occupied; bits; bits &= bits - 1U) {
            const auto slot = static_cast<std::size_t>(std::countr_zero(bits));
            auto& hint = hints.entries[slot];
            if (sender && hint.client != sender)
                continue;
            const auto* port = state.mach_port_objects.find(hint.object);
            const auto stale = [&] {
                if (!hint.server || hint.server == hint.client || !port || !port->send_once_rights ||
                    port->receive_owner != hint.client ||
                    !KernelSharedState::MachDependencies::same_owner(hint.identity, port->importance))
                    return true;
                if (server == state.processes.end() || server->first != hint.server)
                    server = state.processes.find_ipc(hint.server);
                if (client == state.processes.end() || client->first != hint.client) {
                    client = state.processes.find_ipc(hint.client);
                    names = state.mach_namespaces.ipc_task(hint.client);
                }
                return server == state.processes.end() || client == state.processes.end() ||
                    server->second.exited || client->second.exited;
            };
            if (stale()) {
                hint = {};
                occupied &= ~(std::uint64_t { 1 } << slot);
                continue;
            }
            // Keep pruning stale hints above even for an already selected
            // server. A second live dependency cannot change its position.
            if (server->second.pid_suspended || server->second.signal_stopped ||
                client->second.pid_suspended || client->second.signal_stopped ||
                out.contains(hint.server))
                continue;
            if (!names.owns_right(hint.object, Right::Receive) ||
                !state.mach_namespaces.ipc_task(hint.server).owns_right(hint.object, Right::SendOnce))
                continue;
            const auto waiting = [&](std::uint32_t object, bool set) {
                const auto* first = state.mach_receive_waiters.first(object);
                if (!first || (set && !names.owns_right(object, Right::PortSet)))
                    return false;
                const auto live = [&](const auto& receive) {
                    if (receive.receive_is_port_set != set)
                        return false;
                    if (!receive.deadline)
                        return true;
                    if (!guest_now)
                        guest_now = state.clock.now();
                    return *guest_now < *receive.deadline;
                };
                if (first->task == hint.client && live(first->receive))
                    return true;
                // An expired FIFO head may still await its owner poll. The
                // broader index also contains completed tickets until copyout.
                bool found = false;
                state.mach_receive_waiters.visit(object, hint.client, [&](const auto& receive) {
                    if (found || !live(receive))
                        return;
                    const auto* ticket = state.mach_receive_waiters.find(receive.wait_queue_sequence);
                    found = ticket && ticket->state == KernelSharedState::MachReceiveWaiters::State::Waiting;
                });
                return found;
            };
            bool blocked = waiting(hint.object, false);
            if (!blocked) {
                const auto links = state.mach_port_set_links_by_member.find(hint.object);
                if (links != state.mach_port_set_links_by_member.end()) {
                    for (const auto& link : links->second) {
                        if (waiting(link.set_object, true)) {
                            blocked = true;
                            break;
                        }
                    }
                }
            }
            if (blocked)
                out.push_back(hint.server);
        }
        if (occupied != initial)
            hints.occupied.store(occupied, std::memory_order_release);
    }

    void append_wait_providers_locked(KernelSharedState& state, std::uint32_t sender,
        bool suspended, ProviderList& out, KernelSharedState::MachWaitProviderCache& cache)
    {
        using Right = xnu::ipc::Right;
        using State = KernelSharedState::MachReceiveWaiters::State;
        // Direct waits are bounded by the guest thread limit. Share the set
        // traversal budget across this task, including overlapping sets.
        std::size_t members_left = 256;
        bool truncated = false;
        std::optional<std::uint64_t> now;
        const auto names = state.mach_namespaces.ipc_task(sender);
        auto& changes = state.mach_wait_changes;
        const auto task_generation = changes.task(sender);
        using WaitObject = KernelSharedState::MachWaitProviderCache::Object;
        const auto inspect = [&](std::uint32_t object, WaitObject* cached) {
            const auto* port = state.mach_port_objects.find(object);
            if (!port || !port->send_once_rights || port->receive_owner != sender)
                return;
            // A hit already validated the receiving space's generation.
            // Never admit a token-bearing object before checking its right.
            if (!cached) {
                if (!names.owns_right(object, Right::Receive))
                    return;
                cached = &cache.objects.emplace_back(object);
            }
            const auto consider = [&](std::uint32_t pid) {
                if (!pid || pid == sender)
                    return;
                if (out.size() >= 64U) {
                    truncated = true;
                    return;
                }
                if (out.contains(pid))
                    return;
                const auto server = state.processes.find_ipc(pid);
                if (server != state.processes.end() && !server->second.exited &&
                    !server->second.pid_suspended && !server->second.signal_stopped)
                    out.push_back(pid);
            };
            // Replay only the ordered PID list. The namespace revision
            // covers the complete reverse index, including ordinary Send
            // aliases which can exhaust the 32-space search budget. Read
            // live port ownership and process state even on a revision hit.
            const auto revision = state.mach_namespaces.rights_revision(object);
            if (!revision) {
                cached->holders.clear();
                cached->revision = 0;
                cached->truncated = false;
                return;
            }
            if (cached->revision != revision) {
                cached->revision = 0;
                cached->holders.clear();
                cached->truncated = !state.mach_namespaces.visit_send_once_holders(object, 32,
                    [&](std::uint32_t pid) { cached->holders.push_back(pid); });
                cached->revision = revision;
            }
            for (const auto pid : cached->holders)
                consider(pid);
            truncated |= cached->truncated;
        };
        // Cache the bounded search, never a grant. A MOVE or copyout can
        // change the reverse index without changing ip_sorights. Revisit
        // only token-bearing objects, in the original FIFO/member order.
        const bool current = cache.valid && cache.sender == sender && cache.task_generation == task_generation &&
            cache.membership == changes.membership && cache.names == names.generation();
        if (current && cache.earliest_wait_deadline)
            now = state.clock.now();
        if (current && (!now || *now < *cache.earliest_wait_deadline)) {
            if (!suspended) {
                for (auto& object : cache.objects)
                    inspect(object.id, &object);
                if (cache.truncated || truncated)
                    append_reply_recipients_locked(state, sender, out);
            }
            return;
        }
        cache.valid = false;
        cache.objects.clear();
        cache.earliest_wait_deadline.reset();
        cache.truncated = false;
        state.queued_mach_dependencies.visit_waits(sender, [&](std::uint64_t sequence) {
            const auto* ticket = state.mach_receive_waiters.find(sequence);
            if (!ticket || ticket->task != sender || ticket->state != State::Waiting)
                return false;
            const auto& wait = ticket->receive;
            if (wait.deadline) {
                if (!now)
                    now = state.clock.now();
                if (*now >= *wait.deadline)
                    return false;
                if (!cache.earliest_wait_deadline || *wait.deadline < *cache.earliest_wait_deadline)
                    cache.earliest_wait_deadline = wait.deadline;
            }
            if (!wait.receive_object)
                return false;
            if (suspended)
                return true;
            const auto object = *wait.receive_object;
            if (!wait.receive_is_port_set) {
                inspect(object, nullptr);
            } else if (const auto set = state.mach_port_sets.find(object);
                       set != state.mach_port_sets.end() && names.owns_right(object, Right::PortSet)) {
                const auto& members = set->second;
                const auto count = std::min(members.size(), members_left);
                for (const auto member : std::span { members }.first(count))
                    inspect(member, nullptr);
                members_left -= count;
                cache.truncated |= count < members.size();
            }
            return true;
        });
        cache.sender = sender;
        cache.task_generation = task_generation;
        cache.membership = changes.membership;
        cache.names = names.generation();
        cache.valid = !suspended;
        if (cache.truncated || truncated)
            append_reply_recipients_locked(state, sender, out);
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
    std::uint64_t owners = 0, ports = 0;
    const IOKitDisplayVSync* pending = nullptr;
    for (const auto& [connection, registration] : iokit_display_vsync) {
        if (!registration.enabled)
            continue;
        if (registration.callback_sequence < registration.sequence ||
            registration.callback_sequence < registration.receiver_sequence ||
            registration.swap_sequence < registration.callback_sequence)
            owners |= display_owner_bit(registration.owner_pid);
        if (registration.callback_sequence < registration.sequence ||
            registration.callback_sequence < registration.receiver_sequence)
            ports |= MachWaitChanges::port_bit(registration.notification_port);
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
    mach_wait_changes.display_owners = owners;
    mach_wait_changes.display_ports = ports;
    display_vsync_pending_mask.store(owners, std::memory_order_release);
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
    DisplayVSyncSchedulingSnapshot snapshot;
    if (!(shared_state_->display_vsync_pending_mask.load(std::memory_order_acquire) &
            KernelSharedState::display_owner_bit(process_.pid)))
        return snapshot;
    std::lock_guard kernel_lock { mutex_ };
    auto& state = *shared_state_;
    const auto key = [&] {
        // Monotone stamps: equality means none of the inputs changed
        // between the locked observation and the first load of this hit.
        // The local list is invalidated directly under mutex_. Ticket,
        // member and queue transitions publish display_ipc under mach_mutex.
        return DisplaySnapshotCache::Key {
            process_.pid, state.display_vsync_generation.load(std::memory_order_acquire),
            state.task_thread_port_objects.thread_objects_generation.load(std::memory_order_acquire),
            state.io_generations->process.load(std::memory_order_acquire),
            state.mach_wait_changes.display_ipc.load(std::memory_order_acquire),
            pending_mach_receives_.empty() ? 0 : state.mach_namespaces.published_generation(process_.pid)
        };
    };
    if (display_snapshot_cache_ && display_snapshot_cache_->key == key())
        return display_snapshot_cache_->snapshot;
    std::lock_guard mach_lock { state.mach_mutex };
    const auto observed = key();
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
        const bool current = (callback_pending || registration.swap_sequence < registration.callback_sequence) &&
            shared_state_->display_callback_current_locked(registration);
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
            delivered->receiver_pulse.edge &&
            delivered->receiver_pulse.edge == unread->notification_pulse.edge &&
            unread->notification_pulse.queued < delivered->receiver_pulse.queued)
            snapshot.preceding_receiver = unread->last_receiver_processor;
    } else if (unread) {
        snapshot.dependency = unread->last_receiver_processor;
    }
    display_snapshot_cache_.emplace(observed, snapshot);
    return snapshot;
}

std::optional<std::size_t> CompatibilityKernel::pending_mach_receiver_processor(
    std::uint32_t object)
{
    std::lock_guard mach_lock { shared_state_->mach_mutex };
    return shared_state_->preferred_pending_mach_receiver_locked(process_.pid, object);
}

void CompatibilityKernel::collect_foreground_ipc_boosts(
    std::chrono::steady_clock::time_point now, std::vector<std::uint32_t>& out) const
{
    auto& state = *shared_state_;
    state.collect_foreground_ipc_boosts(now, out);
    auto& hints = shared_state_->queued_mach_dependencies.reply_recipients;
    if (!hints.occupied.load(std::memory_order_acquire))
        return;
    // The global FIFO index covers every CPU, including XPC workers when
    // the main thread is parked on a semaphore. Never take another task's
    // lock, or treat an in-flight token as an installed send-once right.
    const std::lock_guard lock { state.mach_mutex };
    ProviderList providers { out };
    append_reply_recipients_locked(state, 0U, providers);
}

std::vector<std::uint32_t> mach_ipc_dependency_providers_locked(
    KernelSharedState& state, std::uint32_t sender)
{
    std::vector<std::uint32_t> result;
    mach_ipc_dependency_providers_locked(state, sender, result);
    return result;
}

static void resolve_mach_dependency_providers_locked(KernelSharedState& state,
    std::uint32_t sender, std::vector<std::uint32_t>& dependencies,
    KernelSharedState::MachWaitProviderCache& cache)
{
    dependencies.clear();
    auto& queued = state.queued_mach_dependencies;
    const bool receives_only = cache.receives_only && cache.valid && cache.sender == sender &&
        cache.task_generation == state.mach_wait_changes.task(sender) && cache.outgoing == queued.outgoing(sender);
    cache.receives_only = false;
    if (!receives_only && !queued.has_sender(sender))
        return;
    const auto client = state.processes.find_ipc(sender);
    if (client == state.processes.end() || client->second.exited) {
        state.queued_mach_dependencies.erase_sender(sender);
        return;
    }
    const auto background = [](const ProcessExecutionPolicy& policy) {
        const auto qos = policy.qos_policy();
        return qos.background || (qos.clamp != XnuQosTier::Unspecified &&
                                    qos.clamp <= XnuQosTier::Background);
    };
    const bool suspended = client->second.pid_suspended || client->second.signal_stopped;
    ProviderList providers { dependencies };

    // Resolve ownership on every probe. A receive right may have moved or
    // entered transit since the send blocked. Only queued donations filter
    // background servers. A blocked sender may need one to drain its queue.
    const auto append_provider = [&](std::uint32_t object,
                                     const xnu::ipc::PortObject* port, bool queued_donation) {
        std::array<std::uint32_t, 32> visited;
        std::size_t count = 0;
        while (port && object != 0U && count < visited.size()) {
            if (port->transit_destination != 0U) {
                const auto prefix = std::span { visited }.first(count);
                if (std::find(prefix.begin(), prefix.end(), object) != prefix.end())
                    return;
                visited[count++] = object;
                object = port->transit_destination;
                port = state.mach_port_objects.find(object);
                continue;
            }
            auto receiver = port->receive_owner;
            if (port->temporary_owner) {
                const auto binding = state.mach_importance_watch_tasks.find(object);
                if (binding == state.mach_importance_watch_tasks.end())
                    return;
                receiver = binding->second;
            }
            if (!receiver || receiver == sender || providers.contains(receiver))
                return;
            const auto task = state.processes.find_ipc(receiver);
            if (task == state.processes.end() || task->second.exited ||
                task->second.pid_suspended || task->second.signal_stopped)
                return;
            if (queued_donation && (background(*task->second.execution_policy) ||
                    !port->importance->receives_for(task->second.execution_policy->importance().get())))
                return;
            providers.push_back(receiver);
            return;
        }
    };
    try {
        // A full queue precedes any queued donation or installed reply
        // right. Give its live waiters first use of the bounded wait search.
        bool send_wait = false;
        if (!receives_only) {
            queued.visit_send_waits(sender, state.clock, [&](std::uint32_t object) {
                send_wait = true;
                if (!suspended && providers.size() < 64U)
                    append_provider(object, state.mach_port_objects.find(object), false);
            });
        }
        // Even a cached holder can forward its token without changing the
        // client's space. Revalidate the live right and runnable state.
        append_wait_providers_locked(state, sender, suspended, providers, cache);
        if (receives_only || !queued.has_messages(sender)) {
            cache.receives_only = !send_wait && cache.valid;
            cache.outgoing = queued.outgoing(sender);
            return;
        }
        if (suspended || background(*client->second.execution_policy)) {
            // Prune expired assertions but retain live ones for a later QoS change.
            state.queued_mach_dependencies.visit(sender, [](const auto&, const auto&) { return true; });
            return;
        }

        const auto& client_importance = client->second.execution_policy->importance();
        state.queued_mach_dependencies.visit(sender,
            [&](const auto& entry, const auto& importance) {
                const auto* destination = state.mach_port_objects.find(entry.destination);
                const auto* reply = entry.reply != 0U
                    ? state.mach_port_objects.find(entry.reply) : nullptr;
                if (!KernelSharedState::MachDependencies::same_owner(entry.sender_task, client_importance) ||
                    !destination || !importance.targets(destination->importance.get()) ||
                    (entry.reply != 0U &&
                        (!reply || !KernelSharedState::MachDependencies::same_owner(entry.reply_port, reply->importance))))
                    return false;
                if (!importance.donating() || (reply && reply->receive_owner != sender))
                    return true;
                append_provider(entry.destination, destination, true);
                return true;
            });
    } catch (const std::bad_alloc&) {
        dependencies.clear();
    }
}

void mach_ipc_dependency_providers_locked(KernelSharedState& state,
    std::uint32_t sender, std::vector<std::uint32_t>& dependencies)
{
    KernelSharedState::MachWaitProviderCache cache;
    resolve_mach_dependency_providers_locked(state, sender, dependencies, cache);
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
    // A recipient hint can only extend a live receive's bounded search.
    // Its ticket publishes this same flag even when the send had no donation.
    if (!mach_dependencies_pending_.load(std::memory_order_acquire)) {
        providers.clear();
        return;
    }
    std::lock_guard mach_lock { shared_state_->mach_mutex };
    resolve_mach_dependency_providers_locked(*shared_state_, process_.pid, providers, mach_wait_providers_);
    // Every emitted provider still has a retained wait or message under
    // this lock. Only an empty resolution could have pruned the last one.
    if (providers.empty() && !shared_state_->queued_mach_dependencies.has_sender(process_.pid)) {
        mach_wait_providers_.receives_only = false;
        mach_dependencies_pending_.store(false, std::memory_order_release);
    }
}

bool CompatibilityKernel::mach_receive_poll_required_locked(
    const PendingMachReceive& pending, std::uint64_t now) const
{
    // Only enqueues visible to this receive (including port-set members),
    // receive-right invalidation and topology changes require another locked
    // query. Unrelated messages leave an empty receive's snapshot valid.
    const auto& queues = shared_state_->mach_queue_generation;
    return !pending.receive_object ||
        !queues.bucket_current(pending.queue_bucket, queues.topology_snapshot(),
            pending.observed_queue_generation) ||
        (pending.deadline && now >= *pending.deadline);
}

bool CompatibilityKernel::deliver_pending_mach_if_ready_locked(
    Cpu& cpu, bool waking_blocked_receiver)
{
    const auto* pending = pending_mach_receives_.lookup(cpu.processor_id());
    if (!pending || !mach_receive_poll_required_locked(
            *pending, pending->deadline ? shared_state_->clock.now() : 0)) {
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
    kernel_.display_snapshot_cache_.reset();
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
        if (it->second.deadline && it->second.deadline == earliest_)
            rescan_deadlines_ = true;
        it->second = receive;
    }
    it->second.queue_bucket = static_cast<std::uint16_t>(xnu::ipc::ReceiveQueueGeneration::bucket(object));
    if (receive.deadline && (!earliest_ || *receive.deadline < *earliest_))
        earliest_ = receive.deadline;
    if (slot < slots_.size())
        slots_[slot] = it;
}

void CompatibilityKernel::PendingMachReceives::erase(Receives::iterator it)
{
    if (it == receives_.end())
        return;
    if (it->first < slots_.size())
        slots_[it->first] = receives_.end();
    if (it->second.deadline && it->second.deadline == earliest_)
        rescan_deadlines_ = true;
    by_object_.erase({ *it->second.receive_object, it->first });
    receives_.erase(it);
    kernel_.display_snapshot_cache_.reset();
    kernel_.note_timer_deadline_transition(false);
}

std::optional<std::uint64_t> CompatibilityKernel::PendingMachReceives::next_deadline() const
{
    if (rescan_deadlines_) {
        earliest_.reset();
        for (const auto& [slot, receive] : receives_)
            if (receive.deadline && (!earliest_ || *receive.deadline < *earliest_))
                earliest_ = receive.deadline;
        rescan_deadlines_ = false;
    }
    return earliest_;
}

std::optional<std::size_t>
CompatibilityKernel::preferred_pending_mach_receiver_locked(
    std::uint32_t queued_port, bool include_completed)
{
    if (pending_mach_receives_.empty())
        return std::nullopt;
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
        // Every matching ticket in this FIFO uses the same task right.
        // Keep completion and ordering decisions per ticket.
        std::optional<bool> usable;
        pending_mach_receives_.visit(object, [&](const PendingMachReceive& pending) {
            if (pending.receive_is_port_set != is_set)
                return;
            if (!include_completed) {
                const auto* ticket = shared_state_->mach_receive_waiters.find(
                    pending.wait_queue_sequence);
                if (ticket && ticket->state != KernelSharedState::MachReceiveWaiters::State::Waiting)
                    return;
            }
            if (!usable)
                usable = pending_mach_receive_is_usable_locked(*shared_state_, process_.pid, pending);
            if (*usable)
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
    shared_state_->mach_receive_waiters.retire(pending->second.wait_queue_sequence,
        [this](auto& discarded) {
            if (discarded.destination_send_once_object) {
                shared_state_->mach_port_objects.release_send_once(*discarded.destination_send_once_object);
                discarded.destination_send_once_object.reset();
            }
            discard_mach_message_rights_locked(*shared_state_, discarded);
        });
    pending_mach_receives_.erase(pending);
    if (pending_mach_receives_.empty() && pending_mach_sends_.empty() &&
        !shared_state_->queued_mach_dependencies.has_messages(process_.pid)) {
        shared_state_->queued_mach_dependencies.erase_sender(process_.pid);
        mach_dependencies_pending_.store(false, std::memory_order_release);
    }
    process_.waiting_for_events =
        outcome->status == darwin::mach_message::receive_port_changed &&
        !pending_mach_receives_.empty();
    cpu.clear_halt();
    return true;
}

std::optional<CompatibilityKernel::MachReceiveResult>
CompatibilityKernel::receive_mach_message_locked(PendingMachReceive& receive,
    bool queued_receiver, bool waking_blocked_receiver,
    std::list<KernelSharedState::MachMessage>* selected_queue, std::uint32_t selected_member)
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
    // An immediate receive just resolved its right under this same lock.
    // Only a parked receiver can have lost its right in the meantime.
    if (queued_receiver && !delivery && !pending_mach_receive_is_usable_locked(
            *shared_state_, process_.pid, receive)) {
        outcome.status = darwin::mach_message::receive_port_changed;
        return outcome;
    }
    auto queued_port = delivery ? delivery->destination :
        selected_member ? selected_member : *receive.receive_object;
    // An immediate trap can preflight and rotate a set member under
    // this same lock. Never resolve its FIFO a second time.
    auto* queue = selected_queue;
    bool has_visible_message = false;
    const auto select_queue = [&](std::uint32_t candidate_port) {
        const auto candidate = shared_state_->mach_queues.find(candidate_port);
        if (candidate == shared_state_->mach_queues.end() ||
            candidate->second.empty()) {
            return false;
        }
        has_visible_message = true;
        // A sole queued receiver has already passed the ownership and
        // ticket checks. Only competing waiters require compound FIFO order.
        if (pending_mach_receives_.size() > (queued_receiver ? 1U : 0U)) {
            const auto receiver = preferred_pending_mach_receiver_locked(candidate_port, false);
            if (receiver && (!queued_receiver || *receiver != receive.processor))
                return false;
        }
        queued_port = candidate_port;
        queue = &candidate->second;
        return true;
    };

    if (!delivery && !queue && !select_queue(queued_port) && receive.receive_is_port_set) {
        const auto port_set_object = queued_port;
        if (const auto port_set =
                shared_state_->mach_port_set_preposts.find(port_set_object);
            port_set != shared_state_->mach_port_set_preposts.end()) {
            auto& posts = port_set.value();
            const auto member = std::find_if(posts.begin(), posts.end(), select_queue);
            if (member != posts.end())
                shared_state_->rotate_mach_prepost_locked(port_set_object, posts, member);
        }
    }
    if (!delivery && !queue) {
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
    auto& pending_message = delivery ? *delivery->message : queue->front();
    const auto remove_selected = [&] {
        if (delivery)
            delivery->message.reset();
        else {
            queue->pop_front();
            shared_state_->note_mach_message_dequeued_locked(queued_port);
        }
    };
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

    // Reject oversize messages before allocating scratch or constructing a
    // trailer. A malformed header still takes the destructive error path.
    const auto size = mach_ipc::receive_buffer_size(
        pending_message.bytes.size(), receive.options, shared_state_->darwin_version);
    const bool valid_header = pending_message.bytes.size() >= darwin::mig_wire::message_header_size;
    if (valid_header) {
        outcome.message_size = static_cast<std::uint32_t>(pending_message.bytes.size());
        outcome.copied_size = static_cast<std::uint32_t>(size);
        if (size > receive.receive_size && (receive.options & darwin::mach_message::option_receive_large)) {
            // LARGE preserves the queue and sequence. Only msgh_size is
            // written, even when a large body or an audit trailer didn't fit.
            outcome.status = darwin::mach_message::receive_too_large;
            if (receive.receive_size >= darwin::mig_wire::header_remote_port_offset &&
                !memory_.write32(receive.message_address + darwin::mig_wire::header_size_offset,
                    outcome.message_size))
                outcome.status = darwin::mach_message::receive_invalid_data;
            return outcome;
        }
    }
    // Direct handoffs consumed their sequence at post time. Every other
    // destructive result, including a failed copyout, consumes one here.
    auto* port = delivery ? nullptr : shared_state_->mach_port_objects.find(queued_port);
    if (!valid_header || size > receive.receive_size) {
        if (port)
            ++port->sequence_number;
        return fail_receive(valid_header ? darwin::mach_message::receive_too_large
                                         : darwin::mach_message::receive_invalid_data);
    }
    const auto sequence_number = delivery ? delivery->sequence_number : port ? port->sequence_number : 0U;
    const auto context = shared_state_->mach_port_contexts.empty()
        ? shared_state_->mach_port_contexts.end() : shared_state_->mach_port_contexts.find(queued_port);
    // Keep common IPC, including the trailer, entirely on the stack.
    std::array<std::byte, 1024> local;
    std::span<std::byte> storage = local;
    std::unique_ptr<std::byte[]> large;
    if (size > local.size()) {
        large = std::make_unique_for_overwrite<std::byte[]>(size);
        storage = { large.get(), size };
    }
    auto received = mach_ipc::prepare_received_message(pending_message,
        storage, queued_port, receive.options, sequence_number,
        context != shared_state_->mach_port_contexts.end() ? context->second : 0U,
        shared_state_->darwin_version);
    if (port)
        ++port->sequence_number;
    if (!received)
        return fail_receive(darwin::mach_message::receive_invalid_data);

    const mach_transport::PortCopyout copyout_received_right {
        *shared_state_, process_.pid };

    if (!delivery && !port) {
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
    auto destination_name = delivery && !shared_state_->mach_port_objects.contains(queued_port)
        ? std::optional { xnu::ipc::dead_name }
        : shared_state_->mach_namespaces.receive_name_for(process_.pid, queued_port);
    if (!destination_name && delivery)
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

    // Walk ordered transfers once per pass (inline ports, then arrays).
    // Keep all entries at a matching offset in wire order. Synthetic
    // messages can have unordered transfers or arrays, so never sort rights.
    using Transfer = KernelSharedState::MachMessage::PortTransfer;
    const std::span<Transfer> transfers { pending_message.port_transfers };
    const bool ordered = transfers.size() > 8U &&
        std::ranges::is_sorted(transfers, {}, &Transfer::descriptor_offset);
    std::size_t first = 0, last_offset = 0;
    const auto transfers_at = [&](std::size_t offset) {
        if (!ordered)
            return transfers;
        if (offset < last_offset)
            first = 0;
        last_offset = offset;
        while (first < transfers.size() && transfers[first].descriptor_offset < offset)
            ++first;
        auto end = first;
        while (end < transfers.size() && transfers[end].descriptor_offset == offset)
            ++end;
        return transfers.subspan(first, end - first);
    };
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
            const auto candidates = transfers_at(offset);
            const auto captured =
                std::find_if(candidates.begin(), candidates.end(),
                    [&](const auto& transfer) {
                        return transfer.descriptor_offset == offset &&
                               !transfer.array_index;
                    });
            const auto right = captured != candidates.end()
                                   ? std::optional { captured->right }
                                   : right_for_disposition(disposition);
            if (!right)
                continue;
            const auto object =
                captured != candidates.end()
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
                if (captured == candidates.end() &&
                    pending_message.sender_pid != 0) {
                    static_cast<void>(
                        shared_state_->mach_namespaces.remove_type(
                            pending_message.sender_pid, sender_name,
                            xnu::ipc::type_mask(
                                xnu::ipc::Right::Receive)));
                }
            }
            if (delivery && captured != candidates.end())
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
        for (auto& transfer : transfers_at(array.descriptor_offset)) {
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
            if (performance_counters().enabled()) {
                // Match the refcon used at enqueue, even when two connections
                // have the same sequence. Ignore stale registration generations.
                const auto& registrations = shared_state_->iokit_display_vsync;
                const auto found = registrations.find(*delivered_vsync_connection);
                if (found != registrations.end() && found->second.owner_pid == process_.pid &&
                    found->second.registration_generation == delivered_vsync_generation) {
                    const auto framebuffer = static_cast<std::uint32_t>(
                        found->second.async_reference[iokit_abi::display_vsync::async_refcon_index]);
                    if (framebuffer != 0)
                        performance_counters().record_vsync_receiver(process_.pid,
                            static_cast<std::uint32_t>(receive.processor),
                            delivered_vsync_sequence, framebuffer);
                }
            }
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
