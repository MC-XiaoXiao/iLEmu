// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Deliver hardware-button events and observe firmware GraphicsServices
// lifecycle traffic.

#include "kernel/graphics_services_input.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <utility>
#include <vector>

#include "foundation/application_path.hpp"
#include "foundation/cpu.hpp"
#include "foundation/scene_coordinator.hpp"
#include "foundation/userland_hle.hpp"
#include "kernel/graphics_services_input_abi.hpp"
#include "kernel/graphics_services_keyboard.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_iokit_display.hpp"
#include "mach/mig_wire_abi.hpp"

namespace ilemu::graphics_services_input {
namespace {

    void activate_resolved_application_locked(KernelSharedState& state,
        std::uint32_t process_id, SceneCoordinator* scenes);

    constexpr std::uint32_t copy_send_bits = 19;
    constexpr std::uint32_t graphics_event_message_id = 123;
    constexpr std::string_view springboard_image {
        "/System/Library/CoreServices/SpringBoard.app/SpringBoard"
    };
    constexpr std::string_view ui_kit_image {
        "/System/Library/Frameworks/UIKit.framework/UIKit"
    };

    void write_word(
        std::span<std::byte> bytes, std::size_t offset, std::uint32_t value)
    {
        for (std::size_t byte = 0; byte < sizeof(value); ++byte) {
            bytes[offset + byte] = static_cast<std::byte>(value >> (byte * 8U));
        }
    }

    std::uint32_t read_word(
        std::span<const std::byte> bytes, std::size_t offset)
    {
        std::uint32_t value = 0;
        for (std::size_t byte = 0; byte < sizeof(value); ++byte) {
            value |= std::to_integer<std::uint32_t>(bytes[offset + byte])
                     << (byte * 8U);
        }
        return value;
    }

    bool valid_unlock_trajectory(
        float start_x, float start_y, float end_x, float end_y)
    {
        const auto horizontal_distance = end_x - start_x;
        const auto vertical_distance = std::fabs(end_y - start_y);
        return horizontal_distance >= 96.0F &&
               vertical_distance <=
                   std::max(64.0F, horizontal_distance * 0.75F);
    }

    KernelSharedState::MachMessage::GraphicsInputKind system_button_input_kind(
        SystemButton button)
    {
        switch (button) {
        case SystemButton::Home:
            return KernelSharedState::MachMessage::GraphicsInputKind::Home;
        case SystemButton::Lock:
            return KernelSharedState::MachMessage::GraphicsInputKind::Lock;
        case SystemButton::VolumeUp:
        case SystemButton::VolumeDown:
            return KernelSharedState::MachMessage::GraphicsInputKind::
                OtherSystem;
        }
        return KernelSharedState::MachMessage::GraphicsInputKind::OtherSystem;
    }

    HidEventQueue::KeyboardInput hid_button(
        const SystemButtonInput& input, bool native_queues)
    {
        // The session callback translates Telephony/Hold to the built-in
        // Sleep/Wake button and Consumer/Power to a silent keyboard lock.
        // Native event queues expect Consumer/Power for the physical button.
        if (input.button == SystemButton::Lock && !native_queues)
            return { 0x0bU, 0x23U, input.phase == SystemButtonPhase::Down };

        return hid_button_input(input);
    }

    void clear_springboard_enqueued_gesture_locked(KernelSharedState& state)
    {
        state.springboard_enqueued_active_touch_begin_sequence = 0U;
        state.springboard_enqueued_last_touch_begin_sequence = 0U;
        state.springboard_enqueued_last_touch_end_sequence = 0U;
        state.springboard_enqueued_last_touch_end_x = 0.0F;
        state.springboard_enqueued_last_touch_end_y = 0.0F;
        state.springboard_pending_launch_touch_sequence = 0U;
    }

    KernelSharedState::MachMessage make_simple_event_message(
        std::uint32_t destination, std::uint64_t timestamp,
        std::uint32_t event_type, std::uint64_t input_sequence,
        KernelSharedState::MachMessage::GraphicsInputKind input_kind,
        KernelSharedState::GraphicsInputAbi abi,
        std::span<const std::byte> event_info = { })
    {
        const auto& profile = GraphicsServicesInputAbi::for_abi(abi);
        const auto simple_event_message_size =
            darwin::mig_wire::message_header_size + profile.event_record_size +
            event_info.size();
        KernelSharedState::MachMessage message;
        message.bytes.resize(simple_event_message_size, std::byte { 0 });
        message.destination = destination;
        message.sender_pid = 0;
        message.graphics_input_sequence = input_sequence;
        message.graphics_input_kind = input_kind;

        write_word(message.bytes, darwin::mig_wire::header_bits_offset,
            copy_send_bits);
        write_word(message.bytes, darwin::mig_wire::header_size_offset,
            static_cast<std::uint32_t>(simple_event_message_size));
        write_word(message.bytes, darwin::mig_wire::header_remote_port_offset,
            destination);
        write_word(message.bytes, darwin::mig_wire::header_identifier_offset,
            graphics_event_message_id);
        const auto record = darwin::mig_wire::message_header_size;
        write_word(message.bytes, record, event_type);
        write_word(message.bytes, record + profile.record_timestamp_offset,
            static_cast<std::uint32_t>(timestamp));
        write_word(message.bytes, record + profile.record_timestamp_offset + 4,
            static_cast<std::uint32_t>(timestamp >> 32U));
        write_word(message.bytes, record + profile.record_info_size_offset,
            static_cast<std::uint32_t>(event_info.size()));
        for (std::size_t index = 0; index < event_info.size(); ++index) {
            message.bytes[record + profile.event_record_size + index] =
                event_info[index];
        }
        return message;
    }

    KernelSharedState::GraphicsInputAbi graphics_input_abi_for_object_locked(
        const KernelSharedState& state, std::uint32_t destination)
    {
        if (const auto port = state.mach_port_objects.lookup(destination)) {
            if (const auto process = state.processes.find(port->receive_owner);
                process != state.processes.end()) {
                return process->second.graphics_input_abi;
            }
        }
        return KernelSharedState::GraphicsInputAbi::Darwin9_0;
    }

    KernelSharedState::GraphicsInputAbi system_graphics_input_abi_locked(
        const KernelSharedState& state, std::uint32_t destination = 0U)
    {
        if (destination != 0U)
            return graphics_input_abi_for_object_locked(state, destination);
        const auto process = std::find_if(state.processes.begin(),
            state.processes.end(), [](const auto& entry) {
                return !entry.second.exited &&
                       entry.second.executable_path.ends_with(
                           "/SpringBoard.app/SpringBoard");
            });
        return process != state.processes.end()
                   ? process->second.graphics_input_abi
                   : KernelSharedState::GraphicsInputAbi::Darwin9_0;
    }

    void queue_simple_event_locked(KernelSharedState& state,
        std::uint32_t destination, std::uint32_t event_type,
        std::uint64_t input_sequence,
        KernelSharedState::MachMessage::GraphicsInputKind input_kind)
    {
        const auto abi =
            graphics_input_abi_for_object_locked(state, destination);
        const auto& profile = GraphicsServicesInputAbi::for_abi(abi);
        std::array<std::byte, sizeof(std::uint64_t)> idle_duration { };
        const auto event_info_size =
            event_type == profile.idle_duration_reset_event_type
                ? std::min(profile.idle_duration_reset_info_size,
                      idle_duration.size())
                : 0U;
        const auto event_info = std::span<const std::byte> {
            idle_duration.data(), event_info_size };
        state.enqueue_mach_message_locked(destination,
            make_simple_event_message(destination, state.clock.now(),
                event_type, input_sequence, input_kind, abi, event_info));
    }

    void queue_text_idle_reset_locked(
        KernelSharedState& state, std::uint64_t input_sequence)
    {
        const auto service = state.bootstrap_service_objects.find(
            std::string { system_event_service });
        const auto destination =
            service == state.bootstrap_service_objects.end() ? 0U
                                                             : service->second;
        const auto abi = system_graphics_input_abi_locked(state, destination);
        const auto event_type = GraphicsServicesInputAbi::for_abi(abi)
                                    .idle_duration_reset_event_type;
        constexpr auto input_kind =
            KernelSharedState::MachMessage::GraphicsInputKind::OtherSystem;
        if (service == state.bootstrap_service_objects.end()) {
            state.pending_graphics_system_events.push_back(
                KernelSharedState::PendingGraphicsSystemEvent {
                    event_type, input_sequence, input_kind });
            return;
        }
        queue_simple_event_locked(
            state, service->second, event_type, input_sequence, input_kind);
    }

    bool object_owned_by_process_locked(const KernelSharedState& state,
        std::uint32_t object, std::uint32_t process_id)
    {
        const auto port = state.mach_port_objects.lookup(object);
        return port && port->receive_owner == process_id;
    }

    bool process_is_springboard_locked(
        const KernelSharedState& state, std::uint32_t process_id)
    {
        const auto process = state.processes.find(process_id);
        return process != state.processes.end() && !process->second.exited &&
               process->second.executable_path.ends_with(
                   "/SpringBoard.app/SpringBoard");
    }

    bool has_active_application_route_locked(const KernelSharedState& state)
    {
        if (!state.active_application_scene ||
            state.active_application_event_object == 0U ||
            state.application_touch_suspended ||
            state.application_suspension_reason !=
                KernelSharedState::ApplicationSuspensionReason::None) {
            return false;
        }
        const auto& scene = *state.active_application_scene;
        const auto port = state.mach_port_objects.lookup(scene.event_object);
        if (!port || port->receive_owner != scene.process_id)
            return false;
        const auto process = state.processes.find(scene.process_id);
        return process != state.processes.end() && !process->second.exited &&
               is_application_executable_path(process->second.executable_path);
    }

    std::uint64_t allocate_foreground_layer_sequence_locked(
        KernelSharedState& state)
    {
        return state.next_foreground_layer_sequence++;
    }

    void mark_application_layer_active_locked(KernelSharedState& state)
    {
        state.active_application_layer_sequence =
            allocate_foreground_layer_sequence_locked(state);
    }

    bool springboard_alert_owns_input_locked(const KernelSharedState& state)
    {
        if (state.active_springboard_alert_items.empty())
            return false;
        if (!has_active_application_route_locked(state))
            return true;
        return std::any_of(state.active_springboard_alert_items.begin(),
            state.active_springboard_alert_items.end(),
            [&state](const auto& item) {
                return item.second.presentation !=
                           KernelSharedState::SpringBoardAlertPresentation::
                               LockScreen &&
                       item.second.sequence >
                           state.active_application_layer_sequence;
            });
    }

    std::optional<std::uint32_t> application_event_object_for_process_locked(
        KernelSharedState& state, std::uint32_t process_id)
    {
        const auto process = state.processes.find(process_id);
        if (process == state.processes.end() || process->second.exited ||
            !is_application_executable_path(process->second.executable_path)) {
            return std::nullopt;
        }

        const auto owned = [&state, process_id](std::uint32_t object) {
            return object != 0U &&
                   object_owned_by_process_locked(state, object, process_id);
        };
        if (const auto known =
                state.application_event_objects_by_process.find(process_id);
            known != state.application_event_objects_by_process.end() &&
            owned(known->second)) {
            return known->second;
        }

        const std::array candidates { state.active_application_event_object,
            state.active_application_scene &&
                    state.active_application_scene->process_id == process_id
                ? state.active_application_scene->event_object
                : 0U,
            state.pending_application_event_object };
        const auto candidate =
            std::find_if(candidates.begin(), candidates.end(), owned);
        if (candidate == candidates.end())
            return std::nullopt;
        state.application_event_objects_by_process[process_id] = *candidate;
        return *candidate;
    }

    std::optional<std::uint32_t> text_event_object_locked(
        KernelSharedState& state, SceneCoordinator* scenes)
    {
        if (springboard_alert_owns_input_locked(state) ||
            state.active_application_event_object == 0U ||
            state.application_touch_suspended) {
            return std::nullopt;
        }
        const auto port = state.mach_port_objects.lookup(
            state.active_application_event_object);
        if (!port)
            return std::nullopt;
        const auto process = state.processes.find(port->receive_owner);
        if (process == state.processes.end() || process->second.exited ||
            !is_application_executable_path(process->second.executable_path)) {
            state.active_application_event_object = 0U;
            state.application_touch_suspended = false;
            return std::nullopt;
        }
        if (scenes) {
            const auto scene = scenes->client_scene(port->receive_owner);
            // Some early firmware flattens the App into a SpringBoard-owned
            // presentation without publishing a ClientScene for the App. The
            // active event port and foreground route above are still
            // authoritative in that case. An explicitly published non-active
            // scene remains a hard rejection so a stale route cannot cross a
            // lifecycle boundary.
            if (scene && scene->state != ClientSceneState::Active)
                return std::nullopt;
        }
        state.application_event_objects_by_process[port->receive_owner] =
            state.active_application_event_object;
        return state.active_application_event_object;
    }

    std::uint64_t allocate_application_launch_token_locked(
        KernelSharedState& state)
    {
        auto token = state.next_application_launch_token++;
        if (token == 0U) {
            token = 1U;
            state.next_application_launch_token = 2U;
        }
        return token;
    }

    std::uint64_t springboard_launch_origin_touch_sequence_locked(
        const KernelSharedState& state)
    {
        if (state.springboard_pending_launch_touch_sequence != 0U)
            return state.springboard_pending_launch_touch_sequence;
        if (state.foreground_application_attempt_process_id) {
            const auto attempt = state.application_launch_attempts.find(
                *state.foreground_application_attempt_process_id);
            if (attempt != state.application_launch_attempts.end() &&
                attempt->second.origin_touch_sequence != 0U) {
                return attempt->second.origin_touch_sequence;
            }
        }
        // Home can arrive after SpringBoard has selected and spawned an App but
        // before it asks launchd for that App's event service. The foreground
        // authorization is deliberately cleared at Home, so retain causality
        // through the exact outgoing PID instead of falling back to an
        // unrelated historical touch.
        if (state.application_touch_suspended &&
            state.application_suspension_reason ==
                KernelSharedState::ApplicationSuspensionReason::Home &&
            state.suspended_application_scene_process_id) {
            const auto attempt = state.application_launch_attempts.find(
                *state.suspended_application_scene_process_id);
            if (attempt != state.application_launch_attempts.end() &&
                attempt->second.origin_touch_sequence != 0U) {
                return attempt->second.origin_touch_sequence;
            }
        }
        return 0U;
    }

