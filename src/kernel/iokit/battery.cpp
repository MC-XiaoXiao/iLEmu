// SPDX-License-Identifier: GPL-3.0-or-later
//
// Expose virtual battery and power-source registry properties.

#include "kernel/kernel_iokit_battery.hpp"

#include "../mach/support.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/mig_wire_abi.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ilemu::kernel_iokit::battery {
namespace {

    constexpr std::string_view io_service_class { "IOService" };
    constexpr std::string_view registry_path {
        "IOService:/IOPower:/IOPowerConnection/IOPMrootDomain/IOPMPowerSource"
    };

    std::vector<std::byte> bytes_from_string(std::string_view value)
    {
        std::vector<std::byte> bytes(value.size());
        std::transform(value.begin(), value.end(), bytes.begin(),
            [](char character) { return static_cast<std::byte>(character); });
        return bytes;
    }

    KernelSharedState::IOKitRegistryProperty string_property(
        std::string_view value)
    {
        return { KernelSharedState::IOKitRegistryProperty::Kind::String,
            bytes_from_string(value) };
    }

    KernelSharedState::IOKitRegistryProperty number_property(
        std::uint32_t value)
    {
        std::vector<std::byte> bytes(sizeof(value));
        for (std::size_t index = 0; index < bytes.size(); ++index)
            bytes[index] = static_cast<std::byte>(value >> (index * 8U));
        return { KernelSharedState::IOKitRegistryProperty::Kind::Number,
            std::move(bytes) };
    }

    KernelSharedState::IOKitRegistryProperty boolean_property(bool value)
    {
        return { KernelSharedState::IOKitRegistryProperty::Kind::Boolean,
            { value ? std::byte { 1 } : std::byte { 0 } } };
    }

    auto find_service(KernelSharedState& state)
    {
        return std::find_if(state.iokit_services.begin(),
            state.iokit_services.end(), [](const auto& entry) {
                return entry.second.class_name == service_class;
            });
    }

    BatteryStatus effective_status(const KernelSharedState& state)
    {
        return state.battery
                   ? state.battery->status().value_or(BatteryStatus { })
                   : BatteryStatus { };
    }

    void apply_status(
        KernelSharedState::IOKitService& service, const BatteryStatus& status)
    {
        auto& properties = service.properties;
        properties.insert_or_assign("built-in", boolean_property(true));
        properties.insert_or_assign("BatteryInstalled", boolean_property(true));
        // Older firmware reads both raw registry and normalized keys.
        properties.insert_or_assign(
            "Current Capacity", number_property(status.current_capacity));
        properties.insert_or_assign(
            "CurrentCapacity", number_property(status.current_capacity));
        properties.insert_or_assign(
            "Max Capacity", number_property(status.max_capacity));
        properties.insert_or_assign(
            "MaxCapacity", number_property(status.max_capacity));
        properties.insert_or_assign(
            "ExternalConnected", boolean_property(status.external_connected));
        properties.insert_or_assign("AppleRawExternalConnected",
            boolean_property(status.external_connected));
        properties.insert_or_assign("ExternalChargeCapable",
            boolean_property(status.external_charge_capable));
        properties.insert_or_assign(
            "IsCharging", boolean_property(status.is_charging));
        properties.insert_or_assign(
            "FullyCharged", boolean_property(status.fully_charged));
        properties.insert_or_assign("AtCriticalLevel", boolean_property(false));
        properties.insert_or_assign("TimeRemaining", number_property(0));
        properties.insert_or_assign("Amperage", number_property(0));
        properties.insert_or_assign("Type", string_property("InternalBattery"));
        properties.insert_or_assign(
            "Name", string_property("InternalBattery-0"));
        properties.insert_or_assign(
            "Transport Type", string_property("InternalBattery"));
    }

