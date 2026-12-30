// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

// Apply a knote change shared by kevent syscalls and workqueue returns.
#include "kernel/kernel.hpp"
#include "kernel/kevent_wire.hpp"
#include "support.hpp"
#include <algorithm>

namespace ilemu {

std::uint32_t CompatibilityKernel::apply_kevent_change(
    std::uint32_t queue_fd, const KeventValue& value)
{
    auto queue = kqueues_.find(queue_fd);
    if (queue == kqueues_.end())
        return bsd_support::bad_file_descriptor;
    const auto ident = value.ident;
    const auto flags = value.flags;
    const auto filter_flags = value.filter_flags;
    const auto data = value.data;
    const auto user_data = value.user_data;
    const auto signed_filter = value.filter;
    // File descriptors, task IDs and Mach names remain natural-sized.
    // Timer/user identifiers and opaque cookies retain all 64 bits.
    if (signed_filter != darwin::kqueue::filter_user &&
        signed_filter != darwin::kqueue::filter_timer &&
        ident > UINT32_MAX) {
        return bsd_support::invalid_argument;
    }
    auto found = std::find_if(queue->second.begin(),
        queue->second.end(), [&](const auto& registration) {
            return registration.ident == ident &&
                   registration.filter == signed_filter &&
                   ((registration.flags &
                       darwin::kqueue::event_udata_specific) != 0U) ==
                       ((flags & darwin::kqueue::event_udata_specific) != 0U) &&
                   ((flags & darwin::kqueue::event_udata_specific) == 0U ||
                       registration.user_data == user_data);
        });
    // Validate first. Only changes to enabled read/write edges can alter
    // recursive host socket subscriptions. Other insertions/removals still
    // shift timer indices and may change a parent's producer mask.
    const auto changed = [&](bool membership) {
        if (membership && (signed_filter == darwin::kqueue::filter_read ||
                signed_filter == darwin::kqueue::filter_write)) {
            note_descriptor_topology_changed();
        } else {
            if (membership)
                ++knote_layout_generation_;
            note_queue_deadline_transition(false);
        }
        if (queue_fd == darwin::kqueue::workqueue_descriptor) {
            ++workqueue_observation_generation_;
            workqueue_mach_poll_cache_.reset();
        } else if (workqueue_mach_poll_cache_ && !workqueue_mach_poll_cache_->mach_only) {
            ++workqueue_observation_generation_;
        }
    };
    if ((flags & darwin::kqueue::event_delete) != 0) {
        if (found != queue->second.end() &&
            (flags & darwin::kqueue::event_enable) == 0U &&
            !found->enabled &&
            (found->flags & (darwin::kqueue::event_dispatch |
                darwin::kqueue::event_udata_specific)) ==
                (darwin::kqueue::event_dispatch |
                    darwin::kqueue::event_udata_specific)) {
            if (!found->deferred_delete) {
                found->deferred_delete = true;
                changed(false);
            }
            return bsd_support::operation_in_progress;
        }
        if (found != queue->second.end()) {
            queue->second.erase(found);
            changed(true);
        }
        return 0U;
    }
    if (found != queue->second.end() && found->deferred_delete &&
        (flags & darwin::kqueue::event_enable) != 0U) {
        // XNU activates the deferred knote for a final synthetic
        // EV_DELETE event without touching the original filter.
        if (!found->enabled) {
            found->enabled = true;
            found->flags &= ~darwin::kqueue::event_disable;
            changed(true);
        }
        return 0U;
    }
    const auto poll_necp = [&](KeventRegistration& registration) {
        if (signed_filter != darwin::kqueue::filter_read)
            return;
        const auto policy =
            network_policy_descriptors_.find(static_cast<std::uint32_t>(ident));
        if (policy != network_policy_descriptors_.end()) {
            registration.necp_poll_generation =
                policy->second->readable_generation();
            registration.clear_delivered = false;
            registration.inactive_source_io_generation.reset();
        }
    };
    if ((flags & darwin::kqueue::event_add) != 0) {
        if (signed_filter == darwin::kqueue::filter_read ||
            signed_filter == darwin::kqueue::filter_write ||
            signed_filter == darwin::kqueue::filter_vnode) {
            const auto descriptor = virtual_descriptors_.find(
                static_cast<std::uint32_t>(ident));
            if (descriptor != virtual_descriptors_.end() &&
                (descriptor->second == "nexus" ||
                    descriptor->second == "fsevents-device"))
                return darwin::error::not_supported;
        }
        KeventRegistration registration { };
        registration.ident = ident;
        registration.filter = signed_filter;
        registration.flags = flags;
        registration.filter_flags = filter_flags;
        registration.data = data;
        registration.user_data = user_data;
        registration.qos = value.qos;
        registration.extension = value.extension;
        if (found != queue->second.end()) {
            registration.deferred_delete = found->deferred_delete;
            registration.workqueue_servicer = found->workqueue_servicer;
        }
        if (poll_gate_.attached() && signed_filter == darwin::kqueue::filter_signal) {
            if (!ident || ident >= darwin::signal::count)
                return bsd_support::invalid_argument;
            registration.data = found == queue->second.end() ? 0 : found->data;
            registration.flags |= darwin::kqueue::event_clear;
        }
        if (signed_filter == darwin::kqueue::filter_timer) {
            registration.timer = KeventTimer::create(data, filter_flags,
                shared_state_->clock,
                (flags & darwin::kqueue::event_one_shot) != 0U);
            if (!registration.timer) {
                return bsd_support::invalid_argument;
            }
            registration.flags |= darwin::kqueue::event_clear;
            if ((filter_flags & darwin::kqueue::timer_note_absolute) !=
                0U)
                registration.flags |= darwin::kqueue::event_one_shot;
        }
        registration.enabled = found == queue->second.end() || found->enabled;
        if ((flags & darwin::kqueue::event_disable) != 0U)
            registration.enabled = false;
        else if ((flags & darwin::kqueue::event_enable) != 0U)
            registration.enabled = true;
        if (signed_filter == darwin::kqueue::filter_vnode) {
            if (const auto stream = fsevent_descriptors_.find(
                    static_cast<std::uint32_t>(ident));
                stream != fsevent_descriptors_.end()) {
                registration.clear_source_generation =
                    found != queue->second.end()
                    ? found->clear_source_generation
                    : stream->second->state().write_generation;
            }
            if (found != queue->second.end()) {
                registration.vnode_watch = found->vnode_watch;
            } else if (const auto file = file_descriptors_.find(
                           static_cast<std::uint32_t>(ident));
                file != file_descriptors_.end()) {
                registration.vnode_watch.emplace(file->second,
                    *shared_state_->guest_file_generation_registry);
            }
        }
        if (signed_filter == darwin::kqueue::filter_user) {
            registration.user_triggered =
                (flags & darwin::kqueue::event_trigger) != 0U ||
                (filter_flags & darwin::kqueue::user_note_trigger) !=
                    0U;
            registration.filter_flags =
                filter_flags & darwin::kqueue::user_note_flags_mask;
        }
        if (signed_filter == darwin::kqueue::filter_process) {
            std::uint64_t current_exec_generation = 0;
            std::uint64_t current_exit_generation = 0;
            {
                std::lock_guard lock { shared_state_->mach_mutex };
                const auto process =
                    shared_state_->process_kevent_states.find(
                        static_cast<std::uint32_t>(ident));
                if (process !=
                    shared_state_->process_kevent_states.end()) {
                    current_exec_generation =
                        process->second.exec_generation;
                    current_exit_generation =
                        process->second.exit_generation;
                }
            }
            if (found != queue->second.end()) {
                // EV_ADD modifies an existing knote. Preserve the
                // consumed position of notes that remain selected so an
                // edge arriving before the update remains pending. A
                // newly selected note starts at the current generation
                // and does not synthesize historical activity.
                const auto retains_exec_note =
                    (found->filter_flags &
                        darwin::kqueue::process_note_exec) != 0U &&
                    (filter_flags &
                        darwin::kqueue::process_note_exec) != 0U;
                const auto retains_exit_note =
                    (found->filter_flags &
                        darwin::kqueue::process_note_exit) != 0U &&
                    (filter_flags &
                        darwin::kqueue::process_note_exit) != 0U;
                registration.process_exec_generation =
                    retains_exec_note ? found->process_exec_generation
                                      : current_exec_generation;
                registration.process_exit_generation =
                    retains_exit_note ? found->process_exit_generation
                                      : current_exit_generation;
            } else {
                registration.process_exec_generation =
                    current_exec_generation;
                registration.process_exit_generation =
                    current_exit_generation;
            }
        }
        poll_necp(registration);
        if (found == queue->second.end()) {
            queue->second.push_back(registration);
            changed(true);
        } else {
            if (found->ident == ident && found->filter == signed_filter) {
                if (!(filter_flags & ~found->filter_flags))
                    registration.inactive_process_generation = found->inactive_process_generation;
                if (signed_filter == darwin::kqueue::filter_mach_port &&
                    found->empty_mach_queue_pid == process_.pid) {
                    registration.resolved_mach_space_generation = found->resolved_mach_space_generation;
                    registration.resolved_mach_object = found->resolved_mach_object;
                    registration.resolved_mach_type = found->resolved_mach_type;
                    registration.resolved_mach_pid = found->resolved_mach_pid;
                    registration.empty_mach_queue_generation = found->empty_mach_queue_generation;
                    registration.empty_mach_queue_object = found->empty_mach_queue_object;
                    registration.empty_mach_queue_pid = found->empty_mach_queue_pid;
                }
            }
            // An identical EV_ADD still rearms timers and delivered edges.
            if (!registration.timer && !found->clear_delivered &&
                found->flags == registration.flags && found->enabled == registration.enabled &&
                found->filter_flags == registration.filter_flags && found->data == registration.data &&
                found->user_data == registration.user_data && found->qos == registration.qos &&
                found->extension == registration.extension &&
                found->user_triggered == registration.user_triggered &&
                found->necp_poll_generation == registration.necp_poll_generation)
                return 0U;
            const bool membership = found->enabled != registration.enabled;
            *found = registration;
            changed(membership);
        }
    } else if (found != queue->second.end()) {
        const auto prior_enabled = found->enabled;
        const auto prior_flags = found->flags;
        const auto prior_filter_flags = found->filter_flags;
        const auto prior_data = found->data;
        const auto prior_cookie = found->user_data;
        const auto prior_trigger = found->user_triggered;
        const auto prior_clear = found->clear_delivered;
        const auto prior_necp = found->necp_poll_generation;
        poll_necp(*found);
        if (signed_filter == darwin::kqueue::filter_user) {
            if ((flags & darwin::kqueue::event_trigger) != 0U ||
                (filter_flags & darwin::kqueue::user_note_trigger) !=
                    0U) {
                found->user_triggered = true;
                // EV_CLEAR consumes a user event's current trigger,
                // not future NOTE_TRIGGER edges with identical data.
                found->clear_delivered = false;
            }
            const auto operand =
                filter_flags & darwin::kqueue::user_note_flags_mask;
            switch (filter_flags &
                    darwin::kqueue::user_note_ff_control_mask) {
            case darwin::kqueue::user_note_ff_and:
                found->filter_flags &= operand;
                break;
            case darwin::kqueue::user_note_ff_or:
                found->filter_flags |= operand;
                break;
            case darwin::kqueue::user_note_ff_copy:
                found->filter_flags = operand;
                break;
            default:
                break;
            }
            found->data = data;
            found->user_data = user_data;
        }
        if ((flags & darwin::kqueue::event_disable) != 0) {
            found->enabled = false;
            found->flags |= darwin::kqueue::event_disable;
        } else if ((flags & darwin::kqueue::event_enable) != 0) {
            found->enabled = true;
            found->flags &= ~darwin::kqueue::event_disable;
        }
        if (prior_enabled != found->enabled || prior_flags != found->flags ||
            prior_filter_flags != found->filter_flags || prior_data != found->data ||
            prior_cookie != found->user_data || prior_trigger != found->user_triggered ||
            prior_clear != found->clear_delivered || prior_necp != found->necp_poll_generation)
            changed(prior_enabled != found->enabled);
    }
    return 0U;
}

} // namespace ilemu