    std::optional<std::uint64_t> pending_held_application_origin_locked(
        const KernelSharedState& state, std::uint32_t process_id = 0U)
    {
        if (!state.held_application_launch ||
            !state.application_launch_barrier ||
            state.application_launch_barrier->reason !=
                KernelSharedState::ApplicationSuspensionReason::Lock) {
            return std::nullopt;
        }
        const auto& held = *state.held_application_launch;
        if (held.origin_touch_sequence == 0U ||
            held.origin_touch_sequence >= held.lock_input_sequence ||
            held.lock_input_sequence !=
                state.application_launch_barrier->input_sequence ||
            (state.last_home_launch_barrier_sequence != 0U &&
                held.origin_touch_sequence <
                    state.last_home_launch_barrier_sequence) ||
            (process_id != 0U && held.process_id != 0U &&
                held.process_id != process_id)) {
            return std::nullopt;
        }
        return held.origin_touch_sequence;
    }

    KernelSharedState::ApplicationSuspensionReason interruption_reason(
        KernelSharedState::ApplicationLaunchPhase phase)
    {
        switch (phase) {
        case KernelSharedState::ApplicationLaunchPhase::InterruptedHome:
            return KernelSharedState::ApplicationSuspensionReason::Home;
        case KernelSharedState::ApplicationLaunchPhase::Launching:
        case KernelSharedState::ApplicationLaunchPhase::Active:
        case KernelSharedState::ApplicationLaunchPhase::Suspended:
        case KernelSharedState::ApplicationLaunchPhase::HeldLock:
            return KernelSharedState::ApplicationSuspensionReason::None;
        }
        return KernelSharedState::ApplicationSuspensionReason::None;
    }

    bool attempt_interrupted(
        const KernelSharedState::ApplicationLaunchAttempt& attempt)
    {
        return attempt.phase ==
               KernelSharedState::ApplicationLaunchPhase::InterruptedHome;
    }

    bool attempt_held_by_lock(
        const KernelSharedState::ApplicationLaunchAttempt& attempt)
    {
        return attempt.phase ==
               KernelSharedState::ApplicationLaunchPhase::HeldLock;
    }

    bool origin_is_unlock_touch_locked(
        const KernelSharedState& state, std::uint64_t origin_touch_sequence)
    {
        if (state.springboard_unlock_touch_begin_sequence == 0U ||
            origin_touch_sequence <
                state.springboard_unlock_touch_begin_sequence) {
            return false;
        }
        if (state.springboard_unlock_touch_active)
            return true;
        return state.springboard_unlock_touch_end_sequence != 0U &&
               origin_touch_sequence <=
                   state.springboard_unlock_touch_end_sequence;
    }

    KernelSharedState::ApplicationLaunchAttempt* launch_attempt_locked(
        KernelSharedState& state, std::uint32_t process_id)
    {
        const auto attempt = state.application_launch_attempts.find(process_id);
        return attempt == state.application_launch_attempts.end()
                   ? nullptr
                   : &attempt->second;
    }

    bool attempt_is_home_exit_target_locked(const KernelSharedState& state,
        std::uint32_t process_id,
        const KernelSharedState::ApplicationLaunchAttempt& attempt)
    {
        return state.application_touch_suspended &&
               state.application_suspension_reason ==
                   KernelSharedState::ApplicationSuspensionReason::Home &&
               state.suspended_application_scene_process_id == process_id &&
               state.last_home_launch_barrier_sequence != 0U &&
               attempt.origin_touch_sequence <
                   state.last_home_launch_barrier_sequence;
    }

    bool different_foreground_attempt_locked(
        const KernelSharedState& state, std::uint32_t process_id)
    {
        return state.foreground_application_attempt_process_id &&
               *state.foreground_application_attempt_process_id != process_id;
    }

    bool attempt_authorized_for_foreground_locked(
        const KernelSharedState& state, std::uint32_t process_id,
        const KernelSharedState::ApplicationLaunchAttempt& attempt)
    {
        return !attempt_interrupted(attempt) &&
               state.foreground_application_attempt_process_id == process_id &&
               (attempt.phase ==
                       KernelSharedState::ApplicationLaunchPhase::Launching ||
                   attempt.phase ==
                       KernelSharedState::ApplicationLaunchPhase::Active);
    }

    bool process_has_display_timing_client_locked(
        const KernelSharedState& state, std::uint32_t process_id)
    {
        return std::any_of(state.iokit_display_vsync.begin(),
            state.iokit_display_vsync.end(),
            [&state, process_id](const auto& entry) {
                const auto& [connection_object, registration] = entry;
                // GraphicsServices deliberately toggles its VSync callback
                // around lifecycle transitions. Scene admission still needs to
                // see the registered display client while that callback is
                // disabled; the callback path itself independently gates on
                // `enabled` and therefore sends no notifications and produces
                // no client animation frames. Keeping the retained deadline
                // here preserves the last frame and lets the causal foreground
                // handoff finish before the next enable.
                if (registration.owner_pid != process_id ||
                    !registration.next_deadline) {
                    return false;
                }
                const auto connection =
                    state.iokit_connections.find(connection_object);
                if (connection == state.iokit_connections.end() ||
                    connection->second.owner_pid != process_id) {
                    return false;
                }
                const auto service =
                    state.iokit_services.find(connection->second.service_port);
                return service != state.iokit_services.end() &&
                       service->second.user_client_kind ==
                           KernelSharedState::IOKitUserClientKind::Display;
            });
    }

    bool flattened_display_scene_available_locked(
        const KernelSharedState& state, std::uint32_t process_id,
        bool requests_userspace_prewarm)
    {
        const auto owns_only_scene =
            !state.active_application_scene ||
            state.active_application_scene->process_id == process_id;
        return !requests_userspace_prewarm &&
               !state.application_touch_suspended &&
               state.application_suspension_reason ==
                   KernelSharedState::ApplicationSuspensionReason::None &&
               owns_only_scene && !has_active_application_route_locked(state) &&
               !different_foreground_attempt_locked(state, process_id) &&
               process_has_display_timing_client_locked(state, process_id);
    }

    void release_application_fullscreen_suppression_locked(
        KernelSharedState& state, std::uint32_t process_id);

    bool resolve_flattened_display_scene_locked(KernelSharedState& state,
        std::uint32_t process_id,
        KernelSharedState::ApplicationLaunchAttempt& attempt,
        bool requests_userspace_prewarm, SceneCoordinator* scenes)
    {
        // Some early UIKit stacks render through a display connection owned by
        // the App while SpringBoard flattens those pixels into its own
        // hardware-layer surfaces. There is no cross-process CoreSurface
        // placement for LayerKit to commit, so rendezvous the firmware's
        // independent intent and presentation signals instead. A lifecycle
        // message alone remains insufficient.
        const auto lifecycle_resume_origin =
            attempt.origin ==
                KernelSharedState::ApplicationLaunchOrigin::Spawn ||
            attempt.origin ==
                KernelSharedState::ApplicationLaunchOrigin::ForegroundLifecycle;
        const auto authorized_cold_launch =
            attempt.phase ==
                KernelSharedState::ApplicationLaunchPhase::Launching &&
            attempt_authorized_for_foreground_locked(
                state, process_id, attempt);
        const auto lifecycle_resume =
            attempt.phase ==
                KernelSharedState::ApplicationLaunchPhase::Suspended &&
            lifecycle_resume_origin && attempt.origin_touch_sequence == 0U;
        if (!flattened_display_scene_available_locked(
                state, process_id, requests_userspace_prewarm) ||
            (!authorized_cold_launch && !lifecycle_resume)) {
            return false;
        }

        if (lifecycle_resume) {
            attempt.phase =
                KernelSharedState::ApplicationLaunchPhase::Launching;
            state.foreground_application_attempt_process_id = process_id;
        }
        release_application_fullscreen_suppression_locked(state, process_id);
        if (scenes && !scenes->client_scene(process_id)) {
            state.mark_foreground_transition_locked(
                KernelSharedState::ForegroundTransitionMilestone::
                    SceneCommitted,
                process_id);
            scenes->commit_client_scene(process_id, std::nullopt);
        }
        return true;
    }

    void suppress_application_fullscreen_surfaces_locked(
        KernelSharedState& state, std::uint32_t process_id)
    {
        if (process_id == 0U)
            return;
        state.suppress_future_application_fullscreen_surface_processes.insert(
            process_id);
        const auto publications =
            state.application_fullscreen_surface_publications.find(process_id);
        if (publications ==
            state.application_fullscreen_surface_publications.end()) {
            return;
        }
        for (const auto publication_sequence : publications->second) {
            state.suppressed_application_fullscreen_surface_publications
                .emplace(process_id, publication_sequence);
        }
        if (!publications->second.empty()) {
            state.application_fullscreen_surface_suppression_active.store(
                true, std::memory_order_release);
        }
    }

    void release_application_fullscreen_suppression_locked(
        KernelSharedState& state, std::uint32_t process_id)
    {
        state.suppress_future_application_fullscreen_surface_processes.erase(
            process_id);
        std::erase_if(
            state.suppressed_application_fullscreen_surface_publications,
            [process_id](const auto& publication) {
                return publication.first == process_id;
            });
        state.application_fullscreen_surface_suppression_active.store(
            !state.suppressed_application_fullscreen_surface_publications
                .empty(),
            std::memory_order_release);
    }

    bool held_launch_matches_locked(const KernelSharedState& state,
        std::uint32_t process_id,
        const KernelSharedState::ApplicationLaunchAttempt& attempt)
    {
        return state.held_application_launch &&
               state.held_application_launch->process_id == process_id &&
               state.held_application_launch->launch_token == attempt.token &&
               state.held_application_launch->origin_touch_sequence ==
                   attempt.origin_touch_sequence &&
               pending_held_application_origin_locked(state, process_id)
                   .has_value();
    }

    void bind_held_launch_locked(KernelSharedState& state,
        std::uint32_t process_id,
        const KernelSharedState::ApplicationLaunchAttempt& attempt)
    {
        if (!attempt_held_by_lock(attempt) ||
            !pending_held_application_origin_locked(state, process_id) ||
            attempt.origin_touch_sequence !=
                state.held_application_launch->origin_touch_sequence) {
            return;
        }
        state.held_application_launch->process_id = process_id;
        state.held_application_launch->launch_token = attempt.token;
    }

    bool resume_held_launch_after_unlock_locked(KernelSharedState& state,
        std::uint32_t process_id,
        KernelSharedState::ApplicationLaunchAttempt& attempt)
    {
        if (!held_launch_matches_locked(state, process_id, attempt) ||
            state.held_application_launch->unlock_up_sequence == 0U) {
            return false;
        }
        attempt.phase = KernelSharedState::ApplicationLaunchPhase::Launching;
        state.foreground_application_attempt_process_id = process_id;
        release_application_fullscreen_suppression_locked(state, process_id);
        return true;
    }

    struct UnlockTransitionCompletion {
        bool completes_interrupted_home_exit { };
        std::optional<std::uint32_t> resume_process_id;
    };

    UnlockTransitionCompletion complete_unlock_transition_locked(
        KernelSharedState& state, std::uint64_t unlock_up_sequence)
    {
        UnlockTransitionCompletion completion;
        const auto retained_lock_process_id =
            [&]() -> std::optional<std::uint32_t> {
            if (!state.application_launch_barrier ||
                state.application_launch_barrier->reason !=
                    KernelSharedState::ApplicationSuspensionReason::Lock) {
                return std::nullopt;
            }
            const auto candidate =
                state.application_launch_barrier->retained_process_id
                    ? state.application_launch_barrier->retained_process_id
                    : state.suspended_application_scene_process_id;
            if (!candidate)
                return std::nullopt;
            const auto process_id = *candidate;
            const auto process = state.processes.find(process_id);
            if (process == state.processes.end() || process->second.exited ||
                !is_application_executable_path(
                    process->second.executable_path) ||
                !application_event_object_for_process_locked(
                    state, process_id)) {
                return std::nullopt;
            }
            return process_id;
        }();
        if (!state.application_launch_barrier ||
            state.application_launch_barrier->reason !=
                KernelSharedState::ApplicationSuspensionReason::Lock) {
            state.held_application_launch.reset();
            state.interrupted_home_exit_lock_sequence.reset();
            return completion;
        }

        const auto lock_input_sequence =
            state.application_launch_barrier->input_sequence;
        completion.completes_interrupted_home_exit =
            state.interrupted_home_exit_lock_sequence &&
            *state.interrupted_home_exit_lock_sequence == lock_input_sequence;
        if (completion.completes_interrupted_home_exit)
            state.interrupted_home_exit_lock_sequence.reset();

        if (state.held_application_launch &&
            state.held_application_launch->lock_input_sequence ==
                lock_input_sequence &&
            pending_held_application_origin_locked(state)) {
            state.held_application_launch->unlock_up_sequence =
                unlock_up_sequence;
            const auto process_id = state.held_application_launch->process_id;
            const auto attempt =
                state.application_launch_attempts.find(process_id);
            if (process_id != 0U &&
                attempt != state.application_launch_attempts.end() &&
                attempt->second.token ==
                    state.held_application_launch->launch_token &&
                attempt_held_by_lock(attempt->second)) {
                // The host has validated a complete rightward unlock gesture.
                // Promote the exact held token now; waiting for another
                // lifecycle callback after SpringBoard consumes Up can strand
                // an App whose only callback raced just before that receive.
                attempt->second.phase =
                    KernelSharedState::ApplicationLaunchPhase::Launching;
                state.foreground_application_attempt_process_id = process_id;
                release_application_fullscreen_suppression_locked(
                    state, process_id);
                completion.resume_process_id = process_id;
            }
        } else {
            state.held_application_launch.reset();
        }
        if (!completion.resume_process_id &&
            !completion.completes_interrupted_home_exit &&
            retained_lock_process_id) {
            // Lock suspends the already-active scene without destroying its
            // event route. A completed unlock must promote that same resident
            // scene even when no launch/lifecycle callback follows; otherwise
            // its retained pixels return while all later touches continue to
            // route to SpringBoard.
            const auto process_id = *retained_lock_process_id;
            if (auto* attempt = launch_attempt_locked(state, process_id);
                attempt && !attempt_interrupted(*attempt)) {
                attempt->phase =
                    KernelSharedState::ApplicationLaunchPhase::Launching;
                state.foreground_application_attempt_process_id = process_id;
                state.application_touch_suspended = true;
                state.application_suspension_reason =
                    KernelSharedState::ApplicationSuspensionReason::Lock;
                state.suspended_application_scene_process_id = process_id;
                release_application_fullscreen_suppression_locked(
                    state, process_id);
                completion.resume_process_id = process_id;
            }
        }
        return completion;
    }