    KernelSharedState::MachMessage notification(
        const KernelSharedState::IOKitInterestNotification& reg)
    {
        using namespace darwin::mig_wire;
        using namespace iokit_abi::service_interest_notification;
        using mach_support::write_little_word;

        constexpr auto header = descriptor_offset(1);
        constexpr auto references = header + 2U * word_size;
        const auto slot_size = reg.wide_notification ? 8U : 4U;
        const auto content = references + maximum_reference_count * slot_size;
        // The zero message argument follows messageType with 4-byte packing.
        const auto content_size = word_size + slot_size;
        KernelSharedState::MachMessage message;
        auto& bytes = message.bytes;
        bytes.resize(content + content_size);
        write_little_word(bytes, header_bits_offset,
            message_bits(disposition_copy_send, 0, true));
        write_little_word(bytes, header_size_offset, content + content_size);
        write_little_word(bytes, header_remote_port_offset, reg.wake_port);
        write_little_word(bytes, header_identifier_offset, message_identifier);
        // The client may have released its service name after registration.
        write_little_word(bytes, complex_descriptor_count_offset, 1U);
        write_little_word(bytes, descriptor_name_offset(0), reg.service_object);
        write_little_word(bytes, descriptor_offset(0) + word_size, 0U);
        write_little_word(bytes, descriptor_metadata_offset(0),
            port_descriptor_metadata(disposition_copy_send));
        message.port_transfers.push_back({ descriptor_offset(0),
            reg.service_object, std::nullopt, reg.service_object,
            xnu::ipc::Right::Send, disposition_copy_send });
        write_little_word(bytes, header, content_size);
        write_little_word(bytes, header + word_size,
            service_message_notification_type);
        for (std::size_t index = 0; index < reg.reference.size(); ++index) {
            const auto offset = references + index * slot_size;
            const auto value = reg.reference[index];
            write_little_word(bytes, offset, static_cast<std::uint32_t>(value));
            if (reg.wide_notification)
                write_little_word(bytes, offset + word_size,
                    static_cast<std::uint32_t>(value >> 32U));
        }
        write_little_word(bytes, content, battery_status_changed_message);
        message.destination = reg.wake_port;
        message.sender_pid = 0;
        return message;
    }

} // namespace

bool matches_service(std::span<const std::byte> matching)
{
    return std::search(matching.begin(), matching.end(), service_class.begin(),
               service_class.end(), [](std::byte byte, char character) {
                   return std::to_integer<unsigned char>(byte) ==
                          static_cast<unsigned char>(character);
               }) != matching.end();
}

std::uint32_t ensure_service_locked(KernelSharedState& state)
{
    const auto existing = find_service(state);
    if (existing != state.iokit_services.end())
        return existing->first;

    const auto object = state.allocate_mach_object();
    static_cast<void>(state.mach_port_objects.create(object));
    state.mach_queues.try_emplace(object);

    const auto status = effective_status(state);
    KernelSharedState::IOKitService service { std::string { service_class },
        { std::string { io_service_class } }, { },
        std::string { registry_path }, state.iokit_registry_root_object };
    apply_status(service, status);
    state.iokit_services.emplace(object, std::move(service));
    state.published_battery_status = status;
    return object;
}

bool sync_locked(KernelSharedState& state)
{
    const auto service = find_service(state);
    if (service == state.iokit_services.end())
        return false;
    const auto status = effective_status(state);
    if (state.published_battery_status == status)
        return false;

    apply_status(service->second, status);
    state.published_battery_status = status;
    for (const auto& [notifier, reg] : state.iokit_interest_notifications) {
        if (reg.service_object != service->first ||
            reg.type != "IOGeneralInterest" ||
            !state.mach_port_objects.contains(reg.wake_port) ||
            state.mach_ports_being_removed.contains(reg.wake_port))
            continue;
        auto message = notification(reg);
        ++state.mach_inflight_send_rights[reg.service_object];
        state.enqueue_mach_message_locked(reg.wake_port, std::move(message));
    }
    return true;
}

} // namespace ilemu::kernel_iokit::battery
