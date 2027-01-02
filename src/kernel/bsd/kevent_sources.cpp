/* SPDX-License-Identifier: GPL-3.0-or-later */
// Evaluate retained knote sources without consuming their pending events.
// XNU reference: bsd/kern/kern_event.c, filt_proc/user/timer and knote_activate.
#include "kernel/kernel.hpp"
#include "kernel/darwin_kqueue_abi.hpp"

#include <algorithm>

namespace ilemu {

std::optional<CompatibilityKernel::KeventSourceState>
CompatibilityKernel::kevent_source_state(
    const KeventRegistration& registration,
    std::optional<std::uint64_t> guest_now) const
{
    using namespace darwin::kqueue;
    switch (registration.filter) {
    case filter_process: {
        KeventSourceState state;
        const auto proc_gen = shared_state_->io_generations->process.load(std::memory_order_acquire);
        if (proc_gen && registration.inactive_process_generation == proc_gen)
            return state;
        std::lock_guard lock { shared_state_->mach_mutex };
        const auto process = shared_state_->process_kevent_states.find(
            static_cast<std::uint32_t>(registration.ident));
        if (process != shared_state_->process_kevent_states.end()) {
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
    case filter_vnode: {
        if (!fsevent_descriptors_.empty()) {
            if (const auto stream = fsevent_descriptors_.find(
                    static_cast<std::uint32_t>(registration.ident));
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
        const auto flags = registration.vnode_watch
            ? registration.vnode_watch->pending(
                  *shared_state_->guest_file_generation_registry) &
                  registration.filter_flags
            : 0U;
        return KeventSourceState {
            .ready = flags != 0U,
            .filter_flags = flags,
            .available = 0U,
        };
    }
    case filter_signal:
        if (poll_gate_.attached())
            return KeventSourceState { .ready = registration.data > 0,
                .available = static_cast<std::uint32_t>(registration.data) };
        return KeventSourceState { };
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
        return KeventSourceState {
            .ready = registration.user_triggered,
            .filter_flags = registration.filter_flags,
            .available = static_cast<std::uint32_t>(registration.data),
        };
    case filter_read:
        if (!fsevent_descriptors_.empty()) {
            if (const auto stream = fsevent_descriptors_.find(
                    static_cast<std::uint32_t>(registration.ident));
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
            if (const auto policy = network_policy_descriptors_.find(
                    static_cast<std::uint32_t>(registration.ident));
                policy != network_policy_descriptors_.end()) {
                auto generation = policy->second->readable_generation(
                    registration.necp_poll_generation);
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