    KernelSharedState::ApplicationLaunchAttempt& begin_launch_attempt_locked(
        KernelSharedState& state, std::uint32_t process_id,
        std::uint64_t origin_touch_sequence,
        KernelSharedState::ApplicationLaunchOrigin origin)
    {
        // A foreground application can ask SpringBoard to open another ordinary
        // application (for example through the system URL launcher). Such a
        // spawn has no SpringBoard icon touch sequence, but it is still a real
        // foreground intent. Keep lookup-only/background work suspended while
        // accepting this generic process-owned handoff.
        const auto active_application_route =
            has_active_application_route_locked(state);
        const auto pending_application_handoff =
            state.pending_application_handoff_process_id && [&state] {
                const auto process = state.processes.find(
                    *state.pending_application_handoff_process_id);
                return process != state.processes.end() &&
                       !process->second.exited &&
                       is_application_executable_path(
                           process->second.executable_path);
            }();
        const auto programmatic_foreground_spawn =
            origin == KernelSharedState::ApplicationLaunchOrigin::Spawn &&
            origin_touch_sequence == 0U && active_application_route;
        const auto handoff_foreground_spawn =
            origin == KernelSharedState::ApplicationLaunchOrigin::Spawn &&
            origin_touch_sequence == 0U && pending_application_handoff;
        auto phase = origin_touch_sequence == 0U &&
                             !programmatic_foreground_spawn &&
                             !handoff_foreground_spawn
                         ? KernelSharedState::ApplicationLaunchPhase::Suspended
                         : KernelSharedState::ApplicationLaunchPhase::Launching;
        const auto cancelled_by_home =
            origin_touch_sequence != 0U &&
            state.last_home_launch_barrier_sequence != 0U &&
            origin_touch_sequence < state.last_home_launch_barrier_sequence;
        const auto held_origin =
            pending_held_application_origin_locked(state, process_id);
        if (cancelled_by_home) {
            phase = KernelSharedState::ApplicationLaunchPhase::InterruptedHome;
        } else if (held_origin && *held_origin == origin_touch_sequence) {
            phase = KernelSharedState::ApplicationLaunchPhase::HeldLock;
        } else if (state.application_launch_barrier &&
                   state.application_launch_barrier->reason ==
                       KernelSharedState::ApplicationSuspensionReason::Lock &&
                   origin_touch_sequence <
                       state.application_launch_barrier->input_sequence) {
            phase = KernelSharedState::ApplicationLaunchPhase::Suspended;
        } else if (origin_is_unlock_touch_locked(
                       state, origin_touch_sequence)) {
            phase = KernelSharedState::ApplicationLaunchPhase::Suspended;
        }
        auto [attempt, inserted] =
            state.application_launch_attempts.insert_or_assign(process_id,
                KernelSharedState::ApplicationLaunchAttempt {
                    allocate_application_launch_token_locked(state),
                    origin_touch_sequence, origin, phase,
                    programmatic_foreground_spawn || handoff_foreground_spawn });
        static_cast<void>(inserted);
        const auto foreground_transition_phase =
            attempt->second.phase ==
                KernelSharedState::ApplicationLaunchPhase::Launching ||
            attempt->second.phase ==
                KernelSharedState::ApplicationLaunchPhase::Active ||
            attempt->second.phase ==
                KernelSharedState::ApplicationLaunchPhase::HeldLock ||
            attempt->second.foreground_handoff;
        if (foreground_transition_phase) {
            std::optional<KernelSharedState::ForegroundTransitionProcess>
                source;
            if (state.active_application_scene &&
                state.active_application_scene->process_id != process_id) {
                source = state.process_identity_locked(
                    state.active_application_scene->process_id);
            }
            state.begin_foreground_transition_locked(attempt->second.token,
                origin_touch_sequence, std::move(source),
                state.process_identity_locked(process_id));
            if (origin == KernelSharedState::ApplicationLaunchOrigin::Spawn)
                state.mark_foreground_transition_locked(
                    KernelSharedState::ForegroundTransitionMilestone::Spawned,
                    process_id);
        }
        if (attempt->second.phase ==
                KernelSharedState::ApplicationLaunchPhase::Launching ||
            attempt->second.phase ==
                KernelSharedState::ApplicationLaunchPhase::Active) {
            release_application_fullscreen_suppression_locked(
                state, process_id);
            state.foreground_application_attempt_process_id = process_id;
        } else if (attempt_held_by_lock(attempt->second)) {
            suppress_application_fullscreen_surfaces_locked(state, process_id);
            state.foreground_application_attempt_process_id = process_id;
            bind_held_launch_locked(state, process_id, attempt->second);
        } else {
            if (attempt_interrupted(attempt->second) &&
                !attempt_is_home_exit_target_locked(
                    state, process_id, attempt->second)) {
                suppress_application_fullscreen_surfaces_locked(
                    state, process_id);
            } else {
                release_application_fullscreen_suppression_locked(
                    state, process_id);
            }
            if (state.foreground_application_attempt_process_id == process_id)
                state.foreground_application_attempt_process_id.reset();
        }
        return attempt->second;
    }

    bool foreground_transition_attempt(
        const KernelSharedState::ApplicationLaunchAttempt& attempt)
    {
        return attempt.phase ==
                   KernelSharedState::ApplicationLaunchPhase::Launching ||
               attempt.phase ==
                   KernelSharedState::ApplicationLaunchPhase::Active ||
               attempt.phase ==
                   KernelSharedState::ApplicationLaunchPhase::HeldLock ||
               attempt.foreground_handoff;
    }

    void ensure_foreground_transition_snapshot_locked(KernelSharedState& state,
        std::uint32_t process_id,
        const KernelSharedState::ApplicationLaunchAttempt& attempt,
        bool force_foreground, bool mark_spawned)
    {
        // A lifecycle/scene rendezvous is the authoritative foreground decision
        // for the rare path where a process-owned attempt was initially
        // Suspended. The normal launch path remains gated by the causal attempt
        // phase.
        if (!force_foreground && !foreground_transition_attempt(attempt))
            return;
        const auto destination = state.process_identity_locked(process_id);
        if (!destination)
            return;
        std::optional<KernelSharedState::ForegroundTransitionProcess> source;
        if (state.active_application_scene &&
            state.active_application_scene->process_id != process_id) {
            source = state.process_identity_locked(
                state.active_application_scene->process_id);
        }
        state.begin_foreground_transition_locked(attempt.token,
            attempt.origin_touch_sequence, std::move(source), destination);
        if (mark_spawned ||
            attempt.origin ==
                KernelSharedState::ApplicationLaunchOrigin::Spawn) {
            state.mark_foreground_transition_locked(
                KernelSharedState::ForegroundTransitionMilestone::Spawned,
                process_id);
        }
    }

    void record_resident_lookup_locked(KernelSharedState& state,
        std::uint32_t process_id, std::uint64_t origin_touch_sequence)
    {
        // Unlock may cause SpringBoard to probe resident application services.
        // It is never a foreground selection, so preserve an exact existing
        // token (or leave a prewarmed process without one) until a later icon
        // gesture.
        if (origin_is_unlock_touch_locked(state, origin_touch_sequence))
            return;
        if (const auto* existing = launch_attempt_locked(state, process_id)) {
            // Repeated lookups caused by one icon/unlock gesture are one
            // intent. In particular, unlock-triggered lookups must retain the
            // HeldLock token.
            if (existing->origin_touch_sequence == origin_touch_sequence) {
                bind_held_launch_locked(state, process_id, *existing);
                if (state.springboard_pending_launch_touch_sequence ==
                    origin_touch_sequence) {
                    state.springboard_pending_launch_touch_sequence = 0U;
                }
                return;
            }
            const auto owns_live_foreground_route =
                !state.application_touch_suspended &&
                object_owned_by_process_locked(
                    state, state.active_application_event_object, process_id);
            if ((existing->phase ==
                        KernelSharedState::ApplicationLaunchPhase::Launching &&
                    state.foreground_application_attempt_process_id ==
                        process_id) ||
                (existing->phase ==
                        KernelSharedState::ApplicationLaunchPhase::Active &&
                    owns_live_foreground_route) ||
                existing->phase ==
                    KernelSharedState::ApplicationLaunchPhase::HeldLock) {
                return;
            }
        }
        static_cast<void>(begin_launch_attempt_locked(state, process_id,
            origin_touch_sequence,
            KernelSharedState::ApplicationLaunchOrigin::EventServiceLookup));
        if (state.springboard_pending_launch_touch_sequence ==
            origin_touch_sequence) {
            state.springboard_pending_launch_touch_sequence = 0U;
        }
    }

    void apply_launch_barrier_locked(KernelSharedState& state,
        KernelSharedState::ApplicationSuspensionReason reason,
        std::uint64_t input_sequence,
        std::optional<std::uint32_t> sampleable_home_exit_process_id)
    {
        if (reason == KernelSharedState::ApplicationSuspensionReason::Home)
            state.pending_application_launch_touch_sequence.reset();
        const auto prior_held_application_launch =
            state.held_application_launch;
        state.application_launch_barrier =
            KernelSharedState::ApplicationLaunchBarrier { reason,
                input_sequence, std::nullopt };
        // A Home/Lock barrier supersedes an incomplete App-to-App transition.
        // Do not let a later process spawn consume a foreground intent that the
        // user has already interrupted.
        state.pending_application_handoff_process_id.reset();
        state.interrupted_home_exit_lock_sequence.reset();

        if (reason == KernelSharedState::ApplicationSuspensionReason::Home) {
            state.last_home_launch_barrier_sequence = std::max(
                state.last_home_launch_barrier_sequence, input_sequence);
            state.held_application_launch.reset();
            state.springboard_pending_launch_touch_sequence = 0U;
            for (auto& [process_id, attempt] :
                state.application_launch_attempts) {
                const auto selected =
                    state.foreground_application_attempt_process_id ==
                    process_id;
                if (selected &&
                    (attempt.phase == KernelSharedState::
                                          ApplicationLaunchPhase::Launching ||
                        attempt.phase ==
                            KernelSharedState::ApplicationLaunchPhase::
                                HeldLock) &&
                    attempt.origin_touch_sequence < input_sequence) {
                    attempt.phase = KernelSharedState::ApplicationLaunchPhase::
                        InterruptedHome;
                    // SpringBoard may defer Home until the App publishes its
                    // first real frame. Keep that exact outgoing surface
                    // sampleable for the native shrink animation; foreground
                    // authorization, not black pixels, prevents the cancelled
                    // App from taking ownership again.
                    if (sampleable_home_exit_process_id == process_id) {
                        release_application_fullscreen_suppression_locked(
                            state, process_id);
                    } else {
                        suppress_application_fullscreen_surfaces_locked(
                            state, process_id);
                    }
                    state.foreground_application_attempt_process_id.reset();
                } else if (attempt.phase !=
                           KernelSharedState::ApplicationLaunchPhase::Active) {
                    if (attempt.phase ==
                            KernelSharedState::ApplicationLaunchPhase::
                                Launching &&
                        attempt.origin_touch_sequence < input_sequence) {
                        attempt.phase = KernelSharedState::
                            ApplicationLaunchPhase::Suspended;
                    }
                    if (attempt_interrupted(attempt) &&
                        sampleable_home_exit_process_id != process_id) {
                        suppress_application_fullscreen_surfaces_locked(
                            state, process_id);
                    } else {
                        release_application_fullscreen_suppression_locked(
                            state, process_id);
                    }
                }
            }
            return;
        }

        const auto active_foreground =
            !state.application_touch_suspended &&
            state.active_application_event_object != 0U &&
            state.active_application_scene &&
            state.active_application_scene->event_object ==
                state.active_application_event_object &&
            object_owned_by_process_locked(state,
                state.active_application_event_object,
                state.active_application_scene->process_id);

        std::optional<std::uint32_t> selected_process_id;
        if (state.foreground_application_attempt_process_id) {
            const auto attempt = state.application_launch_attempts.find(
                *state.foreground_application_attempt_process_id);
            if (attempt != state.application_launch_attempts.end() &&
                (attempt->second.phase ==
                        KernelSharedState::ApplicationLaunchPhase::Launching ||
                    attempt->second.phase ==
                        KernelSharedState::ApplicationLaunchPhase::HeldLock) &&
                attempt->second.origin_touch_sequence < input_sequence) {
                selected_process_id = attempt->first;
            }
        }

        state.held_application_launch.reset();
        if (!active_foreground) {
            auto gesture_origin = std::uint64_t { };
            if (selected_process_id) {
                gesture_origin =
                    state.application_launch_attempts.at(*selected_process_id)
                        .origin_touch_sequence;
            } else if (prior_held_application_launch &&
                       prior_held_application_launch->origin_touch_sequence !=
                           0U &&
                       prior_held_application_launch->origin_touch_sequence >=
                           state.last_home_launch_barrier_sequence) {
                gesture_origin =
                    prior_held_application_launch->origin_touch_sequence;
            } else if (!springboard_alert_owns_input_locked(state) &&
                       !state.springboard_unlock_touch_pending &&
                       !state.springboard_unlock_touch_active) {
                gesture_origin =
                    state.springboard_pending_launch_touch_sequence;
                if (gesture_origin == 0U)
                    gesture_origin =
                        state.springboard_enqueued_active_touch_begin_sequence;
                if (gesture_origin == 0U)
                    gesture_origin =
                        state.springboard_active_touch_begin_sequence;
                if (gesture_origin == 0U &&
                    state.springboard_enqueued_last_touch_begin_sequence !=
                        0U &&
                    state.springboard_enqueued_last_touch_end_sequence <
                        input_sequence &&
                    input_sequence -
                            state
                                .springboard_enqueued_last_touch_end_sequence <=
                        2U) {
                    gesture_origin =
                        state.springboard_enqueued_last_touch_begin_sequence;
                }
            }
            if (gesture_origin != 0U && gesture_origin < input_sequence &&
                gesture_origin >= state.last_home_launch_barrier_sequence) {
                state.held_application_launch =
                    KernelSharedState::HeldApplicationLaunch { gesture_origin,
                        input_sequence, 0U, 0U, 0U };
            }
        }

        for (auto& [process_id, attempt] : state.application_launch_attempts) {
            if (attempt.phase ==
                KernelSharedState::ApplicationLaunchPhase::Active)
                continue;
            if (attempt_interrupted(attempt)) {
                // A Lock that follows Home must not turn the already-outgoing
                // snapshot black while SpringBoard finishes the exit behind the
                // lock screen.
                if (sampleable_home_exit_process_id == process_id) {
                    release_application_fullscreen_suppression_locked(
                        state, process_id);
                } else {
                    suppress_application_fullscreen_surfaces_locked(
                        state, process_id);
                }
                if (state.foreground_application_attempt_process_id ==
                    process_id)
                    state.foreground_application_attempt_process_id.reset();
                continue;
            }
            if (selected_process_id == process_id &&
                attempt.origin_touch_sequence < input_sequence &&
                attempt.origin_touch_sequence >=
                    state.last_home_launch_barrier_sequence) {
                attempt.phase =
                    KernelSharedState::ApplicationLaunchPhase::HeldLock;
                suppress_application_fullscreen_surfaces_locked(
                    state, process_id);
                state.held_application_launch =
                    KernelSharedState::HeldApplicationLaunch {
                        attempt.origin_touch_sequence, input_sequence,
                        process_id, attempt.token, 0U
                    };
                state.foreground_application_attempt_process_id = process_id;
                continue;
            }
            if (attempt.phase ==
                    KernelSharedState::ApplicationLaunchPhase::Launching &&
                attempt.origin_touch_sequence < input_sequence)
                attempt.phase =
                    KernelSharedState::ApplicationLaunchPhase::Suspended;
            release_application_fullscreen_suppression_locked(
                state, process_id);
            if (state.foreground_application_attempt_process_id == process_id)
                state.foreground_application_attempt_process_id.reset();
        }
    }

