// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "kernel/kernel.hpp"
#include "media/celestial_volume_protocol.hpp"

namespace ilemu {
std::optional<std::string> CompatibilityKernel::audio_mach_source_path(
    std::uint32_t message_id,
    std::span<const MachMessage::OolPayload> ool_payloads)
{
    std::optional<std::string> service_source_create_path;
    for (const auto& payload : ool_payloads) {
        service_source_create_path =
            celestial_volume_protocol::decode_source_create_path(
                message_id, payload.bytes);
        if (service_source_create_path)
            break;
    }
    return service_source_create_path;
}

void CompatibilityKernel::observe_audio_mach_send(std::uint32_t message_id,
    std::span<const std::byte> bytes, std::uint32_t remote_object,
    std::optional<std::uint32_t> routed_reply_object,
    const std::optional<std::string>& service_source_create_path)
{
    if (service_source_create_path && routed_reply_object) {
        audio_service_->observe_service_source_create_request(
            *routed_reply_object, *service_source_create_path);
    }
    if (const auto created =
            celestial_volume_protocol::decode_source_create_reply(
                message_id, bytes)) {
        if (const auto path =
                audio_service_->observe_service_source_create_reply(
                    remote_object, created->source)) {
            output_.line("[audio] source-create source=" +
                         std::to_string(created->source) +
                         " path=" + path->string());
        }
    }
    if (const auto property =
            celestial_volume_protocol::decode_source_float_property_request(
                message_id, bytes)) {
        if (audio_service_->observe_service_source_property(
                property->source, property->property, property->value)) {
            output_.line("[audio] source-property source=" +
                         (property->source ? std::to_string(*property->source)
                                           : std::string { "current" }) +
                         " key=" + property->property +
                         " value=" + std::to_string(property->value));
        }
    }
    if (const auto update =
            celestial_volume_protocol::decode_reply(message_id, bytes)) {
        audio_service_->observe_category_volume(
            update->category, update->value);
        output_.write("[audio] category-volume category=" + update->category +
                      " value=" + std::to_string(update->value) + "\n");
    }
}
} // namespace ilemu
