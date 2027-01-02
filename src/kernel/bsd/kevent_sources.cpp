/* SPDX-License-Identifier: GPL-3.0-or-later */
// Evaluate retained knote sources without consuming their pending events.
// XNU reference: bsd/kern/kern_event.c, filt_proc/user/timer and knote_activate.
#include "kernel/kernel.hpp"
#include "kernel/darwin_kqueue_abi.hpp"

#include <algorithm>

namespace ilemu {

// The caller samples the process epoch before examining the retained
// levels. Workqueue probes can share mach_mutex across a run of knotes.
CompatibilityKernel::KeventSourceState CompatibilityKernel::process_kevent_source_locked(
    const KeventRegistration& registration, std::uint64_t proc_gen) const
{
    using namespace darwin::kqueue;
    const auto ident = static_cast<std::uint32_t>(registration.ident);
    KeventSourceState state;
    const auto& processes = shared_state_->process_kevent_states;
    if (const auto process = processes.find(ident); process != processes.end()) {
        state.process_exec_generation = process->second.exec_generation;
        state.process_exit_generation = process->second.exit_generation;
        if ((registration.filter_flags & process_note_exec) != 0U &&
            process->second.exec_generation !=
                registration.process_exec_generation) {
            state.filter_flags |= process_note_exec;
        }
        if ((registration.filter_flags & process_note_exit) != 0U &&
            process->second.exit_generation !=
                registration.process_exit_generation) {
            state.filter_flags |= process_note_exit;
            state.available = process->second.wait_status;
            state.result_flags |= event_end_of_file | event_one_shot;
        }
    }
    state.result_flags |= event_clear;
    state.ready = state.filter_flags != 0U;
    if (!state.ready)
        registration.inactive_process_generation = proc_gen;
    return state;
}

std::optional<CompatibilityKernel::KeventSourceState>
CompatibilityKernel::kevent_source_state(
    const KeventRegistration& registration,
    std::optional<std::uint64_t> guest_now) const
{
    using namespace darwin::kqueue;
    const auto ident = static_cast<std::uint32_t>(registration.ident);
    switch (registration.filter) {
    case filter_process: {
        const auto proc_gen = shared_state_->io_generations->process.load(std::memory_order_acquire);
        if (proc_gen && registration.inactive_process_generation == proc_gen)
            return KeventSourceState {};
        if (!(registration.filter_flags & (process_note_exec | process_note_exit))) {
            registration.inactive_process_generation = proc_gen;
            return KeventSourceState {};
        }
        std::lock_guard lock { shared_state_->mach_mutex };
        return process_kevent_source_locked(registration, proc_gen);
    }
    case filter_vnode: {
        if (!fsevent_descriptors_.empty()) {
            if (const auto stream = find_descriptor(fsevent_descriptors_, ident);
                stream != fsevent_descriptors_.end()) {
                const auto source = stream->second->state();
                const auto flags = source.write_generation !=
                        registration.clear_source_generation
                    ? registration.filter_flags & vnode_note_write : 0U;
                return KeventSourceState {
                    .ready = flags != 0U,
                    .filter_flags = flags,
                    .available = 0U,
                    .generation = source.write_generation,
                };
            }
        }
        // Share only a negative result across the poll and QoS scan. A
        // revision sampled before pending() cannot mask a racing update.
        if (!registration.vnode_watch)
            return KeventSourceState {};
        const auto revision = registration.vnode_watch->revision();
        if (revision && registration.inactive_source_io_generation == revision)
            return KeventSourceState {};
        const auto flags = registration.vnode_watch->pending(
            *shared_state_->guest_file_generation_registry) & registration.filter_flags;
        if (!flags && revision)
            registration.inactive_source_io_generation = revision;
        return KeventSourceState {
            .ready = flags != 0U,
            .filter_flags = flags,
            .available = 0U,
        };
    }
    case filter_signal:
        if (registration.data <= 0 || !poll_gate_.attached())
            return KeventSourceState {};
        return KeventSourceState { .ready = true,
            .available = static_cast<std::uint32_t>(registration.data) };
    case filter_timer: {
        const auto deadline = registration.timer
            ? registration.timer->deadline() : std::nullopt;
        return KeventSourceState {
            .ready = deadline &&
                (guest_now ? *guest_now : shared_state_->clock.now()) >=
                    *deadline,
        };
    }
    case filter_user:
        if (!registration.user_triggered)
            return KeventSourceState {};
        return KeventSourceState {
            .ready = true,
            .filter_flags = registration.filter_flags,
            .available = static_cast<std::uint32_t>(registration.data),
        };
    case filter_read:
        if (!fsevent_descriptors_.empty()) {
            if (const auto stream = find_descriptor(fsevent_descriptors_, ident);
                stream != fsevent_descriptors_.end()) {
                const auto source = stream->second->state();
                return KeventSourceState {
                    .ready = source.pending != 0U,
                    .available = source.pending,
                    .generation = source.generation,
                };
            }
        }
        if (!network_policy_descriptors_.empty()) {
            if (const auto policy = find_descriptor(network_policy_descriptors_, ident);
                policy != network_policy_descriptors_.end()) {
                // Only refresh can make a negative attached knote ready.
                // Touch clears the observation. Never cache a positive,
                // including one suppressed by EV_CLEAR.
                const auto epoch = poll_gate_.attached()
                    ? shared_state_->network_policy_clients->revision.load(std::memory_order_acquire) : 0;
                if (epoch && registration.inactive_source_io_generation == epoch)
                    return KeventSourceState { .available = static_cast<std::uint32_t>(registration.data) };
                auto generation = policy->second->readable_generation(
                    registration.necp_poll_generation);
                if (!generation && epoch)
                    registration.inactive_source_io_generation = epoch;
                // Draining the newest result can expose an older unread client.
                // A partial drain must not produce a second EV_CLEAR edge.
                if (generation != 0)
                    generation =
                        std::max(generation, registration.clear_source_generation);
                return KeventSourceState {
                    .ready = generation != 0,
                    .available = static_cast<std::uint32_t>(registration.data),
                    .generation = generation,
                };
            }
        }
        return std::nullopt;
    case filter_socket: {
        const auto socket = host_sockets_.find(static_cast<std::uint32_t>(registration.ident));
        if (socket == host_sockets_.end())
            return KeventSourceState {};
        const auto status = socket->second->connection_status();
        std::uint32_t notes = 0;
        if (status.connected)
            notes |= socket_note_connected;
        if (status.read_closed)
            notes |= socket_note_read_closed;
        if (status.write_closed)
            notes |= socket_note_write_closed;
        if (status.disconnected)
            notes |= socket_note_disconnected;
        KeventSourceState state;
        state.filter_flags = notes & registration.filter_flags;
        state.generation = state.filter_flags;
        // Keep the full level for EV_CLEAR comparisons, but do not report
        // an old connection hint again when a half-close arrives.
        if (registration.clear_delivered)
            state.filter_flags &= ~static_cast<std::uint32_t>(registration.clear_source_generation);
        state.ready = state.filter_flags || status.darwin_error;
        state.available = status.connected ? socket_state_connected :
            status.disconnected ? socket_state_disconnected : 0U;
        if (status.darwin_error) {
            state.result_flags = event_end_of_file;
            state.available = status.darwin_error;
        }
        return state;
    }
    case filter_write:
    case filter_mach_port:
        return std::nullopt;
    default:
        return KeventSourceState { };
    }
}

} // namespace ilemu