    void suspend_interrupted_process_locked(KernelSharedState& state,
        std::uint32_t process_id,
        KernelSharedState::ApplicationSuspensionReason reason,
        SceneCoordinator* scenes)
    {
        if (scenes)
            scenes->suspend_client_scene(process_id);

        const auto owns_global_scene =
            state.active_application_scene &&
            state.active_application_scene->process_id == process_id;
        const auto owns_global_route = object_owned_by_process_locked(
            state, state.active_application_event_object, process_id);
        if (!owns_global_scene && !owns_global_route)
            return;

        state.application_touch_suspended = true;
        state.application_suspension_reason = reason;
        state.suspended_application_scene_process_id = process_id;
    }

    void maintain_home_exit_process_locked(KernelSharedState& state,
        std::uint32_t process_id, SceneCoordinator* scenes)
    {
        release_application_fullscreen_suppression_locked(state, process_id);
        state.application_touch_suspended = true;
        state.application_suspension_reason =
            KernelSharedState::ApplicationSuspensionReason::Home;
        state.suspended_application_scene_process_id = process_id;
        if (scenes)
            scenes->begin_client_scene_exit(process_id);

        auto event_object = std::uint32_t { };
        if (const auto pending = state.mach_port_objects.lookup(
                state.pending_application_event_object);
            pending && pending->receive_owner == process_id) {
            event_object = state.pending_application_event_object;
        } else if (state.active_application_scene &&
                   state.active_application_scene->process_id == process_id) {
            event_object = state.active_application_scene->event_object;
        }
        if (event_object == 0U)
            return;

        std::optional<KernelSharedState::ApplicationTouchTransform> transform;
        if (state.latest_application_scene_transform &&
            state.latest_application_scene_transform->process_id ==
                process_id) {
            transform = state.latest_application_scene_transform->transform;
        } else if (const auto cached =
                       state.application_scene_transforms.find(process_id);
            cached != state.application_scene_transforms.end()) {
            transform = cached->second;
        } else if (state.active_application_scene &&
                   state.active_application_scene->process_id == process_id) {
            transform = state.active_application_scene->touch_transform;
        }
        state.active_application_scene =
            KernelSharedState::ActiveApplicationScene { process_id,
                event_object, transform };
        state.active_application_event_object = event_object;
    }

