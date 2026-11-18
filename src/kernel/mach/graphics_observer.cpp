// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "kernel/graphics_services_input.hpp"
#include "kernel/kernel.hpp"
#include "mach/bootstrap_mig_ids.hpp"
#include "support.hpp"

namespace ilemu {
using namespace mach_support;
std::string CompatibilityKernel::observe_graphics_mach_send_locked(
    const MachMessage& message)
{
    const auto* bytes = &message.bytes;
    const auto message_id = read_little_word(*bytes, 20U);
    const auto reply_object = message.reply_object;
    const auto remote_object = message.destination;
    std::string bootstrap_service_name;
    const auto bootstrap_lookup =
        message_id == mig_message_id(xnu::mig::bootstrap::Routine::look_up);
    const auto bootstrap_registration =
        message_id ==
        mig_message_id(xnu::mig::bootstrap::Routine::mig_register);
    const auto bootstrap_check_in =
        message_id == mig_message_id(xnu::mig::bootstrap::Routine::check_in);
    std::optional<std::size_t> service_offset;
    if (bootstrap_lookup) {
        service_offset =
            xnu::mig::bootstrap::look_up_arguments[2].request_offset;
    } else if (bootstrap_registration) {
        service_offset =
            xnu::mig::bootstrap::mig_register_arguments[2].request_offset;
    } else if (bootstrap_check_in) {
        service_offset =
            xnu::mig::bootstrap::check_in_arguments[1].request_offset;
    }
    if (service_offset) {
        constexpr std::size_t maximum_service_length = 128;
        for (std::size_t index = 0; index < maximum_service_length &&
                                    *service_offset + index < bytes->size();
            ++index) {
            const auto character = std::to_integer<unsigned char>(
                (*bytes)[*service_offset + index]);
            if (character == 0)
                break;
            if (character < 0x20U || character > 0x7eU) {
                bootstrap_service_name.clear();
                break;
            }
            bootstrap_service_name.push_back(static_cast<char>(character));
        }
    }
    if (bootstrap_lookup && !bootstrap_service_name.empty() && reply_object) {
        graphics_services_input::record_bootstrap_lookup_locked(*shared_state_,
            *reply_object, bootstrap_service_name, process_.pid);
    }
    if (bootstrap_check_in && !bootstrap_service_name.empty() && reply_object) {
        graphics_services_input::record_bootstrap_check_in_locked(
            *shared_state_, *reply_object, bootstrap_service_name,
            process_.pid);
    }
    if (bootstrap_registration && !bootstrap_service_name.empty()) {
        graphics_services_input::record_bootstrap_registration_locked(
            *shared_state_, bootstrap_service_name);
    }
    if (bootstrap_check_in && !bootstrap_service_name.empty()) {
        shared_state_->bootstrap_checked_in_services.insert(
            bootstrap_service_name);
    }
    if (const auto process = shared_state_->processes.find(process_.pid);
        process != shared_state_->processes.end() &&
        process->second.core_animation_remote_abi) {
        const auto& profile = *process->second.core_animation_remote_abi;
        const auto exact_transaction =
            profile.is_transaction_message(message_id);
        const auto render_server =
            shared_state_->bootstrap_service_objects.find(
                std::string { graphics_services_input::render_server_service });
        const auto render_server_request =
            profile.render_server_port_rendezvous &&
            render_server != shared_state_->bootstrap_service_objects.end() &&
            render_server->second == remote_object;
        if (exact_transaction || render_server_request) {
            graphics_services_input::
                record_application_remote_scene_commit_locked(*shared_state_,
                    process_.pid, remote_object, scene_coordinator_.get());
        }
    }
    return bootstrap_service_name;
}
} // namespace ilemu