    void complete_home_transition_locked(KernelSharedState& state,
        std::uint32_t process_id, SceneCoordinator* scenes)
    {
        if (scenes)
            scenes->suspend_client_scene(process_id);
        if (state.active_application_scene &&
            state.active_application_scene->process_id == process_id) {
            state.active_application_scene.reset();
        }
        if (object_owned_by_process_locked(
                state, state.active_application_event_object, process_id)) {
            state.active_application_event_object = 0U;
        }
        if (object_owned_by_process_locked(
                state, state.pending_application_event_object, process_id)) {
            state.pending_application_event_object = 0U;
        }
        if (auto* attempt = launch_attempt_locked(state, process_id); attempt) {
            attempt->phase =
                KernelSharedState::ApplicationLaunchPhase::Suspended;
        }
        if (state.latest_application_scene_transform &&
            state.latest_application_scene_transform->process_id ==
                process_id) {
            state.latest_application_scene_transform.reset();
        }
        std::erase_if(state.application_scene_context_owners,
            [process_id](
                const auto& owner) { return owner.second == process_id; });
        if (state.held_application_launch &&
            state.held_application_launch->process_id == process_id) {
            state.held_application_launch.reset();
        }
        if (state.foreground_application_attempt_process_id == process_id)
            state.foreground_application_attempt_process_id.reset();
        release_application_fullscreen_suppression_locked(state, process_id);
        state.application_touch_suspended = false;
        state.application_suspension_reason =
            KernelSharedState::ApplicationSuspensionReason::None;
        state.suspended_application_scene_process_id.reset();
    }

} // namespace

void register_springboard_alert_observers(UserlandHleRegistry& registry,
    std::function<void(std::uint32_t, SpringBoardAlertObservation)> observer)
{
    registry.register_objc_instance_method(std::string { springboard_image },
        "SBAlertItemsController",
        "activateAlertItem:", "-[SBAlertItemsController activateAlertItem:]",
        [observer](UserlandHleCall& call) {
            const auto object = call.argument(2);
            observer(object, SpringBoardAlertObservation::ActivationBegan);
            call.resume_original_persistently();
        });
    registry.register_objc_instance_method(std::string { springboard_image },
        "SBAwayController",
        "wantsToHandleAlert:", "-[SBAwayController wantsToHandleAlert:]",
        [observer](UserlandHleCall& call) {
            const auto object = call.argument(2);
            call.resume_original_persistently(
                [observer, object](UserlandHleCall& completed) {
                    observer(object,
                        completed.argument(0) != 0U
                            ? SpringBoardAlertObservation::ClassifiedLockScreen
                            : SpringBoardAlertObservation::
                                  ClassifiedApplicationOverlay);
                });
        });
    constexpr std::array<std::string_view, 3> deactivation_selectors {
        "deactivateAlertItem:", "deactivateAlertItem:reason:",
        "_deactivateAlertItem:reason:"
    };
    for (const auto selector : deactivation_selectors) {
        registry.register_objc_instance_method(
            std::string { springboard_image }, "SBAlertItemsController",
            std::string { selector },
            "-[SBAlertItemsController " + std::string { selector } + "]",
            [observer](UserlandHleCall& call) {
                const auto object = call.argument(2);
                call.resume_original_persistently(
                    [observer, object](UserlandHleCall& completed) {
                        static_cast<void>(completed);
                        observer(
                            object, SpringBoardAlertObservation::Deactivated);
                    });
            });
    }
}

void register_springboard_lock_observer(
    UserlandHleRegistry& registry, std::function<void(bool)> observer)
{
    registry.register_objc_instance_method(std::string { springboard_image },
        "SBAwayController", "activate", "-[SBAwayController activate]",
        [observer](UserlandHleCall& call) {
            call.resume_original_persistently(
                [observer](UserlandHleCall& completed) {
                    static_cast<void>(completed);
                    observer(true);
                });
        });
    registry.register_objc_instance_method(std::string { springboard_image },
        "SBAwayController", "deactivate", "-[SBAwayController deactivate]",
        [observer](UserlandHleCall& call) {
            call.resume_original_persistently(
                [observer](UserlandHleCall& completed) {
                    if (completed.argument(0) != 0U)
                        observer(false);
                });
        });
}

void register_application_suspension_observer(UserlandHleRegistry& registry,
    std::function<void(std::uint32_t, bool)> observer,
    std::function<void(std::uint32_t)> under_lock_observer)
{
    const auto native_under_lock_observer = under_lock_observer;
    registry.register_objc_instance_method(std::string { ui_kit_image },
        "UIApplication", "applicationWillSuspendUnderLock",
        "-[UIApplication applicationWillSuspendUnderLock]",
        [observer = native_under_lock_observer](UserlandHleCall& call) {
            const auto process_id = call.process_id();
            call.resume_original_persistently(
                [observer, process_id](UserlandHleCall& completed) {
                    static_cast<void>(completed);
                    if (observer)
                        observer(process_id);
                });
        });
    registry.register_objc_instance_method(std::string { ui_kit_image },
        "UIApplication",
        "_setSuspendedUnderLock:", "-[UIApplication _setSuspendedUnderLock:]",
        [observer = std::move(under_lock_observer)](UserlandHleCall& call) {
            const auto process_id = call.process_id();
            const auto suspended = call.argument(2) != 0U;
            call.resume_original_persistently(
                [observer, process_id, suspended](UserlandHleCall& completed) {
                    static_cast<void>(completed);
                    // Under-lock resume is completed by the native unlock
                    // gesture; only its entering edge establishes the Lock
                    // barrier here.
                    if (observer && suspended)
                        observer(process_id);
                });
        });
    registry.register_objc_instance_method(std::string { ui_kit_image },
        "UIApplication", "_setSuspended:", "-[UIApplication _setSuspended:]",
        [observer = std::move(observer)](UserlandHleCall& call) {
            const auto process_id = call.process_id();
            const auto suspended = call.argument(2) != 0U;
            call.resume_original_persistently(
                [observer, process_id, suspended](UserlandHleCall& completed) {
                    static_cast<void>(completed);
                    if (observer)
                        observer(process_id, suspended);
                });
        });
}

void record_springboard_alert_state(KernelSharedState& state,
    std::uint32_t object, SpringBoardAlertObservation observation)
{
    if (object == 0U)
        return;
    std::lock_guard lock { state.mach_mutex };
    using Presentation = KernelSharedState::SpringBoardAlertPresentation;
    switch (observation) {
    case SpringBoardAlertObservation::ActivationBegan:
        state.active_springboard_alert_items[object] = { Presentation::Pending,
            allocate_foreground_layer_sequence_locked(state) };
        break;
    case SpringBoardAlertObservation::ClassifiedLockScreen:
    case SpringBoardAlertObservation::ClassifiedApplicationOverlay:
        if (auto item = state.active_springboard_alert_items.find(object);
            item != state.active_springboard_alert_items.end() &&
            item->second.presentation == Presentation::Pending) {
            item->second.presentation =
                observation == SpringBoardAlertObservation::ClassifiedLockScreen
                    ? Presentation::LockScreen
                    : Presentation::ApplicationOverlay;
        }
        break;
    case SpringBoardAlertObservation::Deactivated:
        state.active_springboard_alert_items.erase(object);
        break;
    }
}

void record_springboard_lock_state(KernelSharedState& state, bool active)
{
    std::lock_guard lock { state.mach_mutex };
    state.springboard_lock_screen_active = active;
    if (!active) {
        const auto now = state.clock.now();
        for (auto& [connection_object, registration] :
            state.iokit_display_vsync) {
            // A notification port can outlive the firmware's callback. A
            // selector-off request withdraws the callout and refcon; waking
            // the panel must not turn that port into a null callback.
            if (registration.notification_port == 0U ||
                registration.async_reference
                    [iokit_abi::display_vsync::async_callout_index] == 0U ||
                registration.async_reference
                    [iokit_abi::display_vsync::async_refcon_index] == 0U)
                continue;
            // Preserve the valid callback window on the panel's fixed phase.
            registration.enabled = true;
            if (!registration.next_deadline ||
                *registration.next_deadline <= now) {
                registration.next_deadline = state.next_panel_pulse(now);
            }
            kernel_iokit::display::index_vsync_deadline_locked(
                state, connection_object);
        }
    }
    if (active) {
        const auto in_flight_touch_begin =
            state.springboard_enqueued_active_touch_begin_sequence != 0U
                ? state.springboard_enqueued_active_touch_begin_sequence
                : state.springboard_active_touch_begin_sequence;
        const auto completed_unlock_begin =
            state.springboard_unlock_touch_begin_sequence;
        const auto completed_unlock_end =
            state.springboard_unlock_touch_end_sequence;
        const auto completed_before_classification =
            in_flight_touch_begin == 0U && completed_unlock_begin != 0U &&
            completed_unlock_end >= completed_unlock_begin &&
            state.next_graphics_input_sequence != 0U &&
            completed_unlock_end == state.next_graphics_input_sequence - 1U &&
            valid_unlock_trajectory(state.springboard_unlock_touch_start_x,
                state.springboard_unlock_touch_start_y,
                state.springboard_unlock_touch_end_x,
                state.springboard_unlock_touch_end_y);
        if (completed_before_classification) {
            // A loaded SpringBoard can return from -activate only after the
            // native slider has already completed. Reconcile that stale
            // activation with the exact immediately preceding trajectory; it
            // must not turn the first desktop alert or icon tap into another
            // unlock gesture.
            state.springboard_lock_screen_active = false;
            state.springboard_unlock_touch_pending = false;
            state.springboard_unlock_touch_active = false;
            state.springboard_unlock_touch_begin_sequence =
                completed_unlock_begin;
            state.springboard_unlock_touch_end_sequence = completed_unlock_end;
            clear_springboard_enqueued_gesture_locked(state);
            static_cast<void>(
                complete_unlock_transition_locked(state, completed_unlock_end));
            return;
        }
        if (!state.springboard_unlock_touch_active &&
            in_flight_touch_begin != 0U) {
            // SBAwayController can finish activating after the firmware has
            // already consumed the slider's Down event. Adopt that exact
            // in-flight gesture instead of making its trailing Up arm another
            // unlock attempt.
            state.springboard_unlock_touch_pending = false;
            state.springboard_unlock_touch_active = true;
            state.springboard_unlock_touch_begin_sequence =
                in_flight_touch_begin;
        } else if (!state.springboard_unlock_touch_active) {
            state.springboard_unlock_touch_pending = true;
        }
        return;
    }
    if (state.springboard_pending_launch_touch_sequence ==
        state.springboard_unlock_touch_begin_sequence) {
        state.springboard_pending_launch_touch_sequence = 0U;
    }
    state.springboard_unlock_touch_pending = false;
    state.springboard_unlock_touch_active = false;
}

std::optional<std::uint32_t> event_type(std::span<const std::byte> message)
{
    constexpr std::size_t event_type_offset =
        darwin::mig_wire::message_header_size;
    if (message.size() < event_type_offset + sizeof(std::uint32_t) ||
        read_word(message, darwin::mig_wire::header_identifier_offset) !=
            graphics_event_message_id) {
        return std::nullopt;
    }
    return read_word(message, event_type_offset);
}

bool forwarded_touch_locked(const KernelSharedState& state,
    const KernelSharedState::MachMessage& message,
    std::uint32_t destination, std::uint32_t receiver)
{
    constexpr std::uint32_t hand_event = 3001;
    if (!destination || destination != state.active_application_event_object ||
        state.application_touch_suspended || !message.sender_pid ||
        message.sender_pid == receiver || message.graphics_input_sequence != 0U ||
        event_type(message.bytes) != hand_event)
        return false;

    const auto route = state.application_event_objects_by_process.find(receiver);
    const auto service = state.bootstrap_service_objects.find(
        std::string { system_event_service });
    if (route == state.application_event_objects_by_process.end() ||
        route->second != destination ||
        service == state.bootstrap_service_objects.end() ||
        !object_owned_by_process_locked(state, destination, receiver) ||
        !object_owned_by_process_locked(state, service->second, message.sender_pid))
        return false;

    const auto sender = state.processes.find(message.sender_pid);
    const auto application = state.processes.find(receiver);
    if (sender == state.processes.end() || sender->second.exited ||
        application == state.processes.end() || application->second.exited)
        return false;

    // The hand record must contain at least one complete path. The receiver's
    // detected ABI determines the sizes of all three variable wire layouts.
    constexpr auto header = darwin::mig_wire::message_header_size;
    const auto& abi = GraphicsServicesInputAbi::for_abi(
        application->second.graphics_input_abi);
    const auto base = header + abi.event_record_size;
    if (!abi.path_info_size ||
        message.bytes.size() < base + abi.hand_info_size + abi.path_info_size ||
        read_word(message.bytes, darwin::mig_wire::header_size_offset) != message.bytes.size())
        return false;
    const auto info_size = message.bytes.size() - base;
    return info_size == read_word(message.bytes, header + abi.record_info_size_offset) &&
           (info_size - abi.hand_info_size) % abi.path_info_size == 0;
}

void record_bootstrap_lookup_locked(KernelSharedState& state,
    std::uint32_t reply_object, std::string_view service_name,
    std::uint32_t requester_process_id)
{
    if (reply_object != 0 && !service_name.empty()) {
        const auto origin_touch_sequence =
            springboard_launch_origin_touch_sequence_locked(state);
        // The lookup observer receives a PID. Only a sole live thread
        // identifies the caller unambiguously. Never guess from reply-port
        // ownership, which is task-wide.
        const auto task = state.task_thread_port_objects.find(requester_process_id);
        const auto origin = task != state.task_thread_port_objects.end() && task->second.size() == 1
            ? task->second.begin()->second : 0U;
        state.pending_bootstrap_service_requests[reply_object].push_back(
            KernelSharedState::PendingBootstrapServiceRequest {
                KernelSharedState::PendingBootstrapServiceRequest::Kind::Lookup,
                std::string { service_name }, requester_process_id,
                origin_touch_sequence,
                process_is_springboard_locked(state, requester_process_id) &&
                    !state.springboard_unlock_touch_pending &&
                    !state.springboard_unlock_touch_active &&
                    origin_touch_sequence != 0U, origin });
    }
}

void record_bootstrap_check_in_locked(KernelSharedState& state,
    std::uint32_t reply_object, std::string_view service_name,
    std::uint32_t requester_process_id)
{
    if (reply_object == 0 || service_name.empty())
        return;
    state.pending_bootstrap_service_requests[reply_object].push_back(
        KernelSharedState::PendingBootstrapServiceRequest {
            KernelSharedState::PendingBootstrapServiceRequest::Kind::CheckIn,
            std::string { service_name }, requester_process_id, 0, false });
}

void record_bootstrap_registration_locked(
    KernelSharedState& state, std::string_view service_name)
{
    if (service_name.empty())
        return;
    auto& generation =
        state.bootstrap_service_generations[std::string { service_name }];
    ++generation;
    if (generation == 0U)
        generation = 1U;
    if (state.io_object_generation)
        state.note_io_event_transition();
}

ServiceResolution record_bootstrap_reply_locked(KernelSharedState& state,
    std::uint32_t reply_object,
    std::span<const KernelSharedState::MachMessage::PortTransfer> transfers,
    std::uint32_t receiver_process_id, SceneCoordinator* scenes)
{
    const auto pending =
        state.pending_bootstrap_service_requests.find(reply_object);
    if (pending == state.pending_bootstrap_service_requests.end() ||
        pending->second.empty()) {
        return { };
    }

    const auto request = std::move(pending->second.front());
    pending->second.pop_front();
    if (pending->second.empty())
        state.pending_bootstrap_service_requests.erase(pending);
    const auto service_name = request.service_name;
    const auto check_in =
        request.kind ==
        KernelSharedState::PendingBootstrapServiceRequest::Kind::CheckIn;
    const auto expected_right = check_in ? xnu::ipc::Right::Receive
                                         : xnu::ipc::Right::Send;
    const auto service = std::find_if(transfers.begin(), transfers.end(),
        [expected_right](const auto& transfer) {
            return transfer.right == expected_right;
        });
    const auto reply_port = state.mach_port_objects.lookup(reply_object);
    const auto receiver = reply_port && reply_port->receive_owner != 0U
                              ? reply_port->receive_owner
                              : receiver_process_id;
    if (service == transfers.end()) {
        if (!check_in && receiver != 0U && receiver == request.requester_process_id &&
            request.requester_thread_object) {
            const auto generation =
                state.bootstrap_service_generations[service_name];
            state.pending_bootstrap_retries[receiver] =
                PendingTimer::BootstrapRetry { service_name, generation, request.requester_thread_object };
        }
        return ServiceResolution { 0, 0, false, service_name };
    }
    if (!check_in && receiver != 0U) {
        const auto retry = state.pending_bootstrap_retries.find(receiver);
        if (retry != state.pending_bootstrap_retries.end() &&
            retry->second.service_name == service_name) {
            state.pending_bootstrap_retries.erase(retry);
        }
    }

    // Keep the firmware-resolved service object available to protocol Profiles.
    // The object is refreshed on every successful bootstrap reply so a service
    // generation cannot leave a stale remote-renderer rendezvous behind.
    state.bootstrap_service_objects[service_name] = service->object;

    std::size_t flushed = 0;
    bool application_event_port = false;
    if (service_name == system_event_service) {
        while (!state.pending_graphics_system_events.empty()) {
            const auto& input = state.pending_graphics_system_events.front();
            queue_simple_event_locked(state, service->object,
                input.system_event_type, input.input_sequence, input.input_kind);
            state.pending_graphics_system_events.pop_front();
            ++flushed;
        }
    } else if (const auto port =
                   state.mach_port_objects.lookup(service->object);
               !check_in && port) {
        const auto exact_springboard_request =
            request.requester_process_id == receiver &&
            process_is_springboard_locked(state, receiver);
        const auto exact_pending_gesture =
            request.application_launch_candidate &&
            state.springboard_pending_launch_touch_sequence != 0U &&
            state.springboard_pending_launch_touch_sequence ==
                request.origin_touch_sequence;
        const auto process = state.processes.find(port->receive_owner);
        if (process != state.processes.end() && !process->second.exited &&
            is_application_executable_path(process->second.executable_path)) {
            if (exact_springboard_request) {
                const auto* existing =
                    launch_attempt_locked(state, port->receive_owner);
                const auto exact_existing_intent =
                    existing &&
                    (request.origin_touch_sequence == 0U ||
                        existing->origin_touch_sequence ==
                            request.origin_touch_sequence) &&
                    (state.foreground_application_attempt_process_id ==
                            port->receive_owner ||
                        attempt_held_by_lock(*existing) ||
                        attempt_is_home_exit_target_locked(
                            state, port->receive_owner, *existing));
                const auto effective_origin_touch_sequence =
                    request.origin_touch_sequence != 0U
                        ? request.origin_touch_sequence
                    : exact_existing_intent ? existing->origin_touch_sequence
                                            : 0U;
                const auto exact_effective_pending_gesture =
                    exact_pending_gesture &&
                    request.origin_touch_sequence ==
                        effective_origin_touch_sequence;
                if (exact_existing_intent || exact_effective_pending_gesture) {
                    record_resident_lookup_locked(state, port->receive_owner,
                        effective_origin_touch_sequence);
                    const auto* attempt =
                        launch_attempt_locked(state, port->receive_owner);
                    const auto accepted_foreground_route =
                        attempt &&
                        attempt->origin_touch_sequence ==
                            effective_origin_touch_sequence &&
                        (state.foreground_application_attempt_process_id ==
                                port->receive_owner ||
                            attempt_held_by_lock(*attempt) ||
                            attempt_is_home_exit_target_locked(
                                state, port->receive_owner, *attempt));
                    if (accepted_foreground_route) {
                        if (state.pending_application_event_object !=
                                service->object &&
                            state.latest_application_scene_transform &&
                            state.latest_application_scene_transform
                                    ->process_id == port->receive_owner) {
                            state.latest_application_scene_transform.reset();
                        }
                        state.pending_application_event_object =
                            service->object;
                        state.application_event_objects_by_process[port
                                ->receive_owner] = service->object;
                        application_event_port = true;
                        // The scene and lifecycle event may precede the
                        // bootstrap reply. Recheck admission when the final
                        // process-owned event route becomes available too.
                        activate_resolved_application_locked(
                            state, port->receive_owner, scenes);
                    }
                }
            }
        } else if (exact_springboard_request && exact_pending_gesture) {
            state.pending_application_event_launches.insert_or_assign(
                service->object,
                KernelSharedState::PendingApplicationEventLaunch {
                    receiver, request.origin_touch_sequence });
        }
    }
    return ServiceResolution { service->object, flushed, application_event_port,
        service_name };
}

bool enqueue_text(
    KernelSharedState& state, std::string_view utf8, SceneCoordinator* scenes)
{
    std::lock_guard lock { state.mach_mutex };
    // Legacy applications expose a direct event port. Otherwise the native
    // event server owns frontmost routing (including alerts and lock policy).
    const auto text_object = text_event_object_locked(state, scenes);
    const auto system = state.bootstrap_service_objects.find(
        std::string { system_event_service });
    const auto workspace =
        state.bootstrap_service_objects.find("PurpleWorkspacePort");
    const auto native_workspace = !text_object &&
        system == state.bootstrap_service_objects.end() &&
        workspace != state.bootstrap_service_objects.end();
    const auto destination = text_object ? *text_object
        : system != state.bootstrap_service_objects.end() ? system->second
        : native_workspace ? workspace->second : 0U;
    if (destination == 0U)
        return false;
    const auto port = state.mach_port_objects.lookup(destination);
    if (!port)
        return false;
    const auto process = state.processes.find(port->receive_owner);
    if (process == state.processes.end() || process->second.exited)
        return false;
    const auto keyboard_profile = process->second.keyboard_wire_profile;
    const auto payloads =
        GraphicsServicesKeyboard::encode(utf8, keyboard_profile);
    if (!payloads)
        return false;
    const auto abi = keyboard_profile == KeyboardWireProfile::ScalarCompact
                         ? KernelSharedState::GraphicsInputAbi::Darwin9_0
                         : KernelSharedState::GraphicsInputAbi::Darwin11_0;
    const auto sequence = state.allocate_physical_input_sequence_locked();
    // This is committed text, not a held hardware key. UIKit's synthetic
    // character path consumes both phases, so a release would type it twice.
    for (const auto& payload : *payloads) {
        state.enqueue_mach_message_locked(destination,
            make_simple_event_message(destination, state.clock.now(),
                10U | (!text_object ? 0x20000U : 0U), sequence,
                KernelSharedState::MachMessage::GraphicsInputKind::None, abi,
                payload));
    }
    if (native_workspace) {
        state.enqueue_mach_message_locked(destination,
            make_simple_event_message(destination, state.clock.now(),
                GraphicsServicesInputAbi::for_abi(abi)
                    .idle_duration_reset_event_type,
                sequence,
                KernelSharedState::MachMessage::GraphicsInputKind::OtherSystem,
                abi));
    } else {
        queue_text_idle_reset_locked(state, sequence);
    }
    return true;
}

EnqueueResult enqueue_system_button(KernelSharedState& state,
    const SystemButtonInput& input, std::uint64_t* input_sequence)
{
    const auto input_kind = system_button_input_kind(input.button);
    std::lock_guard lock { state.mach_mutex };
    const auto sequence = state.allocate_physical_input_sequence_locked();
    if (input_sequence)
        *input_sequence = sequence;
    const auto service = state.bootstrap_service_objects.find(
        std::string { system_event_service });
    const auto destination =
        service == state.bootstrap_service_objects.end() ? 0U : service->second;
    const auto& profile = GraphicsServicesInputAbi::for_abi(
        system_graphics_input_abi_locked(state, destination));
    const auto event_type = profile.system_button_type(input);
    const auto consumer = state.hid_event_queue.consumer();
    const auto native_controls = consumer && consumer->client_delivery ==
        HidEventQueue::ClientDelivery::NativeQueues;
    // Native event-system clients own hardware controls even when firmware
    // also publishes the legacy GraphicsServices port.
    if ((native_controls || service == state.bootstrap_service_objects.end()) &&
        state.hid_event_queue.enqueue({ hid_button(input, native_controls),
            state.clock.now(), sequence })) {
        state.note_io_event_transition();
        return EnqueueResult::Queued;
    }
    if (service == state.bootstrap_service_objects.end()) {
        state.pending_graphics_system_events.push_back(
            KernelSharedState::PendingGraphicsSystemEvent {
                event_type, sequence, input_kind });
        return EnqueueResult::Deferred;
    }
    queue_simple_event_locked(
        state, service->second, event_type, sequence, input_kind);
    return EnqueueResult::Queued;
}

void record_lock_wake_request(KernelSharedState& state)
{
    std::lock_guard lock { state.mach_mutex };
    if (state.springboard_unlock_touch_pending ||
        state.springboard_unlock_touch_active) {
        return;
    }
    if (state.springboard_lock_screen_active == false)
        return;
    state.springboard_unlock_touch_pending = true;
}

namespace {

    void suspend_active_application_locked(KernelSharedState& state,
        KernelSharedState::ApplicationSuspensionReason reason,
        SceneCoordinator* scenes, std::uint64_t system_input_sequence)
    {
        if (system_input_sequence == 0U) {
            system_input_sequence = state.allocate_physical_input_sequence_locked();
        }
        if (reason == KernelSharedState::ApplicationSuspensionReason::Lock) {
            state.springboard_lock_screen_active = true;
            if (!state.springboard_unlock_touch_active)
                state.springboard_unlock_touch_pending = true;
        }
        const auto prior_home_exit_process_id =
            state.application_touch_suspended &&
                    state.application_suspension_reason ==
                        KernelSharedState::ApplicationSuspensionReason::Home
                ? state.suspended_application_scene_process_id
                : std::nullopt;

        std::optional<std::uint32_t> target_process_id;
        if (state.foreground_application_attempt_process_id) {
            const auto process = state.processes.find(
                *state.foreground_application_attempt_process_id);
            if (process != state.processes.end() && !process->second.exited &&
                launch_attempt_locked(
                    state, *state.foreground_application_attempt_process_id)) {
                target_process_id = process->first;
            } else {
                state.foreground_application_attempt_process_id.reset();
            }
        }

        std::optional<std::uint32_t> routed_process_id;
        if (const auto active_port = state.mach_port_objects.lookup(
                state.active_application_event_object)) {
            routed_process_id = active_port->receive_owner;
        }
        const auto active_process_id =
            state.active_application_scene
                ? std::optional<std::uint32_t> { state.active_application_scene
                          ->process_id }
                : routed_process_id;
        if (!target_process_id &&
            reason == KernelSharedState::ApplicationSuspensionReason::Lock &&
            state.application_touch_suspended &&
            state.application_suspension_reason ==
                KernelSharedState::ApplicationSuspensionReason::Home &&
            state.suspended_application_scene_process_id &&
            ((state.active_application_scene &&
                 state.active_application_scene->process_id ==
                     *state.suspended_application_scene_process_id) ||
                routed_process_id ==
                    state.suspended_application_scene_process_id)) {
            target_process_id = *state.suspended_application_scene_process_id;
        }
        if (!target_process_id && active_process_id &&
            state.active_application_event_object != 0U &&
            !state.application_touch_suspended &&
            (!scenes || scenes->client_scene_active(*active_process_id))) {
            target_process_id = active_process_id;
        }
        // Capture the exact selected token before Home updates the cancellation
        // watermark and clears foreground authorization. This narrow interval is
        // where SpringBoard has finished the opening animation but the App has not
        // yet published its first UI frame.
        const auto sampleable_home_exit_process_id =
            reason == KernelSharedState::ApplicationSuspensionReason::Home
                ? target_process_id ? target_process_id : prior_home_exit_process_id
                : prior_home_exit_process_id;
        apply_launch_barrier_locked(
            state, reason, system_input_sequence, sampleable_home_exit_process_id);
        if (reason == KernelSharedState::ApplicationSuspensionReason::Lock &&
            target_process_id && state.application_launch_barrier &&
            state.application_launch_barrier->input_sequence ==
                system_input_sequence) {
            state.application_launch_barrier->retained_process_id =
                *target_process_id;
        }

        // With no exact current target, the sequence barrier is sufficient. A later
        // SpringBoard spawn/lookup will create a PID-bound attempt and compare its
        // causal touch sequence with this barrier.
        if (!target_process_id)
            return;

        if (prior_home_exit_process_id == target_process_id) {
            state.interrupted_home_exit_lock_sequence = system_input_sequence;
        }
        state.application_touch_suspended = true;
        state.application_suspension_reason = reason;
        state.suspended_application_scene_process_id = *target_process_id;
        if (reason == KernelSharedState::ApplicationSuspensionReason::Home) {
            release_application_fullscreen_suppression_locked(
                state, *target_process_id);
        }
        if (scenes) {
            if (reason == KernelSharedState::ApplicationSuspensionReason::Home) {
                scenes->begin_client_scene_exit(*target_process_id);
            } else {
                scenes->suspend_client_scene(*target_process_id);
            }
        }
    }

} // namespace

void suspend_active_application(KernelSharedState& state,
    KernelSharedState::ApplicationSuspensionReason reason,
    SceneCoordinator* scenes, std::uint64_t system_input_sequence)
{
    std::lock_guard lock { state.mach_mutex };
    suspend_active_application_locked(
        state, reason, scenes, system_input_sequence);
}

void record_system_event_delivery_locked(KernelSharedState& state,
    std::uint32_t destination, std::uint32_t event_type, SceneCoordinator* scenes)
{
    const auto service = state.bootstrap_service_objects.find(
        std::string { system_event_service });
    if (service == state.bootstrap_service_objects.end() ||
        service->second != destination)
        return;
    const auto& profile = GraphicsServicesInputAbi::for_abi(
        graphics_input_abi_for_object_locked(state, destination));
    const auto home = event_type == profile.system_events.home[0];
    const auto lock = event_type == profile.system_events.lock[0];
    if ((!home && !lock) ||
        state.requested_display_power_state.value_or(1U) == 0U)
        return;
    if (home && !state.foreground_application_owns_home_locked() &&
        (state.springboard_unlock_touch_pending ||
            state.springboard_unlock_touch_active))
        return;
    // Firmware event producers (accessibility and other system services) own
    // the wire event. Apply the same scene barrier as physical input without
    // injecting a second button event.
    suspend_active_application_locked(state,
        home ? KernelSharedState::ApplicationSuspensionReason::Home
             : KernelSharedState::ApplicationSuspensionReason::Lock,
        scenes, 0U);
}

void complete_home_transition_after_present(KernelSharedState& state,
    std::uint32_t presenter_process_id, SceneCoordinator* scenes)
{
    std::lock_guard lock { state.mach_mutex };
    if (!process_is_springboard_locked(state, presenter_process_id) ||
        !state.application_touch_suspended ||
        state.application_suspension_reason !=
            KernelSharedState::ApplicationSuspensionReason::Home ||
        !state.suspended_application_scene_process_id) {
        return;
    }
    const auto process_id = *state.suspended_application_scene_process_id;
    // The first SpringBoard SwapEnd starts the animation; it is not an
    // ownership completion point. Keep any live, PID-bound attempt sampleable
    // until the ordered native background event. A later user gesture provides
    // a deterministic stale-exit fallback if that private event never arrives.
    const auto process = state.processes.find(process_id);
    if (launch_attempt_locked(state, process_id) &&
        process != state.processes.end() && !process->second.exited) {
        return;
    }
    complete_home_transition_locked(state, process_id, scenes);
}

void record_application_spawn(KernelSharedState& state,
    std::uint32_t sender_process_id, std::uint32_t process_id,
    std::string_view executable_path, std::span<const std::string> arguments,
    SceneCoordinator* scenes, bool force_foreground)
{
    std::lock_guard lock { state.mach_mutex };
    // Older SpringBoard launches fork through launchd and then SETEXEC in the
    // child, so that successful child has parent PID 1 rather than the
    // SpringBoard PID. Keep this exception causal: a SETEXEC application is
    // foreground-observable only while a physical touch or exact handoff is
    // still pending. A child created before the touch cannot claim it merely
    // because its background initialization delayed SETEXEC. Diagnostic input
    // completion is not foreground intent.
    // Ordinary/background launches retain the sender guard.
    const auto exact_foreground_handoff =
        state.foreground_application_attempt_process_id == process_id ||
        state.pending_application_handoff_process_id == process_id;
    const auto process = state.processes.find(process_id);
    const auto physical_launch_candidate =
        state.pending_application_launch_touch_sequence &&
        process != state.processes.end() &&
        process->second.incarnation >=
            state.pending_application_launch_incarnation_boundary;
    const auto causal_setexec_foreground =
        force_foreground &&
        (physical_launch_candidate || exact_foreground_handoff);
    if ((!process_is_springboard_locked(state, sender_process_id) &&
            !causal_setexec_foreground) ||
        process_id == 0U || !is_application_executable_path(executable_path) ||
        std::find(arguments.begin(), arguments.end(), "--suspended") !=
            arguments.end()) {
        return;
    }
    const auto physical_touch_sequence =
        state.pending_application_launch_touch_sequence;
    state.pending_application_launch_touch_sequence.reset();
    const auto held_origin =
        pending_held_application_origin_locked(state, process_id);
    const auto origin_touch_sequence = held_origin.value_or(
        physical_touch_sequence.value_or(
            springboard_launch_origin_touch_sequence_locked(state)));
    auto* attempt = launch_attempt_locked(state, process_id);
    if (!attempt || attempt->origin_touch_sequence != origin_touch_sequence) {
        attempt = &begin_launch_attempt_locked(state, process_id,
            origin_touch_sequence,
            KernelSharedState::ApplicationLaunchOrigin::Spawn);
    } else {
        bind_held_launch_locked(state, process_id, *attempt);
    }
    ensure_foreground_transition_snapshot_locked(
        state, process_id, *attempt, force_foreground, true);
    if (origin_touch_sequence == 0U &&
        state.pending_application_handoff_process_id) {
        state.pending_application_handoff_process_id.reset();
    }
    if (state.springboard_pending_launch_touch_sequence ==
        origin_touch_sequence) {
        state.springboard_pending_launch_touch_sequence = 0U;
    }
    if (attempt_is_home_exit_target_locked(state, process_id, *attempt)) {
        maintain_home_exit_process_locked(state, process_id, scenes);
    } else if ((attempt_interrupted(*attempt) ||
                   attempt_held_by_lock(*attempt)) &&
               scenes) {
        scenes->suspend_client_scene(process_id);
    }
}

namespace {

    void activate_resolved_application_locked(KernelSharedState& state,
        std::uint32_t process_id, SceneCoordinator* scenes)
    {
        const auto route_was_active =
            has_active_application_route_locked(state) &&
            state.active_application_scene->process_id == process_id;
        if (route_was_active &&
            (!scenes || scenes->client_scene_active(process_id))) {
            return;
        }
        auto* attempt = launch_attempt_locked(state, process_id);
        if (!attempt) {
            if (scenes)
                scenes->suspend_client_scene(process_id);
            return;
        }
        if (attempt_is_home_exit_target_locked(state, process_id, *attempt)) {
            maintain_home_exit_process_locked(state, process_id, scenes);
            return;
        }
        if (attempt_held_by_lock(*attempt) &&
            !resume_held_launch_after_unlock_locked(
                state, process_id, *attempt)) {
            if (scenes)
                scenes->suspend_client_scene(process_id);
            state.application_touch_suspended = true;
            state.application_suspension_reason =
                KernelSharedState::ApplicationSuspensionReason::Lock;
            state.suspended_application_scene_process_id = process_id;
            return;
        }
        if (attempt_interrupted(*attempt)) {
            suspend_interrupted_process_locked(
                state, process_id, interruption_reason(attempt->phase), scenes);
            return;
        }
        const auto process = state.processes.find(process_id);
        const auto valid_application =
            process != state.processes.end() && !process->second.exited &&
            is_application_executable_path(process->second.executable_path);
        if (!valid_application)
            return;
        const auto requests_userspace_prewarm =
            std::find(process->second.arguments.begin(),
                process->second.arguments.end(),
                "--suspended") != process->second.arguments.end();
        static_cast<void>(resolve_flattened_display_scene_locked(
            state, process_id, *attempt, requests_userspace_prewarm, scenes));
        const auto resumes_locked_scene =
            attempt->phase ==
                KernelSharedState::ApplicationLaunchPhase::Suspended &&
            state.application_touch_suspended &&
            state.application_suspension_reason ==
                KernelSharedState::ApplicationSuspensionReason::Lock &&
            state.suspended_application_scene_process_id == process_id;
        if (!attempt_authorized_for_foreground_locked(
                state, process_id, *attempt) &&
            !resumes_locked_scene) {
            if (scenes)
                scenes->suspend_client_scene(process_id);
            return;
        }
        if (different_foreground_attempt_locked(state, process_id)) {
            if (scenes)
                scenes->suspend_client_scene(process_id);
            return;
        }
        const auto scene_committed =
            scenes ? scenes->client_scene(process_id).has_value()
                   : state.active_application_scene &&
                         state.active_application_scene->touch_transform
                             .has_value();
        const auto owns_active_intent =
            state.active_application_scene &&
            state.active_application_scene->process_id == process_id;
        const auto event_object =
            application_event_object_for_process_locked(state, process_id)
                .value_or(0U);
        const auto preserves_committed_foreground =
            state.active_application_scene && !owns_active_intent &&
            state.active_application_event_object ==
                state.active_application_scene->event_object &&
            !state.application_touch_suspended &&
            (scenes ? scenes->client_scene_active(
                          state.active_application_scene->process_id)
                    : state.active_application_scene->touch_transform
                          .has_value());
        if (scene_committed && event_object != 0U && valid_application &&
            !preserves_committed_foreground &&
            (!requests_userspace_prewarm || owns_active_intent)) {
            // Some firmware builds bind the resident process first and only
            // later promote its Suspended attempt through this scene/event
            // rendezvous. Start the bounded observation at the point foreground
            // ownership is actually accepted, then fill milestones already
            // proven by this block.
            ensure_foreground_transition_snapshot_locked(
                state, process_id, *attempt, true, false);
            state.mark_foreground_transition_locked(
                KernelSharedState::ForegroundTransitionMilestone::
                    EventPortReady,
                process_id);
            state.mark_foreground_transition_locked(
                KernelSharedState::ForegroundTransitionMilestone::Lifecycle,
                process_id);
            state.mark_foreground_transition_locked(
                KernelSharedState::ForegroundTransitionMilestone::
                    SceneCommitted,
                process_id);
            std::optional<KernelSharedState::ApplicationTouchTransform>
                transform;
            if (const auto cached =
                    state.application_scene_transforms.find(process_id);
                cached != state.application_scene_transforms.end()) {
                transform = cached->second;
            } else if (owns_active_intent) {
                transform = state.active_application_scene->touch_transform;
            }
            state.active_application_scene =
                KernelSharedState::ActiveApplicationScene { process_id,
                    event_object, transform };
            state.active_application_event_object = event_object;
            state.application_touch_suspended = false;
            state.application_suspension_reason =
                KernelSharedState::ApplicationSuspensionReason::None;
            state.suspended_application_scene_process_id.reset();
            attempt->phase = KernelSharedState::ApplicationLaunchPhase::Active;
            if (!route_was_active)
                mark_application_layer_active_locked(state);
            clear_springboard_enqueued_gesture_locked(state);
            if (held_launch_matches_locked(state, process_id, *attempt))
                state.held_application_launch.reset();
            if (scenes)
                scenes->activate_client_scene(process_id);
        }
    }

    // A prewarmed application can receive its first lifecycle event only after
    // the lock slider has completed.  That event is the firmware's foreground
    // rendezvous for the application that was already rendering behind the
    // lock scene; it is not an icon-selection lookup and therefore has no
    // launch attempt to consume.  Bind a normal lifecycle-origin attempt to
    // this exact completed unlock so the existing scene admission path can
    // promote it without naming an application or page.
    bool promote_application_after_unlock_locked(
        KernelSharedState& state, std::uint32_t process_id)
    {
        if (state.springboard_lock_screen_active != false ||
            state.springboard_unlock_touch_pending ||
            state.springboard_unlock_touch_active ||
            state.springboard_unlock_touch_end_sequence == 0U ||
            state.springboard_pending_launch_touch_sequence != 0U ||
            has_active_application_route_locked(state) ||
            state.application_touch_suspended ||
            !application_event_object_for_process_locked(state, process_id)) {
            return false;
        }
        const auto process = state.processes.find(process_id);
        if (process == state.processes.end() || process->second.exited ||
            !is_application_executable_path(process->second.executable_path)) {
            return false;
        }
        const auto existing = launch_attempt_locked(state, process_id);
        if (existing && existing->phase !=
                            KernelSharedState::ApplicationLaunchPhase::Suspended) {
            return false;
        }
        auto& attempt = begin_launch_attempt_locked(state, process_id, 0U,
            KernelSharedState::ApplicationLaunchOrigin::ForegroundLifecycle);
        // The lifecycle event is already the post-unlock foreground proof.
        // Display timing may still be disabled while SpringBoard is handing
        // the panel back, so do not wait for the first VSync registration to
        // authorize this exact route; the normal scene/event checks below
        // still gate ownership.
        attempt.phase = KernelSharedState::ApplicationLaunchPhase::Launching;
        state.foreground_application_attempt_process_id = process_id;
        release_application_fullscreen_suppression_locked(state, process_id);
        ensure_foreground_transition_snapshot_locked(
            state, process_id, attempt, true, false);
        return true;
    }

} // namespace

void activate_resolved_application(KernelSharedState& state,
    std::uint32_t process_id, SceneCoordinator* scenes)
{
    std::lock_guard lock { state.mach_mutex };
    activate_resolved_application_locked(state, process_id, scenes);
}

void reset_application_scene_context(KernelSharedState& state,
    std::uint32_t render_process_id, std::uint32_t context)
{
    std::lock_guard lock { state.mach_mutex };
    state.application_scene_context_owners.erase(
        std::pair { render_process_id, context });
}

std::optional<std::uint32_t> record_application_scene_transform(
    KernelSharedState& state, std::uint32_t render_process_id,
    std::uint32_t context,
    const KernelSharedState::ApplicationTouchTransform& transform)
{
    if (!std::isfinite(transform.presentation_offset_x) ||
        !std::isfinite(transform.presentation_offset_y) ||
        !std::isfinite(transform.screen_origin_y)) {
        return std::nullopt;
    }
    std::lock_guard lock { state.mach_mutex };
    const auto context_key = std::pair { render_process_id, context };
    auto owner = state.application_scene_context_owners.find(context_key);
    // During early boot launchd can start the first UIKit client before
    // SpringBoard has delivered its event-port/lifecycle rendezvous.  The
    // client's own LayerKit transform is nevertheless a process-owned display
    // admission signal.  Bind a lifecycle attempt here so the normal scene
    // activation path can consume the transform and establish touch routing;
    // do not steal an already-resolved foreground route.
    if (!has_active_application_route_locked(state) &&
        state.application_suspension_reason ==
            KernelSharedState::ApplicationSuspensionReason::None) {
        // LayerKit may be serviced by a shared renderer (for example lsd),
        // so the caller PID is not necessarily the UIKit client's PID. When
        // that happens, use the pending event right as the capability-bound
        // client identity rather than dropping the first live transform.
        auto candidate_process_id = render_process_id;
        const auto render_process = state.processes.find(render_process_id);
        if (render_process == state.processes.end() ||
            !is_application_executable_path(
                render_process->second.executable_path)) {
            if (const auto pending = state.mach_port_objects.lookup(
                    state.pending_application_event_object);
                pending && pending->receive_owner != 0U) {
                candidate_process_id = pending->receive_owner;
            }
        }
        const auto process = state.processes.find(candidate_process_id);
        if (process != state.processes.end() && !process->second.exited &&
            is_application_executable_path(process->second.executable_path)) {
            auto* existing = launch_attempt_locked(state, candidate_process_id);
            auto& attempt = existing
                ? *existing
                : begin_launch_attempt_locked(state, candidate_process_id, 0U,
                      KernelSharedState::ApplicationLaunchOrigin::
                          ForegroundLifecycle);
            // A stale prewarm/lookup token must not mask the first live root;
            // the capability-bound pending event and transform re-authorize
            // this client while no other foreground route is active.
            attempt.phase =
                KernelSharedState::ApplicationLaunchPhase::Launching;
            state.foreground_application_attempt_process_id =
                candidate_process_id;
        }
    }
    const auto exact_scene_target = [&state](std::uint32_t candidate) {
        const auto* attempt = launch_attempt_locked(state, candidate);
        if (!attempt)
            return false;
        const auto exact_held_launch =
            attempt_held_by_lock(*attempt) &&
            held_launch_matches_locked(state, candidate, *attempt);
        const auto exact_home_exit =
            attempt_is_home_exit_target_locked(state, candidate, *attempt);
        return (attempt_authorized_for_foreground_locked(
                    state, candidate, *attempt) ||
                   exact_held_launch || exact_home_exit) &&
               !different_foreground_attempt_locked(state, candidate);
    };
    const auto exact_unbound_target =
        [&state, &exact_scene_target,
            render_process_id]() -> std::optional<std::uint32_t> {
        if (!process_is_springboard_locked(state, render_process_id))
            return std::nullopt;
        if (state.foreground_application_attempt_process_id &&
            exact_scene_target(
                *state.foreground_application_attempt_process_id)) {
            return state.foreground_application_attempt_process_id;
        }
        if (state.application_touch_suspended &&
            state.application_suspension_reason ==
                KernelSharedState::ApplicationSuspensionReason::Home &&
            state.suspended_application_scene_process_id &&
            exact_scene_target(*state.suspended_application_scene_process_id)) {
            return state.suspended_application_scene_process_id;
        }
        return std::nullopt;
    };

    std::uint32_t process_id { };
    if (owner != state.application_scene_context_owners.end() &&
        exact_scene_target(owner->second)) {
        process_id = owner->second;
    }
    if (process_id == 0U) {
        const auto pending_port = state.mach_port_objects.lookup(
            state.pending_application_event_object);
        if (pending_port && exact_scene_target(pending_port->receive_owner))
            process_id = pending_port->receive_owner;
    }
    if (process_id == 0U) {
        const auto unbound_target = exact_unbound_target();
        if (!unbound_target)
            return std::nullopt;
        process_id = *unbound_target;
    }
    if (owner != state.application_scene_context_owners.end() &&
        owner->second != process_id) {
        // LayerKit contexts are reused by SpringBoard. A retired owner must not
        // permanently redirect a new exact launch to the previous App.
        owner->second = process_id;
    }
    // SpringBoard publishes separate full-screen roots for the outgoing App's
    // lock screen and exit snapshots. Ignore only that App's roots: a different
    // App can publish its first live root before didBecomeActive arrives.
    const auto* attempt = launch_attempt_locked(state, process_id);
    const auto exact_held_launch =
        attempt && attempt_held_by_lock(*attempt) &&
        held_launch_matches_locked(state, process_id, *attempt);
    const auto exact_home_exit = attempt && attempt_is_home_exit_target_locked(
                                                state, process_id, *attempt);
    // While the display is locked, SpringBoard publishes its own full-screen
    // root using the same rendering process/context machinery. A launch token
    // held behind that lock proves which App may resume after unlock; it does
    // not make the current lock-screen root an App scene. Accept the App's next
    // transform only after unlock promotes the token back to Launching.
    if (exact_held_launch && state.application_touch_suspended &&
        state.application_suspension_reason ==
            KernelSharedState::ApplicationSuspensionReason::Lock &&
        state.suspended_application_scene_process_id == process_id) {
        return std::nullopt;
    }
    const auto reactivation_in_progress =
        attempt && (attempt_authorized_for_foreground_locked(
                        state, process_id, *attempt) ||
                       exact_held_launch || exact_home_exit);
    if (state.application_touch_suspended &&
        state.suspended_application_scene_process_id == process_id &&
        !reactivation_in_progress) {
        return std::nullopt;
    }
    const auto process = state.processes.find(process_id);
    if (process == state.processes.end() || process->second.exited ||
        !is_application_executable_path(process->second.executable_path)) {
        return std::nullopt;
    }
    if (!attempt ||
        (!attempt_authorized_for_foreground_locked(
             state, process_id, *attempt) &&
            !exact_held_launch && !exact_home_exit) ||
        different_foreground_attempt_locked(state, process_id)) {
        return std::nullopt;
    }
    if (owner == state.application_scene_context_owners.end()) {
        state.application_scene_context_owners.emplace(context_key, process_id);
    }
    const auto owns_active_route =
        state.active_application_scene &&
        state.active_application_scene->process_id == process_id;
    state.latest_application_scene_transform =
        KernelSharedState::PendingApplicationSceneTransform { process_id,
            transform };
    state.application_scene_transforms[process_id] = transform;
    if (owns_active_route && !exact_held_launch) {
        state.active_application_scene->touch_transform = transform;
        state.active_application_event_object =
            state.active_application_scene->event_object;
    }
    return process_id;
}

void release_application_process_locked(
    KernelSharedState& state, std::uint32_t process_id)
{
    const auto object_owned_by_process = [&state, process_id](
                                             std::uint32_t object) {
        const auto port = state.mach_port_objects.lookup(object);
        return port && port->receive_owner == process_id;
    };
    const auto active_scene_owned =
        state.active_application_scene &&
        state.active_application_scene->process_id == process_id;
    const auto suspended_scene_owned =
        state.suspended_application_scene_process_id == process_id;
    const auto active_event = state.active_application_event_object;
    const auto active_route_owned = active_scene_owned ||
                                    suspended_scene_owned ||
                                    object_owned_by_process(active_event);

    if (object_owned_by_process(state.pending_application_event_object) ||
        (active_route_owned &&
            state.pending_application_event_object == active_event)) {
        state.pending_application_event_object = 0;
    }
    if (active_route_owned) {
        state.active_application_event_object = 0;
    }
    if (active_route_owned || suspended_scene_owned) {
        state.application_touch_suspended = false;
        state.application_suspension_reason =
            KernelSharedState::ApplicationSuspensionReason::None;
    }
    if (suspended_scene_owned) {
        state.suspended_application_scene_process_id.reset();
    }
    if (state.latest_application_scene_transform &&
        state.latest_application_scene_transform->process_id == process_id) {
        state.latest_application_scene_transform.reset();
    }
    if (active_scene_owned) {
        state.active_application_scene.reset();
    }
    if (state.pending_application_handoff_process_id == process_id) {
        state.pending_application_handoff_process_id.reset();
    }
    if (state.foreground_application_attempt_process_id == process_id) {
        state.foreground_application_attempt_process_id.reset();
    }
    if (state.held_application_launch &&
        state.held_application_launch->process_id == process_id) {
        if (state.held_application_launch->unlock_up_sequence == 0U &&
            state.held_application_launch->origin_touch_sequence >=
                state.last_home_launch_barrier_sequence) {
            state.held_application_launch->process_id = 0U;
            state.held_application_launch->launch_token = 0U;
        } else {
            state.held_application_launch.reset();
        }
    }
    release_application_fullscreen_suppression_locked(state, process_id);
    state.application_event_objects_by_process.erase(process_id);
    state.application_launch_attempts.erase(process_id);
    state.application_fullscreen_surface_publications.erase(process_id);
    state.application_scene_transforms.erase(process_id);
    std::erase_if(state.application_scene_context_owners,
        [process_id](const auto& owner) { return owner.second == process_id; });
}

void record_application_event_delivery_locked(KernelSharedState& state,
    std::uint32_t sender_pid, std::uint32_t destination,
    std::uint32_t event_type, SceneCoordinator* scenes)
{
    const auto& application_events =
        GraphicsServicesInputAbi::for_abi(
            graphics_input_abi_for_object_locked(state, destination))
            .application_events;
    if (event_type == application_events.background_complete) {
        const auto sender = state.processes.find(sender_pid);
        const auto destination_port =
            state.mach_port_objects.lookup(destination);
        const auto valid_background_completion =
            sender != state.processes.end() && !sender->second.exited &&
            is_application_executable_path(sender->second.executable_path) &&
            destination_port &&
            process_is_springboard_locked(
                state, destination_port->receive_owner);
        if (valid_background_completion) {
            if (state.application_touch_suspended &&
                state.application_suspension_reason ==
                    KernelSharedState::ApplicationSuspensionReason::Home &&
                state.suspended_application_scene_process_id == sender_pid) {
                complete_home_transition_locked(state, sender_pid, scenes);
            }
            return;
        }
    }

    const auto sender = state.processes.find(sender_pid);
    if (sender == state.processes.end() || sender->second.exited ||
        !sender->second.executable_path.ends_with(
            "/SpringBoard.app/SpringBoard")) {
        return;
    }
    const auto destination_port = state.mach_port_objects.lookup(destination);
    const auto application =
        destination_port ? state.processes.find(destination_port->receive_owner)
                         : state.processes.end();
    if (!destination_port || application == state.processes.end() ||
        application->second.exited ||
        !is_application_executable_path(application->second.executable_path)) {
        return;
    }
    const auto process_id = destination_port->receive_owner;
    const auto resume_origin_touch_sequence =
        event_type == application_events.resume
            ? state.springboard_pending_launch_touch_sequence
            : 0U;
    if (const auto pending =
            state.pending_application_event_launches.find(destination);
        pending != state.pending_application_event_launches.end() &&
        pending->second.springboard_process_id == sender_pid) {
        const auto origin_touch_sequence =
            pending->second.origin_touch_sequence;
        state.pending_application_event_launches.erase(pending);
        record_resident_lookup_locked(state, process_id, origin_touch_sequence);
    } else if (resume_origin_touch_sequence != 0U) {
        // A resident event port remains cached after Home, so SpringBoard can
        // send the resume lifecycle event without another bootstrap lookup.
        // Bind that firmware-owned event to the exact icon gesture still
        // pending in the system input queue; otherwise the committed App
        // snapshot becomes visible while touch continues to route to
        // SpringBoard.
        record_resident_lookup_locked(
            state, process_id, resume_origin_touch_sequence);
    }
    state.application_event_objects_by_process[process_id] = destination;
    const auto unlock_promotion =
        event_type == application_events.resume &&
        promote_application_after_unlock_locked(state, process_id);
    state.mark_foreground_transition_locked(
        KernelSharedState::ForegroundTransitionMilestone::EventPortReady,
        process_id);
    state.mark_foreground_transition_locked(
        KernelSharedState::ForegroundTransitionMilestone::Lifecycle,
        process_id);
    // Event delivery proves the PID-owned route, not lifecycle meaning. Retry
    // the readiness rendezvous for every firmware event so an event port that
    // arrives after a LayerKit commit, or after display timing becomes live,
    // cannot strand an otherwise authorized foreground launch.
    activate_resolved_application_locked(state, process_id, scenes);
    if (unlock_promotion && state.active_application_scene &&
        state.active_application_scene->process_id == process_id &&
        state.active_application_event_object == destination) {
        state.springboard_unlock_touch_begin_sequence = 0U;
        state.springboard_unlock_touch_end_sequence = 0U;
    }
}

void record_application_remote_scene_commit_locked(KernelSharedState& state,
    std::uint32_t sender_pid, std::uint32_t destination,
    SceneCoordinator* scenes)
{
    const auto application = state.processes.find(sender_pid);
    const auto destination_port = state.mach_port_objects.lookup(destination);
    const auto render_server = destination_port
                                   ? state.processes.find(
                                         destination_port->receive_owner)
                                   : state.processes.end();
    if (application == state.processes.end() || application->second.exited ||
        !is_application_executable_path(application->second.executable_path) ||
        !destination_port || destination_port->receive_owner == sender_pid ||
        render_server == state.processes.end() || render_server->second.exited ||
        scenes == nullptr) {
        return;
    }

    state.mark_foreground_transition_locked(
        KernelSharedState::ForegroundTransitionMilestone::SceneCommitted,
        sender_pid);
    scenes->commit_client_scene(sender_pid, std::nullopt);
    // Early boot clients can publish their remote scene before SpringBoard
    // delivers the application event port. Preserve the semantic foreground
    // state in that interval; event delivery will still establish the input
    // route and full activation later.
    if (!scenes->active_client_scene())
        scenes->activate_client_scene(sender_pid);
    activate_resolved_application_locked(state, sender_pid, scenes);
}

void record_application_suspension_state(KernelSharedState& state,
    std::uint32_t process_id, bool suspended, SceneCoordinator* scenes)
{
    std::lock_guard lock { state.mach_mutex };
    const auto application = state.processes.find(process_id);
    const auto event_object =
        state.application_event_objects_by_process.find(process_id);
    const auto destination =
        event_object == state.application_event_objects_by_process.end()
            ? 0U
            : event_object->second;
    const auto destination_port = state.mach_port_objects.lookup(destination);
    if (application == state.processes.end() || application->second.exited ||
        !is_application_executable_path(application->second.executable_path) ||
        !destination_port || destination_port->receive_owner != process_id) {
        return;
    }

    if (!suspended) {
        auto* attempt = launch_attempt_locked(state, process_id);
        if (!attempt && flattened_display_scene_available_locked(
                            state, process_id, false)) {
            // launchd-mediated jobs fork and SETEXEC in the child, so there is
            // no SpringBoard-owned posix_spawn call from which to bind a token.
            // The verified lifecycle destination and active display client
            // supply the missing current-process identity without borrowing a
            // historical touch sequence.
            attempt = &begin_launch_attempt_locked(state, process_id, 0U,
                KernelSharedState::ApplicationLaunchOrigin::
                    ForegroundLifecycle);
        }
        if (!attempt) {
            if (scenes)
                scenes->suspend_client_scene(process_id);
            if (state.latest_application_scene_transform &&
                state.latest_application_scene_transform->process_id ==
                    process_id) {
                state.latest_application_scene_transform.reset();
            }
            return;
        }
        if (attempt_is_home_exit_target_locked(state, process_id, *attempt)) {
            state.pending_application_event_object = destination;
            maintain_home_exit_process_locked(state, process_id, scenes);
            return;
        }
        if (attempt_held_by_lock(*attempt)) {
            state.pending_application_event_object = destination;
            if (!resume_held_launch_after_unlock_locked(
                    state, process_id, *attempt)) {
                if (scenes)
                    scenes->suspend_client_scene(process_id);
                state.application_touch_suspended = true;
                state.application_suspension_reason =
                    KernelSharedState::ApplicationSuspensionReason::Lock;
                state.suspended_application_scene_process_id = process_id;
                return;
            }
        }
        if (attempt_interrupted(*attempt)) {
            suspend_interrupted_process_locked(
                state, process_id, interruption_reason(attempt->phase), scenes);
            if (state.latest_application_scene_transform &&
                state.latest_application_scene_transform->process_id ==
                    process_id) {
                state.latest_application_scene_transform.reset();
            }
            return;
        }
        static_cast<void>(resolve_flattened_display_scene_locked(
            state, process_id, *attempt, false, scenes));
        const auto resumes_locked_scene =
            attempt->phase ==
                KernelSharedState::ApplicationLaunchPhase::Suspended &&
            state.application_touch_suspended &&
            state.application_suspension_reason ==
                KernelSharedState::ApplicationSuspensionReason::Lock &&
            state.suspended_application_scene_process_id == process_id;
        if (!attempt_authorized_for_foreground_locked(
                state, process_id, *attempt) &&
            !resumes_locked_scene) {
            if (scenes)
                scenes->suspend_client_scene(process_id);
            if (state.latest_application_scene_transform &&
                state.latest_application_scene_transform->process_id ==
                    process_id) {
                state.latest_application_scene_transform.reset();
            }
            return;
        }
        if (different_foreground_attempt_locked(state, process_id)) {
            if (scenes)
                scenes->suspend_client_scene(process_id);
            if (state.latest_application_scene_transform &&
                state.latest_application_scene_transform->process_id ==
                    process_id) {
                state.latest_application_scene_transform.reset();
            }
            return;
        }
        state.pending_application_event_object = destination;
        std::optional<KernelSharedState::ApplicationTouchTransform> transform;
        if (state.latest_application_scene_transform &&
            state.latest_application_scene_transform->process_id ==
                destination_port->receive_owner) {
            transform = state.latest_application_scene_transform->transform;
        } else if (state.active_application_scene &&
                   state.active_application_scene->process_id ==
                       destination_port->receive_owner &&
                   state.active_application_scene->event_object ==
                       destination) {
            transform = state.active_application_scene->touch_transform;
        } else if (const auto cached = state.application_scene_transforms.find(
                       destination_port->receive_owner);
            cached != state.application_scene_transforms.end()) {
            transform = cached->second;
        }
        const auto semantic_scene_committed =
            scenes &&
            scenes->client_scene(destination_port->receive_owner).has_value();
        // Native resume is foreground intent, not proof that the replacement
        // has become visible. Preserve a different committed foreground until
        // it suspends or this process owns the only committed scene.
        const auto preserves_committed_foreground =
            state.active_application_scene &&
            state.active_application_scene->process_id !=
                destination_port->receive_owner &&
            (scenes ? scenes->client_scene_active(
                          state.active_application_scene->process_id)
                    : state.active_application_scene->touch_transform
                          .has_value()) &&
            state.active_application_event_object ==
                state.active_application_scene->event_object &&
            !state.application_touch_suspended;
        if (preserves_committed_foreground) {
            if (state.latest_application_scene_transform &&
                state.latest_application_scene_transform->process_id ==
                    destination_port->receive_owner) {
                state.latest_application_scene_transform.reset();
            }
            return;
        }
        state.active_application_scene =
            KernelSharedState::ActiveApplicationScene {
                destination_port->receive_owner, destination, transform
            };
        if (scenes ? semantic_scene_committed : transform.has_value()) {
            state.active_application_event_object = destination;
            state.application_touch_suspended = false;
            mark_application_layer_active_locked(state);
            if (scenes)
                scenes->activate_client_scene(destination_port->receive_owner);
        } else {
            state.active_application_event_object = 0;
            state.application_touch_suspended = false;
        }
        state.application_suspension_reason =
            KernelSharedState::ApplicationSuspensionReason::None;
        state.suspended_application_scene_process_id.reset();
        if (state.active_application_event_object != 0U) {
            attempt->phase = KernelSharedState::ApplicationLaunchPhase::Active;
            clear_springboard_enqueued_gesture_locked(state);
            if (held_launch_matches_locked(state, process_id, *attempt))
                state.held_application_launch.reset();
        }
        if (state.latest_application_scene_transform &&
            state.latest_application_scene_transform->process_id ==
                process_id) {
            state.latest_application_scene_transform.reset();
        }
    } else {
        auto* attempt = launch_attempt_locked(state, process_id);
        if (attempt &&
            attempt_is_home_exit_target_locked(state, process_id, *attempt)) {
            maintain_home_exit_process_locked(state, process_id, scenes);
            return;
        }
        if (attempt && attempt_held_by_lock(*attempt)) {
            if (scenes)
                scenes->suspend_client_scene(process_id);
            state.application_touch_suspended = true;
            state.application_suspension_reason =
                KernelSharedState::ApplicationSuspensionReason::Lock;
            state.suspended_application_scene_process_id = process_id;
            return;
        }
        if (attempt && attempt_interrupted(*attempt)) {
            const auto reason = interruption_reason(attempt->phase);
            if (scenes)
                scenes->suspend_client_scene(process_id);
            if (state.latest_application_scene_transform &&
                state.latest_application_scene_transform->process_id ==
                    process_id) {
                state.latest_application_scene_transform.reset();
            }
            std::erase_if(state.application_scene_context_owners,
                [process_id](
                    const auto& owner) { return owner.second == process_id; });

            const auto owns_global_scene =
                state.active_application_scene &&
                state.active_application_scene->process_id == process_id;
            const auto owns_global_route = object_owned_by_process_locked(
                state, state.active_application_event_object, process_id);
            if (reason ==
                KernelSharedState::ApplicationSuspensionReason::Home) {
                // This is an older Home-cancelled background App, not the exact
                // outgoing PID retained by maintain_home_exit_process_locked.
                // Keep its publications suppressed and retire any stale global
                // route.
                if (owns_global_scene)
                    state.active_application_scene.reset();
                if (owns_global_route)
                    state.active_application_event_object = 0;
                if (state.suspended_application_scene_process_id ==
                    process_id) {
                    state.application_touch_suspended = false;
                    state.application_suspension_reason =
                        KernelSharedState::ApplicationSuspensionReason::None;
                    state.suspended_application_scene_process_id.reset();
                }
            } else if (owns_global_scene || owns_global_route) {
                state.application_touch_suspended = true;
                state.application_suspension_reason =
                    KernelSharedState::ApplicationSuspensionReason::Lock;
                state.suspended_application_scene_process_id = process_id;
            }
            if (state.foreground_application_attempt_process_id == process_id)
                state.foreground_application_attempt_process_id.reset();
            return;
        }

        const auto owns_current_scene =
            state.active_application_scene &&
            state.active_application_scene->process_id == process_id;
        const auto owns_current_route = object_owned_by_process_locked(
            state, state.active_application_event_object, process_id);
        if (!owns_current_scene && !owns_current_route) {
            // Lifecycle messages are asynchronous. A previous App may resign
            // after a newer launch or Home exit has already become
            // authoritative; such a callback must not overwrite the singleton
            // suspended PID/reason.
            return;
        }

        const auto prior_suspension_reason =
            state.application_suspension_reason;
        if (scenes) {
            // A completed native suspension transition from a live App is the
            // display-stack
            // handoff boundary. Keep its committed scene presentable until
            // SpringBoard has pushed the replacement display; only Lock retains
            // a suspended scene without an outgoing display-stack transition.
            if (prior_suspension_reason ==
                KernelSharedState::ApplicationSuspensionReason::Lock) {
                scenes->suspend_client_scene(process_id);
            } else {
                scenes->begin_client_scene_exit(process_id);
            }
        }
        state.application_touch_suspended = true;
        state.suspended_application_scene_process_id = process_id;
        const auto preserve_locked_scene =
            prior_suspension_reason ==
                KernelSharedState::ApplicationSuspensionReason::Lock &&
            state.active_application_scene &&
            state.active_application_scene->process_id == process_id;
        const auto preserve_home_exit_scene =
            prior_suspension_reason ==
                KernelSharedState::ApplicationSuspensionReason::Home &&
            state.active_application_scene &&
            state.active_application_scene->process_id == process_id;
        if (preserve_locked_scene) {
            if (attempt) {
                attempt->phase =
                    KernelSharedState::ApplicationLaunchPhase::Suspended;
            }
            state.application_suspension_reason =
                KernelSharedState::ApplicationSuspensionReason::Lock;
            return;
        }
        if (preserve_home_exit_scene) {
            state.application_suspension_reason =
                KernelSharedState::ApplicationSuspensionReason::Home;
            if (state.foreground_application_attempt_process_id == process_id)
                state.foreground_application_attempt_process_id.reset();
            return;
        }
        // Preserve one exact outgoing identity while SpringBoard performs a
        // normal App-to-App handoff. It may deliver the replacement spawn after
        // this callback has already retired the active input route.
        state.pending_application_handoff_process_id = process_id;
        if (attempt) {
            attempt->phase =
                KernelSharedState::ApplicationLaunchPhase::Suspended;
        }
        // A normally active App remains the source of SpringBoard's shrinking
        // exit snapshot after willResignActive. Suppression is reserved for an
        // interrupted launch above; hiding this surface here turns the
        // otherwise valid Home animation black.
        state.application_suspension_reason =
            KernelSharedState::ApplicationSuspensionReason::None;
        if (state.latest_application_scene_transform &&
            state.latest_application_scene_transform->process_id ==
                process_id) {
            state.latest_application_scene_transform.reset();
        }
        for (auto context = state.application_scene_context_owners.begin();
            context != state.application_scene_context_owners.end();) {
            if (context->second == process_id) {
                context = state.application_scene_context_owners.erase(context);
            } else {
                ++context;
            }
        }
        if (state.active_application_scene &&
            state.active_application_scene->process_id == process_id) {
            state.active_application_scene.reset();
        }
        if (object_owned_by_process_locked(
                state, state.active_application_event_object, process_id)) {
            state.active_application_event_object = 0;
        }
        if (state.foreground_application_attempt_process_id == process_id)
            state.foreground_application_attempt_process_id.reset();
        state.application_touch_suspended = false;
        state.suspended_application_scene_process_id.reset();
    }
}

} // namespace ilemu::graphics_services_input
