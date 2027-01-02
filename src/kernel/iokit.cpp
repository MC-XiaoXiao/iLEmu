// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Dispatch guest IOKit registry, connection and service messages.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/device/device.defs
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/iokit/Kernel/IOUserClient.cpp
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/libkern/c++/OSSerialize.cpp

#include "kernel/kernel_iokit.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "foundation/address_space.hpp"
#include "foundation/output.hpp"
#include "iokit/hid/arm64.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_iokit_audio.hpp"
#include "kernel/kernel_iokit_audio_abi.hpp"
#include "kernel/kernel_iokit_baseband.hpp"
#include "kernel/kernel_iokit_camera.hpp"
#include "kernel/kernel_iokit_display.hpp"
#include "kernel/kernel_iokit_graphics.hpp"
#include "kernel/kernel_iokit_hid.hpp"
#include "kernel/kernel_iokit_jpeg.hpp"
#include "kernel/kernel_iokit_keybag.hpp"
#include "kernel/kernel_iokit_mbx.hpp"
#include "kernel/kernel_iokit_mobile_file_integrity.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/device_mig_ids.hpp"
#include "mach/mig_wire_abi.hpp"
#include "network/wifi_state.hpp"

#include "iokit/arm64_display.hpp"
#include "iokit/battery.hpp"
#include "iokit/binary_serialization.hpp"
#include "iokit/connect_method.hpp"
#include "iokit/device_tree.hpp"
#include "iokit/diagnostic_data.hpp"
#include "iokit/display/backlight.hpp"
#include "iokit/environment.hpp"
#include "iokit/power.hpp"
#include "iokit/seatbelt.hpp"
#include "mach/support.hpp"

namespace ilemu {
namespace {
    using ConnectMethodCodec = kernel_iokit::ConnectMethodCodec;
    using ConnectMethodResult = ConnectMethodCodec::Result;

    constexpr std::uint32_t single_service_message_id(DarwinVersion version)
    {
        if (version >= DarwinGeneration::Ios6)
            return static_cast<std::uint32_t>(
                iokit_abi::Message::ServiceGetMatchingServiceAfterVariableOutput);
        if (version >= DarwinGeneration::Ios4)
            return static_cast<std::uint32_t>(
                iokit_abi::Message::ServiceGetMatchingService);
        return 0U;
    }

    constexpr std::uint32_t mach_rcv_invalid_data = 0x10004008U;
    constexpr std::uint32_t mach_reply_bits = 0x00000012U;
    constexpr std::uint32_t mach_ndr_native = 0x00000000U;
    constexpr std::uint32_t mach_ndr_little_endian = 0x00000001U;
    constexpr std::uint32_t mig_reply_id_delta = 100;
    constexpr std::string_view apple_h1clcd_class { "AppleH1CLCD" };
    // The built-in mobile LCD has been published under both names. A
    // concrete class query must resolve to the same panel as its base class.
    constexpr std::string_view apple_clcd_class { "AppleCLCD" };
    constexpr std::string_view apple_m2clcd_class { "AppleM2CLCD" };
    constexpr std::string_view alternate_lcd_class(std::string_view name)
    {
        if (name == apple_clcd_class)
            return apple_m2clcd_class;
        if (name == apple_m2clcd_class)
            return apple_clcd_class;
        return {};
    }
    constexpr std::string_view mobile_framebuffer_class {
        "IOMobileFramebuffer"
    };
    constexpr std::string_view core_surface_root_class { "IOCoreSurfaceRoot" };
    constexpr std::string_view io80211_controller_class { "IO80211Controller" };
    constexpr std::string_view io80211_interface_class { "IO80211Interface" };
    constexpr std::string_view io_ethernet_interface_class {
        "IOEthernetInterface"
    };
    constexpr std::string_view io_network_interface_class {
        "IONetworkInterface"
    };
    constexpr std::string_view io_network_stack_class { "IONetworkStack" };
    constexpr std::string_view io_ipod_usb_device_class { "IOIpodUSBDevice" };
    constexpr std::string_view wifi_bus_class { "AppleARMIODevice" };
    constexpr std::string_view bsd_name_property { "BSD Name" };
    constexpr std::string_view interface_name_prefix_property {
        "IOInterfaceNamePrefix"
    };
    constexpr std::string_view interface_unit_property { "IOInterfaceUnit" };
    constexpr std::string_view interface_type_property { "IOInterfaceType" };
    constexpr std::string_view network_root_type_property {
        "IONetworkRootType"
    };
    constexpr std::string_view builtin_interface_property { "IOBuiltin" };
    constexpr std::string_view primary_interface_property {
        "IOPrimaryInterface"
    };
    constexpr std::string_view mac_address_property { "IOMACAddress" };
    constexpr std::string_view local_mac_address_property {
        "local-mac-address"
    };
    constexpr std::string_view wifi_wapi_enabled_property { "WAPIEnabled" };
    constexpr std::string_view sdio_device_name { "sdio" };
    constexpr std::size_t maximum_matching_trace_bytes = 256;
    constexpr std::uint32_t io_service_matching_type = 100;
    constexpr std::uint32_t io_bsd_name_matching_type = 101;
    constexpr std::uint32_t io_of_path_matching_type = 102;

    namespace device_mig = xnu::mig::device;

    constexpr const auto& matching_services_matching =
        device_mig::io_service_get_matching_services_arguments[1];
    constexpr const auto& make_matching_arguments =
        device_mig::io_make_matching_arguments;
    constexpr const auto& registry_entry_from_path =
        device_mig::io_registry_entry_from_path_arguments[1];
    constexpr const auto& registry_entry_path =
        device_mig::io_registry_entry_get_path_arguments[2];
    constexpr const auto& object_class_name =
        device_mig::io_object_get_class_arguments[1];
    constexpr const auto& registry_entry_name =
        device_mig::io_registry_entry_get_name_arguments[1];
    constexpr const auto& registry_property_name =
        device_mig::io_registry_entry_get_property_arguments[1];
    constexpr const auto& registry_property_value =
        device_mig::io_registry_entry_get_property_arguments[2];
    constexpr const auto& recursive_registry_property =
        device_mig::io_registry_entry_get_property_recursively_arguments;
    constexpr const auto& notification_type =
        device_mig::io_service_add_notification_arguments[1];
    constexpr const auto& notification_wake_port =
        device_mig::io_service_add_notification_arguments[3];
    constexpr const auto& notification_reference =
        device_mig::io_service_add_notification_arguments[4];
    constexpr const auto& set_properties_data =
        device_mig::io_registry_entry_set_properties_arguments[1];
    constexpr const auto& service_open_owning_task =
        device_mig::io_service_open_arguments[1];
    constexpr const auto& service_open_connect_type =
        device_mig::io_service_open_arguments[2];

    constexpr std::string_view platform_expert_class {
        "IOPlatformExpertDevice"
    };
    constexpr std::string_view model_number_property { "model-number" };
    constexpr std::string_view platform_serial_number_property {
        "IOPlatformSerialNumber"
    };
    constexpr std::string_view display_scale_property { "display-scale" };
    constexpr std::string_view mobile_framebuffer_swap_notify_trace_property {
        "swap_notify_trace"
    };
    constexpr std::string_view compatible_property { "compatible" };
    constexpr std::string_view apple_arm_compatible { "AppleARM" };

    static_assert(
        device_mig::id(device_mig::Routine::io_service_get_matching_services) ==
        static_cast<std::uint32_t>(
            iokit_abi::Message::ServiceGetMatchingServices));
    static_assert(
        device_mig::id(device_mig::Routine::io_service_add_notification) ==
        static_cast<std::uint32_t>(iokit_abi::Message::ServiceAddNotification));
    static_assert(
        device_mig::id(device_mig::Routine::io_registry_entry_set_properties) ==
        static_cast<std::uint32_t>(
            iokit_abi::Message::RegistryEntrySetProperties));
    static_assert(
        device_mig::id(device_mig::Routine::io_registry_get_root_entry) ==
        static_cast<std::uint32_t>(iokit_abi::Message::RegistryGetRootEntry));
    static_assert(
        device_mig::id(device_mig::Routine::io_service_get_busy_state) ==
        static_cast<std::uint32_t>(iokit_abi::Message::ServiceGetBusyState));
    static_assert(device_mig::id(device_mig::Routine::io_service_open) ==
                  static_cast<std::uint32_t>(iokit_abi::Message::ServiceOpen));

    template <std::size_t Size>
    std::uint32_t write_reply(AddressSpace& memory, std::uint32_t address,
        const std::array<std::uint32_t, Size>& reply);

    constexpr std::uint32_t align_mig_field(std::uint32_t size)
    {
        constexpr std::uint32_t alignment = sizeof(std::uint32_t);
        return (size + alignment - 1U) & ~(alignment - 1U);
    }

    bool contains_text(std::span<const std::byte> bytes, std::string_view text)
    {
        if (text.empty() || bytes.size() < text.size())
            return false;
        return std::search(bytes.begin(), bytes.end(), text.begin(), text.end(),
                   [](std::byte byte, char character) {
                       return std::to_integer<unsigned char>(byte) ==
                              static_cast<unsigned char>(character);
                   }) != bytes.end();
    }

    std::vector<std::byte> bytes_from_string(std::string_view value)
    {
        std::vector<std::byte> bytes(value.size());
        std::transform(value.begin(), value.end(), bytes.begin(),
            [](char character) { return static_cast<std::byte>(character); });
        return bytes;
    }

    KernelSharedState::IOKitRegistryProperty uint32_data_property(
        std::uint32_t value)
    {
        return { KernelSharedState::IOKitRegistryProperty::Kind::Data,
            { static_cast<std::byte>(value & 0xffU),
                static_cast<std::byte>((value >> 8U) & 0xffU),
                static_cast<std::byte>((value >> 16U) & 0xffU),
                static_cast<std::byte>((value >> 24U) & 0xffU) } };
    }

    std::vector<std::byte> platform_compatible_bytes(
        std::string_view board_config)
    {
        auto bytes = bytes_from_string(board_config);
        bytes.push_back(std::byte { 0 });
        const auto architecture = bytes_from_string(apple_arm_compatible);
        bytes.insert(bytes.end(), architecture.begin(), architecture.end());
        bytes.push_back(std::byte { 0 });
        return bytes;
    }

    std::map<std::string, KernelSharedState::IOKitRegistryProperty>
    registry_root_properties(const KernelSharedState& shared_state)
    {
        std::map<std::string, KernelSharedState::IOKitRegistryProperty>
            properties;
        properties.emplace(std::string { compatible_property },
            KernelSharedState::IOKitRegistryProperty {
                KernelSharedState::IOKitRegistryProperty::Kind::Data,
                platform_compatible_bytes(shared_state.device_board_config) });
        return properties;
    }

    std::map<std::string, KernelSharedState::IOKitRegistryProperty>
    registry_options_properties(const KernelSharedState& shared_state)
    {
        std::map<std::string, KernelSharedState::IOKitRegistryProperty>
            properties;
        properties.emplace(std::string { display_scale_property },
            uint32_data_property(
                display_scale_factor(shared_state.display_geometry,
                    shared_state.user_interface_geometry)));
        return properties;
    }

    std::uint32_t publish_device_tree_entry_locked(KernelSharedState& state,
        const std::string& path,
        std::map<std::string, KernelSharedState::IOKitRegistryProperty>
            properties)
    {
        const auto object = state.allocate_mach_object();
        static_cast<void>(state.mach_port_objects.create(object));
        state.mach_queues.try_emplace(object);
        state.iokit_services.emplace(
            object, KernelSharedState::IOKitService {
                        "IORegistryEntry", { }, std::move(properties), path });
        return object;
    }

    std::string xml_escape(std::span<const std::byte> value)
    {
        std::string escaped;
        for (const auto byte : value) {
            switch (static_cast<char>(std::to_integer<unsigned char>(byte))) {
            case '&':
                escaped += "&amp;";
                break;
            case '<':
                escaped += "&lt;";
                break;
            case '>':
                escaped += "&gt;";
                break;
            default:
                escaped.push_back(
                    static_cast<char>(std::to_integer<unsigned char>(byte)));
                break;
            }
        }
        return escaped;
    }

    std::optional<std::string> serialized_matching_string(
        std::span<const std::byte> matching, std::string_view key)
    {
        std::string text;
        text.reserve(matching.size());
        for (const auto byte : matching) {
            const auto character =
                static_cast<char>(std::to_integer<unsigned char>(byte));
            if (character == '\0')
                break;
            text.push_back(character);
        }

        const auto key_marker = "<key>" + std::string { key } + "</key>";
        const auto key_offset = text.find(key_marker);
        if (key_offset == std::string::npos)
            return std::nullopt;
        const auto string_offset =
            text.find("<string", key_offset + key_marker.size());
        if (string_offset == std::string::npos)
            return std::nullopt;
        const auto value_offset = text.find('>', string_offset);
        if (value_offset == std::string::npos)
            return std::nullopt;
        const auto end_offset = text.find("</string>", value_offset + 1U);
        if (end_offset == std::string::npos)
            return std::nullopt;

        std::string value { text.substr(
            value_offset + 1U, end_offset - value_offset - 1U) };
        const std::array<std::pair<std::string_view, std::string_view>, 3>
            replacements { { { "&amp;", "&" }, { "&lt;", "<" },
                { "&gt;", ">" } } };
        for (const auto& [encoded, decoded] : replacements) {
            std::size_t offset = 0;
            while (
                (offset = value.find(encoded, offset)) != std::string::npos) {
                value.replace(offset, encoded.size(), decoded);
                offset += decoded.size();
            }
        }
        return value;
    }

    std::string base64_encode(std::span<const std::byte> value)
    {
        constexpr std::string_view alphabet {
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
        };
        std::string encoded;
        encoded.reserve(((value.size() + 2U) / 3U) * 4U);
        for (std::size_t offset = 0; offset < value.size(); offset += 3U) {
            const auto first = std::to_integer<unsigned>(value[offset]);
            const auto second =
                offset + 1U < value.size()
                    ? std::to_integer<unsigned>(value[offset + 1U])
                    : 0U;
            const auto third =
                offset + 2U < value.size()
                    ? std::to_integer<unsigned>(value[offset + 2U])
                    : 0U;
            const auto combined = (first << 16U) | (second << 8U) | third;
            encoded.push_back(alphabet[(combined >> 18U) & 0x3fU]);
            encoded.push_back(alphabet[(combined >> 12U) & 0x3fU]);
            encoded.push_back(offset + 1U < value.size()
                                  ? alphabet[(combined >> 6U) & 0x3fU]
                                  : '=');
            encoded.push_back(
                offset + 2U < value.size() ? alphabet[combined & 0x3fU] : '=');
        }
        return encoded;
    }

    std::string serialize_property_xml(
        const KernelSharedState::IOKitRegistryProperty& property,
        std::size_t& identifier);

    std::string serialize_dictionary_xml(
        const std::map<std::string, KernelSharedState::IOKitRegistryProperty>&
            properties,
        std::size_t& identifier)
    {
        std::string serialized { "<dict ID=\"" + std::to_string(identifier++) +
                                 "\">" };
        for (const auto& [name, property] : properties) {
            serialized +=
                "<key>" + xml_escape(bytes_from_string(name)) + "</key>";
            serialized += serialize_property_xml(property, identifier);
        }
        serialized += "</dict>";
        return serialized;
    }

    std::string serialize_property_xml(
        const KernelSharedState::IOKitRegistryProperty& property,
        std::size_t& identifier)
    {
        using Kind = KernelSharedState::IOKitRegistryProperty::Kind;
        switch (property.kind) {
        case Kind::String:
            return "<string ID=\"" + std::to_string(identifier++) + "\">" +
                   xml_escape(property.value) + "</string>";
        case Kind::Boolean:
            return !property.value.empty() &&
                           property.value.front() != std::byte { 0 }
                       ? "<true/>"
                       : "<false/>";
        case Kind::Number: {
            std::uint64_t value = 0;
            for (std::size_t index = 0;
                index < std::min(property.value.size(), sizeof(value));
                ++index) {
                value |= static_cast<std::uint64_t>(property.value[index])
                         << (index * 8U);
            }
            const auto bit_width =
                property.value.size() > sizeof(std::uint32_t) ? 64 : 32;
            std::ostringstream stream;
            stream << "<integer size=\"" << bit_width << "\" ID=\""
                   << identifier++ << "\">0x" << std::hex << value
                   << "</integer>";
            return stream.str();
        }
        case Kind::Array: {
            std::string serialized { "<array ID=\"" +
                                     std::to_string(identifier++) + "\">" };
            for (const auto& element : property.array_value)
                serialized += serialize_property_xml(element, identifier);
            serialized += "</array>";
            return serialized;
        }
        case Kind::Dictionary:
            return serialize_dictionary_xml(
                property.dictionary_value, identifier);
        case Kind::Data:
            return "<data ID=\"" + std::to_string(identifier++) + "\">" +
                   base64_encode(property.value) + "</data>";
        }
        return { };
    }

    std::vector<std::byte> serialize_property(
        const KernelSharedState::IOKitRegistryProperty& property)
    {
        std::size_t identifier = 0;
        auto serialized = serialize_property_xml(property, identifier);
        // Darwin 8 OSSerialize::getLength() includes its trailing NUL.
        serialized.push_back('\0');
        return bytes_from_string(serialized);
    }

    std::vector<std::byte> serialize_properties(
        const std::map<std::string, KernelSharedState::IOKitRegistryProperty>&
            properties)
    {
        std::size_t identifier = 0;
        auto serialized = serialize_dictionary_xml(properties, identifier);
        serialized.push_back('\0');
        return bytes_from_string(serialized);
    }

    using RegistryProperties =
        std::map<std::string, KernelSharedState::IOKitRegistryProperty>;

    template<class Transform>
    auto read_registry_properties_locked(const KernelSharedState& state,
        std::uint32_t object, std::uint32_t options_object, Transform transform)
        -> std::optional<
            std::invoke_result_t<Transform, const RegistryProperties&>>
    {
        const auto service = state.iokit_services.find(object);
        if (object == state.iokit_registry_root_object) {
            auto properties = registry_root_properties(state);
            if (service != state.iokit_services.end())
                properties.insert(service->second.properties.begin(),
                    service->second.properties.end());
            return transform(properties);
        }
        if (options_object != 0 && object == options_object)
            return transform(registry_options_properties(state));
        if (service == state.iokit_services.end())
            return std::nullopt;
        return transform(service->second.properties);
    }

    bool requests_property_keys(DarwinVersion version, std::string_view name)
    {
        return version >= DarwinGeneration::Ios10 &&
               name == "IORegistryEntryPropertyKeys";
    }

    // XNU handles this query before recursive lookup. The result is a
    // snapshot of the entry's own keys and is not itself a stored property.
    KernelSharedState::IOKitRegistryProperty registry_property_keys(
        const RegistryProperties& properties)
    {
        using Property = KernelSharedState::IOKitRegistryProperty;
        Property keys { Property::Kind::Array, { } };
        keys.array_value.reserve(properties.size());
        for (const auto& [name, value] : properties)
            keys.array_value.emplace_back(
                Property::Kind::String, bytes_from_string(name));
        return keys;
    }

    template<class Transform>
    auto read_registry_property_locked(const KernelSharedState& state,
        std::uint32_t object, const std::string& name, Transform transform)
    {
        using Property = KernelSharedState::IOKitRegistryProperty;
        using Result = std::optional<std::invoke_result_t<Transform, const Property&>>;
        const auto read = [&](const auto& properties) -> Result {
            const auto property = properties.find(name);
            if (property == properties.end())
                return std::nullopt;
            return transform(property->second);
        };
        if (object == state.iokit_registry_root_object) {
            if (auto value = read(registry_root_properties(state)))
                return value;
        }
        if (object == mach_task_identity::initial_io_registry_options_name) {
            if (auto value = read(registry_options_properties(state)))
                return value;
        }
        const auto service = state.iokit_services.find(object);
        return service == state.iokit_services.end()
            ? Result { } : read(service->second.properties);
    }

    bool trace_repeated_call(std::uint64_t count)
    {
        constexpr std::uint64_t initial_trace_count = 16;
        return count <= initial_trace_count ||
               (count != 0 && (count & (count - 1U)) == 0);
    }

    std::string_view user_client_kind_name(
        KernelSharedState::IOKitUserClientKind profile)
    {
        switch (profile) {
        case KernelSharedState::IOKitUserClientKind::Generic:
        case KernelSharedState::IOKitUserClientKind::Baseband:
            return "generic";
        case KernelSharedState::IOKitUserClientKind::IpAppender:
            return "ip-appender";
        case KernelSharedState::IOKitUserClientKind::SerialMultiplexer:
            return "serial-multiplexer";
        case KernelSharedState::IOKitUserClientKind::Display:
            return "display";
        case KernelSharedState::IOKitUserClientKind::CoreSurface:
            return "core-surface";
        case KernelSharedState::IOKitUserClientKind::Mbx:
            return "mbx";
        case KernelSharedState::IOKitUserClientKind::GraphicsAccelerator:
            return "graphics-accelerator";
        case KernelSharedState::IOKitUserClientKind::CameraSensor:
            return "camera-sensor";
        case KernelSharedState::IOKitUserClientKind::CameraAccelerator:
            return "camera-accelerator";
        case KernelSharedState::IOKitUserClientKind::JpegAccelerator:
            return "jpeg-accelerator";
        case KernelSharedState::IOKitUserClientKind::Audio:
            return "audio";
        case KernelSharedState::IOKitUserClientKind::MobileFileIntegrity:
            return "mobile-file-integrity";
        case KernelSharedState::IOKitUserClientKind::AppleKeyStore:
            return "apple-key-store";
        case KernelSharedState::IOKitUserClientKind::AesAccelerator:
            return "aes-accelerator";
        case KernelSharedState::IOKitUserClientKind::AppleEffaceableStorage:
            return "apple-effaceable-storage";
        case KernelSharedState::IOKitUserClientKind::MultitouchHid:
            return "multitouch-hid";
        case KernelSharedState::IOKitUserClientKind::AmbientLightHid:
            return "ambient-light-hid";
        case KernelSharedState::IOKitUserClientKind::HidEventService:
            return "hid-event-service";
        case KernelSharedState::IOKitUserClientKind::PowerRoot:
            return "power-root";
        case KernelSharedState::IOKitUserClientKind::NetworkStack:
            return "network-stack";
        case KernelSharedState::IOKitUserClientKind::None:
            break;
        }
        return "none";
    }

    std::uint32_t connection_type_for_kind(
        KernelSharedState::IOKitUserClientKind profile,
        std::uint32_t requested_type)
    {
        if (profile == KernelSharedState::IOKitUserClientKind::Display)
            return iokit_abi::mobile_framebuffer_service_type;
        if (profile == KernelSharedState::IOKitUserClientKind::CoreSurface)
            return iokit_abi::core_surface_root_service_type;
        if (profile == KernelSharedState::IOKitUserClientKind::Audio)
            return kernel_iokit::audio::IOKitAudioAbi::io_audio2()
                .service_type;
        if (profile == KernelSharedState::IOKitUserClientKind::Generic ||
            profile == KernelSharedState::IOKitUserClientKind::Baseband ||
            profile == KernelSharedState::IOKitUserClientKind::IpAppender ||
            profile == KernelSharedState::IOKitUserClientKind::NetworkStack ||
            profile ==
                KernelSharedState::IOKitUserClientKind::SerialMultiplexer ||
            profile == KernelSharedState::IOKitUserClientKind::AppleKeyStore ||
            profile == KernelSharedState::IOKitUserClientKind::
                AppleEffaceableStorage)
            return iokit_abi::generic_user_client_type;
        return requested_type;
    }

    std::uint32_t write_status_reply(AddressSpace& memory,
        std::uint32_t address, std::uint32_t local_port,
        std::uint32_t message_id, std::uint32_t result)
    {
        const std::array<std::uint32_t, 9> reply {
            mach_reply_bits,
            36U,
            local_port,
            0,
            0,
            message_id + mig_reply_id_delta,
            mach_ndr_native,
            mach_ndr_little_endian,
            result,
        };
        return write_reply(memory, address, reply);
    }

    std::string format_call_site(
        AddressSpace& memory, const IOKitMachCallSite& call_site)
    {
        if (call_site.program_counter == 0 && call_site.link_register == 0 &&
            call_site.frame_pointer == 0) {
            return { };
        }
        std::ostringstream trace;
        trace << std::hex << " pc=0x" << call_site.program_counter << " lr=0x"
              << call_site.link_register << " frames=";
        constexpr std::size_t maximum_frames = 8;
        auto frame = call_site.frame_pointer;
        for (std::size_t depth = 0; depth < maximum_frames && frame != 0;
            ++depth) {
            const auto previous = memory.read32(frame);
            const auto return_address =
                memory.read32(frame + sizeof(std::uint32_t));
            if (!previous || !return_address)
                break;
            if (depth != 0)
                trace << ',';
            trace << "0x" << *return_address;
            if (*previous == frame)
                break;
            frame = *previous;
        }
        return trace.str();
    }

    std::string matching_hex(std::span<const std::byte> matching)
    {
        constexpr std::string_view digits { "0123456789abcdef" };
        const auto size =
            std::min(matching.size(), maximum_matching_trace_bytes);
        std::string result;
        result.reserve(size * 2U);
        for (std::size_t index = 0; index < size; ++index) {
            const auto value = std::to_integer<unsigned>(matching[index]);
            result.push_back(digits[value >> 4U]);
            result.push_back(digits[value & 0xfU]);
        }
        return result;
    }

    std::uint32_t ensure_mobile_framebuffer_service_locked(
        KernelSharedState& shared_state, bool external = false)
    {
        auto& service_port = external
                                 ? shared_state.external_framebuffer_service
                                 : shared_state.mobile_framebuffer_service;
        if (service_port != 0) {
            return service_port;
        }
        const auto port = shared_state.allocate_mach_object();
        service_port = port;
        static_cast<void>(shared_state.mach_port_objects.create(port));
        shared_state.mach_queues.try_emplace(port);
        KernelSharedState::IOKitService service {
            external
                ? std::string { shared_state.external_framebuffer.service_class }
                : shared_state.framebuffer_service_class.empty()
                ? std::string { apple_h1clcd_class }
                : shared_state.framebuffer_service_class,
            { std::string { mobile_framebuffer_class } }, { }, { }, 0,
            KernelSharedState::IOKitUserClientKind::Display
        };
        // IOMobileFramebufferOpen reads this registry capability as a required
        // CFBoolean. False selects the normal untraced notification path and
        // has no host-side side effect; publishing the value also matches a
        // physical driver which supports the property but leaves tracing off.
        service.properties.emplace(
            std::string { mobile_framebuffer_swap_notify_trace_property },
            KernelSharedState::IOKitRegistryProperty {
                KernelSharedState::IOKitRegistryProperty::Kind::Boolean,
                { std::byte { 0 } } });
        if (!external) {
            if (const auto alias = alternate_lcd_class(service.class_name); !alias.empty())
                service.conforms_to.emplace_back(alias);
            kernel_iokit::BacklightControl::publish(service);
        }
        shared_state.iokit_services.emplace(port, std::move(service));
        return port;
    }

    std::uint32_t ensure_core_surface_root_service_locked(
        KernelSharedState& shared_state)
    {
        const auto existing = std::find_if(shared_state.iokit_services.begin(),
            shared_state.iokit_services.end(), [](const auto& entry) {
                return entry.second.class_name == core_surface_root_class;
            });
        if (existing != shared_state.iokit_services.end())
            return existing->first;

        const auto object = shared_state.allocate_mach_object();
        static_cast<void>(shared_state.mach_port_objects.create(object));
        shared_state.mach_queues.try_emplace(object);
        shared_state.iokit_services.emplace(object,
            KernelSharedState::IOKitService {
                std::string { core_surface_root_class }, { "IOService" }, { },
                "IOService:/IOCoreSurfaceRoot", 0,
                KernelSharedState::IOKitUserClientKind::CoreSurface });
        return object;
    }

    std::uint32_t ensure_platform_expert_service_locked(
        KernelSharedState& shared_state)
    {
        const auto existing = std::find_if(shared_state.iokit_services.begin(),
            shared_state.iokit_services.end(), [](const auto& entry) {
                return entry.second.class_name == platform_expert_class;
            });
        if (existing != shared_state.iokit_services.end())
            return existing->first;

        const auto object = shared_state.allocate_mach_object();
        static_cast<void>(shared_state.mach_port_objects.create(object));
        shared_state.mach_queues.try_emplace(object);

        KernelSharedState::IOKitService service {
            std::string { platform_expert_class }, { "IOService" }, { }
        };
        service.properties.emplace(std::string { model_number_property },
            KernelSharedState::IOKitRegistryProperty {
                KernelSharedState::IOKitRegistryProperty::Kind::Data,
                bytes_from_string(shared_state.device_model_number) });
        // Platform identity belongs to the virtual device across Darwin ABIs.
        // Native MobileGestalt clients require the serial as well as legacy
        // Lockdown; use the same existing virtual identity for every client.
        const auto serial = std::string { "iLEmu-" } +
                            shared_state.device_product_type + "-" +
                            shared_state.device_model_number;
        service.properties.emplace(
            std::string { platform_serial_number_property },
            KernelSharedState::IOKitRegistryProperty {
                KernelSharedState::IOKitRegistryProperty::Kind::String,
                bytes_from_string(serial) });
        shared_state.iokit_services.emplace(object, std::move(service));
        return object;
    }

    std::uint32_t ensure_usb_device_mux_service_locked(
        KernelSharedState& shared_state)
    {
        const auto existing = std::find_if(shared_state.iokit_services.begin(),
            shared_state.iokit_services.end(), [](const auto& entry) {
                return entry.second.class_name == io_ipod_usb_device_class;
            });
        if (existing != shared_state.iokit_services.end())
            return existing->first;

        const auto parent = ensure_platform_expert_service_locked(shared_state);
        const auto object = shared_state.allocate_mach_object();
        static_cast<void>(shared_state.mach_port_objects.create(object));
        shared_state.mach_queues.try_emplace(object);
        shared_state.iokit_services.emplace(object,
            KernelSharedState::IOKitService {
                std::string { io_ipod_usb_device_class }, { "IOService" }, { },
                "IOService:/IOPlatformExpertDevice/IOIpodUSBDevice", parent });
        return object;
    }

    std::uint32_t ensure_wifi_bus_service_locked(
        KernelSharedState& shared_state)
    {
        const auto existing = std::find_if(shared_state.iokit_services.begin(),
            shared_state.iokit_services.end(), [](const auto& entry) {
                return entry.second.class_name == wifi_bus_class;
            });
        if (existing != shared_state.iokit_services.end())
            return existing->first;

        const auto object = shared_state.allocate_mach_object();
        static_cast<void>(shared_state.mach_port_objects.create(object));
        shared_state.mach_queues.try_emplace(object);
        KernelSharedState::IOKitService service { std::string {
                                                      wifi_bus_class },
            { "IOService" }, { }, "IOService:/AppleARMIODevice" };
        service.properties.emplace(
            "name", KernelSharedState::IOKitRegistryProperty {
                        KernelSharedState::IOKitRegistryProperty::Kind::String,
                        bytes_from_string(sdio_device_name) });
        service.properties.emplace(std::string { local_mac_address_property },
            KernelSharedState::IOKitRegistryProperty {
                KernelSharedState::IOKitRegistryProperty::Kind::Data,
                std::vector<std::byte> { wifi_interface_mac_address.begin(),
                    wifi_interface_mac_address.end() } });
        shared_state.iokit_services.emplace(object, std::move(service));
        return object;
    }

    std::uint32_t ensure_wifi_service_locked(
        KernelSharedState& shared_state, bool native_64)
    {
        if (shared_state.wifi_service != 0)
            return shared_state.wifi_service;

        // The N51's physical WLAN sits on USB. Publish the virtual
        // controller without the legacy virtual SDIO provider.
        const auto parent = native_64
            ? shared_state.iokit_registry_root_object
            : ensure_wifi_bus_service_locked(shared_state);
        const auto object = shared_state.allocate_mach_object();
        shared_state.wifi_service = object;
        static_cast<void>(shared_state.mach_port_objects.create(object));
        shared_state.mach_queues.try_emplace(object);

        KernelSharedState::IOKitService service {
            std::string { io80211_controller_class }, { "IOService" }, { },
            native_64 ? "IOService:/IO80211Controller"
                      : "IOService:/AppleARMIODevice/IO80211Controller",
            parent
        };
        // The BSD identity belongs to IO80211Interface. Publishing it on
        // the controller makes IOBSDNameMatching resolve the wrong hierarchy.
        service.properties.emplace(std::string { network_root_type_property },
            KernelSharedState::IOKitRegistryProperty {
                KernelSharedState::IOKitRegistryProperty::Kind::String,
                bytes_from_string("airport") });
        service.properties.emplace(std::string { mac_address_property },
            KernelSharedState::IOKitRegistryProperty {
                KernelSharedState::IOKitRegistryProperty::Kind::Data,
                std::vector<std::byte> { wifi_interface_mac_address.begin(),
                    wifi_interface_mac_address.end() } });
        // WiFiManager snapshots controller properties as the firmware device's
        // capability dictionary. Publish an explicit negative capability for
        // the unsupported WAPI protocol so clients receive a normal CFBoolean
        // through the firmware's own property serialization path.
        service.properties.emplace(std::string { wifi_wapi_enabled_property },
            KernelSharedState::IOKitRegistryProperty {
                KernelSharedState::IOKitRegistryProperty::Kind::Boolean,
                { std::byte { 0 } } });
        shared_state.iokit_services.emplace(object, std::move(service));
        return object;
    }

    std::uint32_t ensure_network_stack_service_locked(
        KernelSharedState& shared_state)
    {
        const auto existing = std::find_if(shared_state.iokit_services.begin(),
            shared_state.iokit_services.end(), [](const auto& entry) {
                return entry.second.class_name == io_network_stack_class;
            });
        if (existing != shared_state.iokit_services.end())
            return existing->first;

        const auto object = shared_state.allocate_mach_object();
        static_cast<void>(shared_state.mach_port_objects.create(object));
        shared_state.mach_queues.try_emplace(object);
        shared_state.iokit_services.emplace(
            object, KernelSharedState::IOKitService {
                        std::string { io_network_stack_class }, { "IOService" },
                        { }, "IOService:/IONetworkStack", 0,
                        KernelSharedState::IOKitUserClientKind::NetworkStack });
        return object;
    }

    std::uint32_t ensure_wifi_interface_service_locked(
        KernelSharedState& shared_state, bool native_64)
    {
        if (shared_state.wifi_interface_service != 0)
            return shared_state.wifi_interface_service;

        const auto controller_object =
            ensure_wifi_service_locked(shared_state, native_64);
        const auto object = shared_state.allocate_mach_object();
        shared_state.wifi_interface_service = object;
        static_cast<void>(shared_state.mach_port_objects.create(object));
        shared_state.mach_queues.try_emplace(object);

        KernelSharedState::IOKitService service { std::string {
                                                      io80211_interface_class },
            { std::string { io_ethernet_interface_class },
                std::string { io_network_interface_class }, "IOService" },
            { },
            shared_state.iokit_services.at(controller_object).registry_path +
                "/IO80211Interface",
            controller_object };
        service.properties.emplace(std::string { bsd_name_property },
            KernelSharedState::IOKitRegistryProperty {
                KernelSharedState::IOKitRegistryProperty::Kind::String,
                bytes_from_string("en0") });
        service.properties.emplace(
            std::string { interface_name_prefix_property },
            KernelSharedState::IOKitRegistryProperty {
                KernelSharedState::IOKitRegistryProperty::Kind::String,
                bytes_from_string("en") });
        service.properties.emplace(std::string { interface_unit_property },
            KernelSharedState::IOKitRegistryProperty {
                KernelSharedState::IOKitRegistryProperty::Kind::Number,
                { std::byte { 0 }, std::byte { 0 }, std::byte { 0 },
                    std::byte { 0 } } });
        service.properties.emplace(std::string { interface_type_property },
            KernelSharedState::IOKitRegistryProperty {
                KernelSharedState::IOKitRegistryProperty::Kind::Number,
                { std::byte { 6 }, std::byte { 0 }, std::byte { 0 },
                    std::byte { 0 } } });
        service.properties.emplace(std::string { network_root_type_property },
            KernelSharedState::IOKitRegistryProperty {
                KernelSharedState::IOKitRegistryProperty::Kind::String,
                bytes_from_string("airport") });
        const auto true_property = KernelSharedState::IOKitRegistryProperty {
            KernelSharedState::IOKitRegistryProperty::Kind::Boolean,
            { std::byte { 1 } }
        };
        service.properties.emplace(
            std::string { builtin_interface_property }, true_property);
        service.properties.emplace(
            std::string { primary_interface_property }, true_property);
        service.properties.emplace(std::string { mac_address_property },
            KernelSharedState::IOKitRegistryProperty {
                KernelSharedState::IOKitRegistryProperty::Kind::Data,
                std::vector<std::byte> { wifi_interface_mac_address.begin(),
                    wifi_interface_mac_address.end() } });
        shared_state.iokit_services.emplace(object, std::move(service));
        return object;
    }

    // IORegistryEntry::copyProperty(key, plane, options) visits the entry
    // itself first. The IOService plane is represented by parent_object.
    // In particular, a controller's BSD name lives on its interface child.
    std::optional<KernelSharedState::IOKitRegistryProperty>
    service_property_locked(const KernelSharedState& state,
        std::uint32_t object, const std::string& key, std::uint32_t options)
    {
        constexpr std::uint32_t iterate_recursively = 1;
        constexpr std::uint32_t iterate_parents = 2;
        std::set<std::uint32_t> visited;
        std::vector<std::uint32_t> pending;
        auto current = object;
        for (;;) {
            const auto entry = state.iokit_services.find(current);
            if (entry == state.iokit_services.end())
                return std::nullopt;
            const auto& service = entry->second;
            if (const auto found = service.properties.find(key);
                found != service.properties.end())
                return found->second;
            if (!(options & iterate_recursively) ||
                !visited.insert(current).second)
                return std::nullopt;
            if (options & iterate_parents) {
                if (!service.parent_object)
                    return std::nullopt;
                current = service.parent_object;
            } else {
                for (auto child = state.iokit_services.rbegin();
                    child != state.iokit_services.rend(); ++child) {
                    if (child->second.parent_object == current &&
                        !visited.contains(child->first))
                        pending.push_back(child->first);
                }
                if (pending.empty())
                    return std::nullopt;
                current = pending.back();
                pending.pop_back();
            }
        }
    }

    std::uint32_t resolve_task_name_locked(
        const KernelSharedState& shared_state, std::uint32_t task,
        std::uint32_t name)
    {
        if (const auto object =
                shared_state.mach_namespaces.resolve(task, name)) {
            return *object;
        }
        // Standalone ABI tests may invoke this module without constructing a
        // CompatibilityKernel. A live guest task always has an ipc_space and an
        // unknown name must not accidentally address a same-valued kernel
        // object.
        return shared_state.mach_namespaces.contains_task(task) ? 0U : name;
    }

    std::uint32_t copyout_send_locked(KernelSharedState& shared_state,
        std::uint32_t task, std::uint32_t object)
    {
        if (object == xnu::ipc::null_name)
            return xnu::ipc::null_name;
        return shared_state.mach_namespaces
            .copyout(
                task, object, xnu::ipc::type_mask(xnu::ipc::Right::Send))
            .value_or(xnu::ipc::null_name);
    }

    void populate_matching_services_locked(KernelSharedState& shared_state,
        std::span<const std::byte> matching,
        std::deque<std::uint32_t>& services, std::uint32_t pid,
        bool native_64 = false)
    {
        if (native_64 &&
            serialized_matching_string(matching, "IOProviderClass") ==
                kernel_iokit::power_root_class) {
            if (const auto root =
                    kernel_iokit::ensure_power_root_service_locked(
                        shared_state))
                services.push_back(root);
            return;
        }
        if (const auto bsd_name =
                serialized_matching_string(matching, bsd_name_property)) {
            // BSD-name matching compares an actual registry property.
            // Class/path discovery does not open any returned user client.
            if (!kernel_iokit::seatbelt::can_read_locked(shared_state, pid))
                return;
            if (shared_state.wifi_service_available) {
                static_cast<void>(
                    ensure_wifi_interface_service_locked(shared_state, native_64));
            }
            for (const auto& [object, service] : shared_state.iokit_services) {
                const auto property =
                    service.properties.find(std::string { bsd_name_property });
                if (property == service.properties.end() ||
                    property->second.kind !=
                        KernelSharedState::IOKitRegistryProperty::Kind::
                            String) {
                    continue;
                }
                const auto& value = property->second.value;
                if (value.size() == bsd_name->size() &&
                    std::equal(value.begin(), value.end(), bsd_name->begin(),
                        [](std::byte byte, char character) {
                            return std::to_integer<unsigned char>(byte) ==
                                   static_cast<unsigned char>(character);
                        })) {
                    services.push_back(object);
                }
            }
            return;
        }
        if (contains_text(matching, platform_expert_class)) {
            services.push_back(
                ensure_platform_expert_service_locked(shared_state));
        }
        if (contains_text(matching,
                kernel_iokit::DiagnosticDataService::service_class)) {
            services.push_back(
                kernel_iokit::DiagnosticDataService::ensure_locked(shared_state));
        }
        const auto native_agx =
            native_64 && shared_state.graphics_accelerator ==
                             GraphicsAcceleratorKind::PowerVrG6430;
        if (kernel_iokit::graphics::matches_service(matching, native_agx) &&
            shared_state.graphics_accelerator !=
                GraphicsAcceleratorKind::MbxLite &&
            !shared_state.graphics_driver_bundle.empty()) {
            const auto platform_expert =
                ensure_platform_expert_service_locked(shared_state);
            services.push_back(kernel_iokit::graphics::ensure_service_locked(
                shared_state, platform_expert, native_agx));
        }
        using kernel_iokit::environment::BuiltinHidMatch;
        const auto builtin_hid =
            native_64 &&
            kernel_iokit::environment::supports_builtin_hid_service(
                shared_state);
        const auto hid_match =
            builtin_hid && (contains_text(matching, "IOPropertyMatch") ||
                               contains_text(matching, "IOHIDEventService") ||
                               contains_text(matching, "HIDServiceSupport") ||
                               contains_text(
                                   matching, kernel_iokit::hid::service_class) ||
                               contains_text(matching,
                                   kernel_iokit::hid::n51_button_service_class))
                ? kernel_iokit::environment::match_builtin_hid_service(matching)
                : BuiltinHidMatch::None;
        if (hid_match == BuiltinHidMatch::Sensor) {
            services.push_back(
                kernel_iokit::environment::ensure_hid_service_locked(
                    shared_state));
        } else if (hid_match == BuiltinHidMatch::Digitizer ||
                   hid_match == BuiltinHidMatch::Buttons ||
                   hid_match == BuiltinHidMatch::Generic ||
                   kernel_iokit::hid::matches_service(matching)) {
            const auto platform_expert =
                ensure_platform_expert_service_locked(shared_state);
            if (native_64) {
                for (const auto keyboard : { false, true }) {
                    if ((keyboard && hid_match == BuiltinHidMatch::Digitizer) ||
                        (!keyboard && hid_match == BuiltinHidMatch::Buttons))
                        continue;
                    const auto service =
                        kernel_iokit::hid::ensure_arm64_service_locked(
                            shared_state, platform_expert, keyboard);
                    if (service != 0)
                        services.push_back(service);
                }
                if (hid_match == BuiltinHidMatch::Generic)
                    services.push_back(
                        kernel_iokit::environment::ensure_hid_service_locked(
                            shared_state));
            } else {
                services.push_back(kernel_iokit::hid::ensure_service_locked(
                    shared_state, platform_expert));
                if (shared_state.darwin_version >= DarwinGeneration::Ios10)
                    services.push_back(kernel_iokit::hid::ensure_button_service_locked(
                        shared_state, platform_expert));
                services.push_back(
                    kernel_iokit::environment::ensure_hid_service_locked(
                        shared_state));
            }
        } else if (!builtin_hid &&
                   kernel_iokit::environment::matches_hid_service(matching)) {
            services.push_back(
                kernel_iokit::environment::ensure_hid_service_locked(
                    shared_state));
        }
        if (kernel_iokit::mbx::matches_service(matching) &&
            shared_state.graphics_accelerator ==
                GraphicsAcceleratorKind::MbxLite) {
            const auto platform_expert =
                ensure_platform_expert_service_locked(shared_state);
            services.push_back(kernel_iokit::mbx::ensure_service_locked(
                shared_state, platform_expert));
        }
        if (const auto profile =
                kernel_iokit::baseband::matching_service(matching);
            profile && shared_state.baseband_device_state.available()) {
            // Offline keeps the registry-level service visible so CoreTelephony
            // can observe the modem's normal Offline state. The filesystem
            // boundary rejects the mux transport separately; this service must
            // not be treated as evidence that a physical modem or a data path
            // exists.
            services.push_back(kernel_iokit::baseband::ensure_service_locked(
                shared_state, *profile));
        }
        if (kernel_iokit::audio::matches_service(matching)) {
            const auto audio_services =
                kernel_iokit::audio::ensure_services_locked(shared_state);
            services.insert(
                services.end(), audio_services.begin(), audio_services.end());
        }
        if (shared_state.camera_profile.back_present &&
            kernel_iokit::camera::matches_sensor_service(matching)) {
            const auto platform_expert =
                ensure_platform_expert_service_locked(shared_state);
            services.push_back(
                kernel_iokit::camera::ensure_sensor_service_locked(
                    shared_state, platform_expert));
        }
        if (const auto service_class =
                kernel_iokit::camera::matching_accelerator_service(matching);
            service_class && (*service_class ==
                kernel_iokit::camera::scaler_accelerator_service_class ||
                *service_class == shared_state.camera_profile.iokit_service_class)) {
            const auto platform_expert =
                ensure_platform_expert_service_locked(shared_state);
            services.push_back(
                kernel_iokit::camera::ensure_accelerator_service_locked(
                    shared_state, platform_expert, *service_class));
        }
        if (kernel_iokit::jpeg::matches_service(matching)) {
            const auto platform_expert =
                ensure_platform_expert_service_locked(shared_state);
            services.push_back(kernel_iokit::jpeg::ensure_service_locked(
                shared_state, platform_expert));
        }
        if (contains_text(matching, io_ipod_usb_device_class)) {
            services.push_back(
                ensure_usb_device_mux_service_locked(shared_state));
        }
        if (shared_state.wifi_service_available &&
            contains_text(matching, io80211_controller_class)) {
            // Publish the entire stack before a matching callback can walk it.
            static_cast<void>(
                ensure_wifi_interface_service_locked(shared_state, native_64));
            services.push_back(shared_state.wifi_service);
        }
        if (shared_state.wifi_service_available &&
            (contains_text(matching, io80211_interface_class) ||
                contains_text(matching, io_ethernet_interface_class) ||
                contains_text(matching, io_network_interface_class))) {
            services.push_back(
                ensure_wifi_interface_service_locked(shared_state, native_64));
        }
        // IONetworkStack represents the guest kernel's networking subsystem,
        // not an external Wi-Fi uplink. It remains published for loopback and
        // local IPC even when the host policy intentionally exposes no
        // radio/backend.
        if (contains_text(matching, io_network_stack_class)) {
            services.push_back(
                ensure_network_stack_service_locked(shared_state));
        }
        if (!native_64 && shared_state.wifi_service_available &&
            contains_text(matching, sdio_device_name)) {
            services.push_back(ensure_wifi_bus_service_locked(shared_state));
        }
        // The physical service class is a device capability. Keep generic
        // IOMobileFramebuffer conformance visible while letting each SoC's
        // stock QuartzCore select its own native display-server implementation.
        const auto framebuffer_service_class =
            shared_state.framebuffer_service_class.empty()
                ? apple_h1clcd_class
                : std::string_view { shared_state.framebuffer_service_class };
        const auto alternate = alternate_lcd_class(framebuffer_service_class);
        if (contains_text(matching, framebuffer_service_class) ||
            (!alternate.empty() && contains_text(matching, alternate)) ||
            contains_text(matching, mobile_framebuffer_class) ||
            kernel_iokit::BacklightControl::matches(matching)) {
            services.push_back(
                ensure_mobile_framebuffer_service_locked(shared_state));
        }
        const auto external_class =
            shared_state.external_framebuffer.service_class;
        if (!external_class.empty() &&
            (contains_text(matching, external_class) ||
                contains_text(matching, mobile_framebuffer_class))) {
            services.push_back(
                ensure_mobile_framebuffer_service_locked(shared_state, true));
        }
        if (contains_text(matching, core_surface_root_class)) {
            services.push_back(
                ensure_core_surface_root_service_locked(shared_state));
        }
        if (kernel_iokit::mobile_file_integrity::matches_service(matching)) {
            services.push_back(
                kernel_iokit::mobile_file_integrity::ensure_service_locked(
                    shared_state));
        }
        if (native_64 && shared_state.key_store &&
            serialized_matching_string(matching, "IOProviderClass") ==
                kernel_iokit::keybag::aes_service_class) {
            services.push_back(kernel_iokit::keybag::ensure_aes_service_locked(
                shared_state, ensure_platform_expert_service_locked(shared_state)));
        }
        if (shared_state.apple_key_store_available &&
            kernel_iokit::keybag::matches_service(matching)) {
            const auto platform_expert =
                ensure_platform_expert_service_locked(shared_state);
            services.push_back(kernel_iokit::keybag::ensure_service_locked(
                shared_state, platform_expert));
        }
        if (shared_state.virtual_effaceable_storage_available &&
            kernel_iokit::keybag::matches_effaceable_storage_service(
                matching)) {
            const auto platform_expert =
                ensure_platform_expert_service_locked(shared_state);
            services.push_back(
                kernel_iokit::keybag::ensure_effaceable_storage_service_locked(
                    shared_state, platform_expert));
        }
        if (kernel_iokit::battery::matches_service(matching)) {
            services.push_back(
                kernel_iokit::battery::ensure_service_locked(shared_state));
        }
        if (kernel_iokit::environment::matches_service(matching,
                shared_state)) {
            services.push_back(
                kernel_iokit::environment::ensure_service_locked(shared_state));
        }
    }

    template <std::size_t Size>
    std::uint32_t write_reply(AddressSpace& memory, std::uint32_t address,
        const std::array<std::uint32_t, Size>& reply)
    {
        for (std::size_t index = 0; index < reply.size(); ++index) {
            if (!memory.write32(
                    address + static_cast<std::uint32_t>(index * 4U),
                    reply[index])) {
                return mach_rcv_invalid_data;
            }
        }
        return 0;
    }

    std::uint32_t write_port_reply(AddressSpace& memory, std::uint32_t address,
        std::uint32_t local_port, std::uint32_t message_id, std::uint32_t port)
    {
        const std::array<std::uint32_t, 10> reply {
            0x80000012U,
            40,
            local_port,
            0,
            0,
            message_id + 100,
            1,
            port,
            0,
            0x00110000U,
        };
        return write_reply(memory, address, reply);
    }

    std::optional<KernelSharedState::IOKitUserClientKind>
    service_user_client_kind_locked(
        const KernelSharedState& shared_state, std::uint32_t service_object)
    {
        const auto service = shared_state.iokit_services.find(service_object);
        if (service == shared_state.iokit_services.end())
            return std::nullopt;
        return service->second.user_client_kind;
    }

    std::optional<KernelSharedState::IOKitUserClientKind>
    connection_user_client_kind_locked(
        const KernelSharedState& shared_state, std::uint32_t connection_object)
    {
        const auto connection =
            shared_state.iokit_connections.find(connection_object);
        if (connection == shared_state.iokit_connections.end())
            return std::nullopt;
        return service_user_client_kind_locked(
            shared_state, connection->second.service_port);
    }

} // namespace

std::vector<std::byte> kernel_iokit::matching_xml(std::span<const std::byte> bytes)
{
    const auto matching = binary::Decoder(bytes).matching();
    return matching ? serialize_property(*matching) : std::vector<std::byte> {};
}

std::deque<std::uint32_t> kernel_iokit::matching_services_locked(
    KernelSharedState& state, std::span<const std::byte> matching,
    std::uint32_t pid)
{
    std::deque<std::uint32_t> services;
    populate_matching_services_locked(state, matching, services, pid, true);
    return services;
}

std::vector<std::byte> kernel_iokit::serialize_registry_property_locked(
    const KernelSharedState& state, std::uint32_t object, std::string_view name,
    std::string_view plane, std::uint32_t options, bool use_binary)
{
    const auto encode = [use_binary](const KernelSharedState::IOKitRegistryProperty& value) {
        return use_binary ? binary::Encoder::encode(value) : serialize_property(value);
    };
    if (requests_property_keys(state.darwin_version, name)) {
        const auto keys = read_registry_properties_locked(state, object,
            mach_task_identity::initial_io_registry_options_name,
            registry_property_keys);
        return keys ? encode(*keys) : std::vector<std::byte> { };
    }
    constexpr std::uint32_t iterate_recursively = 1U;
    constexpr std::uint32_t iterate_parents = 2U;
    const std::string key { name };
    const auto belongs_to_plane = [&](std::uint32_t entry,
                                      const auto& service) {
        if (entry == state.iokit_registry_root_object)
            return true;
        const std::string_view path { service.registry_path };
        const auto separator = path.find(':');
        return separator == std::string_view::npos
                   ? plane == "IOService"
                   : path.substr(0, separator) == plane;
    };
    std::vector<std::uint32_t> pending { object };
    std::set<std::uint32_t> visited;
    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        if (!visited.insert(current).second)
            continue;
        if (auto value = read_registry_property_locked(state, current, key, encode))
            return std::move(*value);
        const auto service = state.iokit_services.find(current);
        if ((options & iterate_recursively) == 0 || plane.empty() ||
            (service != state.iokit_services.end() &&
                !belongs_to_plane(current, service->second)))
            continue;
        if ((options & iterate_parents) != 0) {
            if (service == state.iokit_services.end() ||
                service->second.parent_object == 0)
                continue;
            const auto parent =
                state.iokit_services.find(service->second.parent_object);
            if (service->second.parent_object ==
                    state.iokit_registry_root_object ||
                (parent != state.iokit_services.end() &&
                    belongs_to_plane(parent->first, parent->second)))
                pending.push_back(service->second.parent_object);
        } else {
            for (auto child = state.iokit_services.rbegin();
                child != state.iokit_services.rend(); ++child) {
                if (child->second.parent_object == current &&
                    belongs_to_plane(child->first, child->second))
                    pending.push_back(child->first);
            }
        }
    }
    return { };
}

kernel_iokit::RegistryPropertyBytes kernel_iokit::registry_property_bytes_locked(
    const KernelSharedState& state, std::uint32_t object,
    std::string_view name, std::size_t capacity)
{
    const auto convert = [capacity](const auto& property) -> RegistryPropertyBytes {
        using Kind = KernelSharedState::IOKitRegistryProperty::Kind;
        auto value = std::span<const std::byte> { property.value };
        const bool string = property.kind == Kind::String;
        switch (property.kind) {
        case Kind::Boolean: {
            static constexpr char yes[] = "Yes";
            static constexpr char no[] = "No";
            value = !value.empty() && value.front() != std::byte { }
                ? std::as_bytes(std::span<const char> { yes })
                : std::as_bytes(std::span<const char> { no });
            break;
        }
        case Kind::String:
            value = value.first(static_cast<std::size_t>(
                std::ranges::find(value, std::byte { }) - value.begin()));
            break;
        case Kind::Data:
        case Kind::Number:
            break;
        case Kind::Array:
        case Kind::Dictionary:
            return { iokit_abi::bad_argument, { } };
        }
        if (value.size() > capacity || (string && value.size() == capacity))
            return { iokit_abi::ipc_error, { } };
        RegistryPropertyBytes result { iokit_abi::success, { value.begin(), value.end() } };
        if (string)
            result.bytes.push_back(std::byte { });
        return result;
    };
    auto result = read_registry_property_locked(state, object, std::string { name }, convert);
    if (!result)
        return { iokit_abi::no_resources, { } };
    return std::move(*result);
}

std::optional<kernel_iokit::SerializedRegistryProperties>
kernel_iokit::serialize_registry_properties_locked(const KernelSharedState& state,
    std::uint32_t object, std::uint32_t options_object, bool use_binary)
{
    return read_registry_properties_locked(state, object, options_object,
        [use_binary](const RegistryProperties& properties) {
            return SerializedRegistryProperties {
                use_binary ? binary::Encoder::encode(properties) : serialize_properties(properties),
                properties.size() };
        });
}

std::optional<std::uint32_t> handle_iokit_mach_request(AddressSpace& memory,
    Output& output, KernelSharedState& shared_state, ProcessContext& process,
    std::uint32_t message_id, std::uint32_t message_address,
    std::uint32_t send_size, std::uint32_t receive_size,
    std::uint32_t remote_port, std::uint32_t local_port,
    IOKitMachCallSite call_site, SurfaceStore* surfaces,
    IOKitMethodHle::Call* native_call, std::optional<std::uint32_t> resolved_object)
{
    // Include private extensions beyond the generated device.defs table.
    // Keep the unhandled-object trace when explicitly requested.
    constexpr auto last = static_cast<std::uint32_t>(
        iokit_abi::Message::ServiceGetMatchingServiceAfterVariableOutput);
    if ((message_id < device_mig::subsystem_base || message_id > last) &&
        !output.enabled("[iokit]"))
        return std::nullopt;

    {
        std::lock_guard mach_lock { shared_state.mach_mutex };
        if (!resolved_object)
            resolved_object = resolve_task_name_locked(shared_state, process.pid, remote_port);
        const auto remote_object = *resolved_object;
        using namespace kernel_iokit::seatbelt;
        const bool denied_properties =
            reads_properties(message_id) &&
            !can_read_locked(shared_state, process.pid);
        constexpr auto set_client_properties =
            device_mig::id(device_mig::Routine::io_connect_set_properties);
        const auto connection =
            shared_state.iokit_connections.contains(remote_object);
        bool denied_connection =
            connection && message_id != set_client_properties &&
            uses_connection(message_id) &&
            !can_use_locked(shared_state, process.pid, remote_object);
        constexpr auto add_client =
            device_mig::id(device_mig::Routine::io_connect_add_client);
        if (!denied_connection && message_id == add_client && connection) {
            constexpr auto argument =
                device_mig::io_connect_add_client_arguments[1];
            const auto target =
                send_size >= argument.request_offset + 4U
                    ? memory.read32(message_address + argument.request_offset)
                          .value_or(0)
                    : 0U;
            denied_connection =
                target != 0 && !can_use_locked(shared_state, process.pid,
                                   resolve_task_name_locked(
                                       shared_state, process.pid, target));
        }
        if (denied_properties || denied_connection) {
            if (receive_size < 36U)
                return mach_rcv_invalid_data;
            return write_status_reply(memory, message_address, local_port,
                message_id, iokit_abi::not_permitted);
        }
    }
    const auto remote_object = *resolved_object;
    const bool async_method = message_id ==
        static_cast<std::uint32_t>(iokit_abi::Message::ConnectAsyncMethod);
    if (remote_object == xnu::ipc::null_name) {
        if (async_method ||
            message_id == static_cast<std::uint32_t>(
                iokit_abi::Message::ConnectSetNotificationPort) ||
            message_id ==
                static_cast<std::uint32_t>(iokit_abi::Message::ConnectMethod)) {
            output.write("[iokit] invalid-connection pid=" +
                         std::to_string(process.pid) +
                         " connection-name=" + std::to_string(remote_port) +
                         " id=" + std::to_string(message_id) + "\n");
        }
        return std::nullopt;
    }
    if (const auto power_result = kernel_iokit::handle_power_mach_request(
            memory, output, shared_state, process, message_id, message_address,
            receive_size, remote_object, local_port)) {
        return power_result;
    }
    if (const auto display_result =
            kernel_iokit::display::handle_notification_port_request(memory,
                output, shared_state, process, message_id, message_address,
                send_size, receive_size, remote_object, local_port)) {
        return display_result;
    }
    if (const auto audio_result = kernel_iokit::audio::handle_mach_request(
            memory, output, shared_state, process, message_id, message_address,
            send_size, receive_size, remote_object, local_port)) {
        return audio_result;
    }
    if (const auto camera_result =
            kernel_iokit::camera::handle_notification_port_request(memory,
                output, shared_state, process, message_id, message_address,
                send_size, receive_size, remote_object, local_port)) {
        return camera_result;
    }
    if (const auto hid_result = kernel_iokit::hid::handle_mach_request(memory,
            output, shared_state, process, message_id, message_address,
            send_size, receive_size, remote_object, local_port)) {
        return hid_result;
    }
    if (message_id == static_cast<std::uint32_t>(
                          iokit_abi::Message::ConnectSetNotificationPort)) {
        std::optional<KernelSharedState::IOKitUserClientKind> profile;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            profile = connection_user_client_kind_locked(
                shared_state, remote_object);
        }
        if (profile &&
            *profile != KernelSharedState::IOKitUserClientKind::Display) {
            output.write(
                "[iokit] notification-port pid=" + std::to_string(process.pid) +
                " connection-object=" + std::to_string(remote_object) +
                " profile=" +
                std::string { user_client_kind_name(*profile) } +
                " result=unsupported\n");
            return write_status_reply(memory, message_address, local_port,
                message_id, iokit_abi::unsupported);
        }
    }
    if (const auto graphics_result =
            kernel_iokit::graphics::handle_mach_request(memory, shared_state,
                process, message_id, message_address, send_size, receive_size,
                remote_object, local_port)) {
        return *graphics_result;
    }
    if (message_id ==
        static_cast<std::uint32_t>(iokit_abi::Message::ConnectMapMemory)) {
        std::optional<KernelSharedState::IOKitUserClientKind> profile;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            profile = connection_user_client_kind_locked(
                shared_state, remote_object);
        }
        if (profile &&
            *profile != KernelSharedState::IOKitUserClientKind::Display) {
            output.write(
                "[iokit] map-memory pid=" + std::to_string(process.pid) +
                " connection-object=" + std::to_string(remote_object) +
                " profile=" +
                std::string { user_client_kind_name(*profile) } +
                " result=unsupported\n");
            return write_status_reply(memory, message_address, local_port,
                message_id, iokit_abi::unsupported);
        }
    }
    if (message_id == device_mig::id(device_mig::Routine::io_make_matching)) {
        std::array<std::uint32_t, make_matching_arguments.size()>
            element_counts { };
        element_counts[3] =
            memory
                .read32(message_address +
                        make_matching_arguments[3].request_count_offset)
                .value_or(make_matching_arguments[3].wire_size + 1U);
        const auto request_layout =
            xnu::mig::compute_wire_layout(make_matching_arguments,
                xnu::mig::WireLayoutSide::Request, element_counts);
        if (!request_layout || element_counts[3] == 0 ||
            element_counts[3] > make_matching_arguments[3].wire_size ||
            (*request_layout)[3].offset + element_counts[3] > send_size) {
            return mach_rcv_invalid_data;
        }
        const auto type =
            memory.read32(message_address + (*request_layout)[1].offset)
                .value_or(0);
        const auto input_bytes = memory.read_bytes(
            message_address + (*request_layout)[3].offset, element_counts[3]);
        if (!input_bytes)
            return mach_rcv_invalid_data;

        std::span<const std::byte> input { *input_bytes };
        if (const auto terminator =
                std::find(input.begin(), input.end(), std::byte { 0 });
            terminator != input.end()) {
            input = input.first(static_cast<std::size_t>(
                std::distance(input.begin(), terminator)));
        }
        std::string matching { "<dict ID=\"0\">" };
        if (type == io_service_matching_type) {
            matching +=
                "<key>IOProviderClass</key><string ID=\"1\">IOService</string>";
        } else if (type == io_bsd_name_matching_type) {
            matching +=
                "<key>IOProviderClass</key><string ID=\"1\">IOService</string>"
                "<key>BSD Name</key><string ID=\"2\">" +
                xml_escape(input) + "</string>";
        } else if (type == io_of_path_matching_type) {
            matching += "<key>IOPathMatch</key><string ID=\"1\">IODeviceTree:" +
                        xml_escape(input) + "</string>";
        } else {
            constexpr std::uint32_t reply_size = 36U;
            if (receive_size < reply_size)
                return mach_rcv_invalid_data;
            const std::array<std::uint32_t, reply_size / sizeof(std::uint32_t)>
                reply { mach_reply_bits, reply_size, local_port, 0, 0,
                    message_id + mig_reply_id_delta, mach_ndr_native,
                    mach_ndr_little_endian, iokit_abi::unsupported };
            return write_reply(memory, message_address, reply);
        }
        matching += "</dict>";
        matching.push_back('\0');
        if (matching.size() > make_matching_arguments[4].wire_size)
            return mach_rcv_invalid_data;

        const auto matching_count = static_cast<std::uint32_t>(matching.size());
        element_counts.fill(0);
        element_counts[4] = matching_count;
        const auto reply_layout =
            xnu::mig::compute_wire_layout(make_matching_arguments,
                xnu::mig::WireLayoutSide::Reply, element_counts);
        if (!reply_layout)
            return mach_rcv_invalid_data;
        const auto reply_size =
            (*reply_layout)[4].offset + align_mig_field(matching_count);
        if (reply_size > receive_size)
            return mach_rcv_invalid_data;
        const std::vector<std::byte> cleared_reply(reply_size);
        if (!memory.copy_in(message_address, cleared_reply))
            return mach_rcv_invalid_data;
        const auto type_word =
            8U | (8U << 8U) |
            (static_cast<std::uint32_t>(make_matching_arguments[4].wire_size)
                << 16U) |
            (1U << 28U);
        const std::array<std::uint32_t, 11> reply { mach_reply_bits, reply_size,
            local_port, 0, 0, message_id + mig_reply_id_delta, mach_ndr_native,
            mach_ndr_little_endian, iokit_abi::success, type_word,
            matching_count };
        if (write_reply(memory, message_address, reply) != 0 ||
            !memory.copy_in(message_address + (*reply_layout)[4].offset,
                std::span<const std::byte> {
                    reinterpret_cast<const std::byte*>(matching.data()),
                    matching.size() })) {
            return mach_rcv_invalid_data;
        }
        return 0;
    }

    if (message_id ==
        static_cast<std::uint32_t>(iokit_abi::Message::RegistryGetRootEntry)) {
        if (receive_size < 40U)
            return mach_rcv_invalid_data;
        std::uint32_t root_object = xnu::ipc::null_name;
        std::uint32_t root_name = xnu::ipc::null_name;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            root_object = shared_state.iokit_registry_root_object;
            root_name =
                copyout_send_locked(shared_state, process.pid, root_object);
        }
        output.write("[iokit] root-entry pid=" + std::to_string(process.pid) +
                     " master-object=" + std::to_string(remote_object) +
                     " root-object=" + std::to_string(root_object) +
                     " root-name=" + std::to_string(root_name) + "\n");
        return write_port_reply(
            memory, message_address, local_port, message_id, root_name);
    }

    if (message_id ==
        static_cast<std::uint32_t>(iokit_abi::Message::RegistryEntryGetId)) {
        // XNU IOUserClient.cpp returns IORegistryEntry::getRegistryEntryID().
        // Our registry objects have stable, globally unique identities; use
        // the same identity already exposed by the IORegistryEntryID property.
        constexpr std::uint32_t reply_size = 44U;
        if (send_size != 24U || receive_size < reply_size)
            return mach_rcv_invalid_data;
        bool is_entry;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            is_entry = remote_object != 0U &&
                (shared_state.iokit_services.contains(remote_object) ||
                    shared_state.iokit_registry_root_object == remote_object ||
                    resolve_task_name_locked(shared_state, process.pid,
                        process.io_registry_options_port) == remote_object);
        }
        if (!is_entry)
            return write_status_reply(memory, message_address, local_port,
                message_id, iokit_abi::bad_argument);
        const std::array<std::uint32_t, reply_size / sizeof(std::uint32_t)>
            reply { mach_reply_bits, reply_size, local_port, 0U, 0U,
                message_id + mig_reply_id_delta, mach_ndr_native,
                mach_ndr_little_endian, iokit_abi::success, remote_object, 0U };
        return write_reply(memory, message_address, reply);
    }

    if (message_id == static_cast<std::uint32_t>(
                          iokit_abi::Message::ServiceGetMatchingServices)) {
        // io_service_get_matching_services uses the Darwin 8 c_string wire
        // form generated from device.defs. Until a modeled service matches,
        // return a valid empty iterator so callers take their no-hardware path.
        // receive_size is the mach_msg receive capacity, not the request's
        // send size. Validate only the minimum port reply here; AddressSpace
        // reads below validate the independently sized request buffer.
        if (receive_size < 40U)
            return mach_rcv_invalid_data;
        const auto matching_count =
            memory
                .read32(message_address +
                        matching_services_matching.request_count_offset)
                .value_or(0);
        const auto matching =
            matching_count != 0 && matching_count <= 512U
                ? memory.read_bytes(
                      message_address +
                          matching_services_matching.request_offset,
                      matching_count)
                : std::nullopt;
        if (!matching)
            return mach_rcv_invalid_data;

        std::uint32_t iterator_object = 0;
        std::uint32_t iterator_name = 0;
        std::size_t matching_service_count = 0;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            iterator_object = shared_state.allocate_mach_object();
            static_cast<void>(
                shared_state.mach_port_objects.create(iterator_object));
            auto [iterator, inserted] =
                shared_state.iokit_iterators.try_emplace(iterator_object);
            static_cast<void>(inserted);
            populate_matching_services_locked(
                shared_state, *matching, iterator->second.pending, process.pid);
            matching_service_count = iterator->second.pending.size();
            iterator_name =
                copyout_send_locked(shared_state, process.pid, iterator_object);
        }
        output.write("[iokit] matching pid=" + std::to_string(process.pid) +
                     " bytes=" + std::to_string(matching->size()) +
                     " iterator-name=" + std::to_string(iterator_name) +
                     " iterator-object=" + std::to_string(iterator_object) +
                     " matches=" + std::to_string(matching_service_count) +
                     (matching_service_count == 0
                             ? " matching-hex=" + matching_hex(*matching)
                             : "") +
                     "\n");
        return write_port_reply(
            memory, message_address, local_port, message_id, iterator_name);
    }

    if (message_id != 0U &&
        message_id == single_service_message_id(shared_state.darwin_version)) {
        // Darwin 11's private singular routine carries the same serialized
        // matching dictionary as the public plural call but returns the first
        // service port directly. Reuse the registry matcher so every modeled
        // service class follows one implementation and an empty match remains
        // a successful null object, as IOServiceGetMatchingService expects.
        using namespace iokit_abi::service_get_matching_service_v1;
        if (receive_size < minimum_port_reply_size ||
            send_size < matching_offset) {
            return mach_rcv_invalid_data;
        }
        const auto matching_count =
            memory.read32(message_address + matching_count_offset).value_or(0);
        if (matching_count == 0 || matching_count > maximum_matching_size ||
            matching_offset + matching_count > send_size) {
            return mach_rcv_invalid_data;
        }
        const auto matching = memory.read_bytes(
            message_address + matching_offset, matching_count);
        if (!matching)
            return mach_rcv_invalid_data;

        std::uint32_t service_object = xnu::ipc::null_name;
        std::uint32_t service_name = xnu::ipc::null_name;
        std::size_t matching_service_count = 0;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            std::deque<std::uint32_t> services;
            populate_matching_services_locked(
                shared_state, *matching, services, process.pid);
            matching_service_count = services.size();
            if (!services.empty()) {
                service_object = services.front();
                service_name = copyout_send_locked(
                    shared_state, process.pid, service_object);
            }
        }
        output.write(
            "[iokit] matching-one pid=" + std::to_string(process.pid) +
            " bytes=" + std::to_string(matching->size()) +
            " service-name=" + std::to_string(service_name) +
            " service-object=" + std::to_string(service_object) +
            " matches=" + std::to_string(matching_service_count) +
            (matching_service_count == 0
                    ? " matching-hex=" + matching_hex(*matching)
                    : "") +
            "\n");
        return write_port_reply(
            memory, message_address, local_port, message_id, service_name);
    }

    if (message_id == static_cast<std::uint32_t>(
                          iokit_abi::Message::ServiceAddNotification)) {
        // io_service_add_notification. iPhoneOS 1.0 uses routine 0xb21 for
        // the inline matching form. The returned iterator contains services
        // which already matched when notification registration completed.
        if (receive_size < 40U)
            return mach_rcv_invalid_data;
        const auto descriptor_count =
            memory
                .read32(message_address +
                        darwin::mig_wire::complex_descriptor_count_offset)
                .value_or(0);
        const auto notification_port =
            memory
                .read32(message_address + notification_wake_port.request_offset)
                .value_or(0);
        const auto type_count =
            memory
                .read32(
                    message_address + notification_type.request_count_offset)
                .value_or(0);
        std::array<std::uint32_t,
            device_mig::io_service_add_notification_arguments.size()>
            element_counts { };
        element_counts[1] = type_count;
        const auto type_layout = xnu::mig::compute_wire_layout(
            device_mig::io_service_add_notification_arguments,
            xnu::mig::WireLayoutSide::Request, element_counts);
        if (!type_layout)
            return mach_rcv_invalid_data;
        const auto matching_count_offset = (*type_layout)[2].count_offset;
        const auto matching_count =
            memory.read32(message_address + matching_count_offset).value_or(0);
        element_counts[2] = matching_count;
        const auto matching_layout = xnu::mig::compute_wire_layout(
            device_mig::io_service_add_notification_arguments,
            xnu::mig::WireLayoutSide::Request, element_counts);
        if (!matching_layout)
            return mach_rcv_invalid_data;
        const auto reference_count =
            memory.read32(message_address + (*matching_layout)[4].count_offset)
                .value_or(0);
        element_counts[4] = reference_count;
        const auto complete_layout = xnu::mig::compute_wire_layout(
            device_mig::io_service_add_notification_arguments,
            xnu::mig::WireLayoutSide::Request, element_counts);
        if (!complete_layout)
            return mach_rcv_invalid_data;
        const auto type_bytes = memory.read_bytes(
            message_address + (*complete_layout)[1].offset, type_count);
        const auto matching_bytes = memory.read_bytes(
            message_address + (*complete_layout)[2].offset, matching_count);
        const auto reference_bytes =
            memory.read_bytes(message_address + (*complete_layout)[4].offset,
                reference_count * notification_reference.element_size);
        if (descriptor_count != 1 || !type_bytes || !matching_bytes ||
            !reference_bytes) {
            return mach_rcv_invalid_data;
        }

        std::uint32_t iterator_object = 0;
        std::uint32_t iterator_name = 0;
        std::size_t matching_service_count = 0;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            const auto notification_object = resolve_task_name_locked(
                shared_state, process.pid, notification_port);
            if (notification_object == xnu::ipc::null_name) {
                return mach_rcv_invalid_data;
            }
            iterator_object = shared_state.allocate_mach_object();
            static_cast<void>(
                shared_state.mach_port_objects.create(iterator_object));
            auto [iterator, inserted] =
                shared_state.iokit_iterators.try_emplace(iterator_object);
            static_cast<void>(inserted);
            iterator->second.kind =
                KernelSharedState::IOKitIterator::Kind::MatchingNotification;
            populate_matching_services_locked(
                shared_state, *matching_bytes, iterator->second.pending, process.pid);
            matching_service_count = iterator->second.pending.size();
            std::string type;
            type.reserve(type_bytes->size());
            for (const auto byte : *type_bytes) {
                type.push_back(static_cast<char>(byte));
            }
            if (!type.empty() && type.back() == '\0')
                type.pop_back();
            shared_state.iokit_notifications.push_back(
                KernelSharedState::IOKitNotification { process.pid,
                    notification_object, std::move(type),
                    std::move(*matching_bytes) });
            iterator_name =
                copyout_send_locked(shared_state, process.pid, iterator_object);
        }
        output.write("[iokit] notification pid=" + std::to_string(process.pid) +
                     " port=" + std::to_string(notification_port) +
                     " iterator-name=" + std::to_string(iterator_name) +
                     " iterator-object=" + std::to_string(iterator_object) +
                     " matches=" + std::to_string(matching_service_count) +
                     " matching-hex=" + matching_hex(*matching_bytes) + "\n");
        return write_port_reply(
            memory, message_address, local_port, message_id, iterator_name);
    }

    if (message_id ==
        static_cast<std::uint32_t>(iokit_abi::Message::IteratorNext)) {
        if (receive_size < 40)
            return mach_rcv_invalid_data;
        std::uint32_t object_port = 0;
        std::uint32_t object_name = 0;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            if (auto iterator =
                    shared_state.iokit_iterators.find(remote_object);
                iterator != shared_state.iokit_iterators.end() &&
                !iterator->second.pending.empty()) {
                object_port = iterator->second.pending.front();
                iterator->second.pending.pop_front();
                object_name =
                    copyout_send_locked(shared_state, process.pid, object_port);
            }
        }
        output.write(
            "[iokit] iterator-next pid=" + std::to_string(process.pid) +
            " iterator-object=" + std::to_string(remote_object) +
            " service-object=" + std::to_string(object_port) + "\n");
        return write_port_reply(
            memory, message_address, local_port, message_id, object_name);
    }

    if (message_id ==
            device_mig::id(device_mig::Routine::io_object_get_class) ||
        message_id ==
            device_mig::id(device_mig::Routine::io_registry_entry_get_name)) {
        std::string name;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            if (const auto service =
                    shared_state.iokit_services.find(remote_object);
                service != shared_state.iokit_services.end()) {
                name = service->second.class_name;
            }
        }
        if (name.empty())
            return mach_rcv_invalid_data;
        name.push_back('\0');
        const auto& argument =
            message_id ==
                    device_mig::id(device_mig::Routine::io_object_get_class)
                ? object_class_name
                : registry_entry_name;
        const auto name_size = static_cast<std::uint32_t>(name.size());
        const auto reply_size = static_cast<std::uint32_t>(
            argument.reply_offset + ((name_size + sizeof(std::uint32_t) - 1U) &
                                        ~(sizeof(std::uint32_t) - 1U)));
        if (receive_size < reply_size)
            return mach_rcv_invalid_data;
        const auto type_word =
            8U | (8U << 8U) |
            (static_cast<std::uint32_t>(argument.wire_size) << 16U) |
            (1U << 28U);
        const std::array<std::uint32_t, 11> reply {
            mach_reply_bits,
            reply_size,
            local_port,
            0,
            0,
            message_id + mig_reply_id_delta,
            mach_ndr_native,
            mach_ndr_little_endian,
            iokit_abi::success,
            type_word,
            name_size,
        };
        if (write_reply(memory, message_address, reply) != 0 ||
            !memory.copy_in(message_address + argument.reply_offset,
                std::span<const std::byte> {
                    reinterpret_cast<const std::byte*>(name.data()),
                    name.size() })) {
            return mach_rcv_invalid_data;
        }
        return 0;
    }

    if (message_id ==
        device_mig::id(device_mig::Routine::io_object_conforms_to)) {
        constexpr const auto& class_argument =
            device_mig::io_object_conforms_to_arguments[1];
        constexpr std::uint32_t reply_size = 40U;
        if (receive_size < reply_size)
            return mach_rcv_invalid_data;
        const auto class_count =
            memory.read32(message_address + class_argument.request_count_offset)
                .value_or(0);
        const auto class_bytes =
            class_count != 0 && class_count <= class_argument.wire_size &&
                    class_argument.request_offset + class_count <= send_size
                ? memory.read_bytes(
                      message_address + class_argument.request_offset,
                      class_count)
                : std::nullopt;
        if (!class_bytes)
            return mach_rcv_invalid_data;
        std::string class_name;
        class_name.reserve(class_bytes->size());
        for (const auto byte : *class_bytes)
            class_name.push_back(
                static_cast<char>(std::to_integer<unsigned char>(byte)));
        if (!class_name.empty() && class_name.back() == '\0')
            class_name.pop_back();

        bool conforms = false;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            if (const auto service =
                    shared_state.iokit_services.find(remote_object);
                service != shared_state.iokit_services.end()) {
                conforms = service->second.class_name == class_name ||
                           std::find(service->second.conforms_to.begin(),
                               service->second.conforms_to.end(),
                               class_name) != service->second.conforms_to.end();
            }
        }
        const std::array<std::uint32_t, reply_size / sizeof(std::uint32_t)>
            reply {
                mach_reply_bits,
                reply_size,
                local_port,
                0,
                0,
                message_id + mig_reply_id_delta,
                mach_ndr_native,
                mach_ndr_little_endian,
                iokit_abi::success,
                conforms ? 1U : 0U,
            };
        output.write("[iokit] conforms pid=" + std::to_string(process.pid) +
                     " service-object=" + std::to_string(remote_object) +
                     " class=" + class_name +
                     " result=" + std::to_string(conforms) + "\n");
        return write_reply(memory, message_address, reply);
    }

    if (message_id ==
        static_cast<std::uint32_t>(iokit_abi::Message::RegistryEntryFromPath)) {
        if (receive_size < 40)
            return mach_rcv_invalid_data;
        const auto path_count =
            memory
                .read32(message_address +
                        registry_entry_from_path.request_count_offset)
                .value_or(0);
        const auto path_bytes =
            path_count != 0 &&
                    path_count <= registry_entry_from_path.wire_size &&
                    registry_entry_from_path.request_offset + path_count <=
                        send_size
                ? memory.read_bytes(
                      message_address + registry_entry_from_path.request_offset,
                      path_count)
                : std::nullopt;
        if (!path_bytes)
            return mach_rcv_invalid_data;
        std::string path;
        path.reserve(path_bytes->size());
        for (const auto byte : *path_bytes)
            path.push_back(
                static_cast<char>(std::to_integer<unsigned char>(byte)));
        if (!path.empty() && path.back() == '\0')
            path.pop_back();

        std::uint32_t entry_object = 0;
        std::uint32_t entry_name = 0;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            // Path lookup must see the same lazily published providers as
            // class matching, including before the first matching request.
            std::deque<std::uint32_t> providers;
            populate_matching_services_locked(shared_state,
                std::as_bytes(std::span { path.data(), path.size() }),
                providers, process.pid);
            const auto service =
                std::find_if(shared_state.iokit_services.begin(),
                    shared_state.iokit_services.end(),
                    [&path](const auto& candidate) {
                        return candidate.second.registry_path == path;
                    });
            if (service != shared_state.iokit_services.end()) {
                entry_object = service->first;
            } else if (path == "IODeviceTree:/buttons" &&
                       shared_state.ringer_switch_function) {
                // MobileGestalt discovers the physical switch here before
                // SpringBoard will act on Telephony/Ring HID events.
                const auto data = std::as_bytes(
                    std::span { *shared_state.ringer_switch_function });
                entry_object = publish_device_tree_entry_locked(shared_state,
                    path,
                    { { "function-button_ringerab",
                        { KernelSharedState::IOKitRegistryProperty::Kind::Data,
                            { data.begin(), data.end() } } } });
            } else if (path == "IODeviceTree:/product" &&
                       shared_state.device_product_id) {
                // MobileGestalt uses this binary ID to select the board's
                // VirtualAudio routing database, including the input ports.
                const auto data = std::as_bytes(
                    std::span { *shared_state.device_product_id });
                entry_object = publish_device_tree_entry_locked(shared_state,
                    path,
                    { { "product-id",
                        { KernelSharedState::IOKitRegistryProperty::Kind::Data,
                            { data.begin(), data.end() } } } });
            } else if (path == "IODeviceTree:/arm-io/isp" &&
                       shared_state.camera_profile.back_present) {
                // MobileGestalt reads four-byte device-tree cells. Host
                // permissions affect frame delivery, not guest capabilities.
                entry_object = publish_device_tree_entry_locked(shared_state,
                    path,
                    { { "camera-rear", uint32_data_property(1) },
                        { "camera-front",
                            uint32_data_property(
                                shared_state.camera_profile.front_present) } });
            } else if (path == "IODeviceTree:/chosen") {
                auto properties = registry_options_properties(shared_state);
                properties.emplace("unique-chip-id",
                    KernelSharedState::IOKitRegistryProperty {
                        KernelSharedState::IOKitRegistryProperty::Kind::Data,
                        kernel_iokit::virtual_chip_id(shared_state) });
                entry_object = publish_device_tree_entry_locked(
                    shared_state, path, std::move(properties));
            } else {
                entry_object = resolve_task_name_locked(shared_state, process.pid,
                    process.io_registry_options_port);
            }
            entry_name =
                copyout_send_locked(shared_state, process.pid, entry_object);
        }
        return write_port_reply(
            memory, message_address, local_port, message_id, entry_name);
    }

    if (message_id ==
        device_mig::id(device_mig::Routine::io_registry_entry_get_path)) {
        std::string path;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            if (const auto service =
                    shared_state.iokit_services.find(remote_object);
                service != shared_state.iokit_services.end()) {
                path = service->second.registry_path;
            }
        }
        if (path.empty())
            return mach_rcv_invalid_data;
        path.push_back('\0');
        const auto path_size = static_cast<std::uint32_t>(path.size());
        const auto reply_size = static_cast<std::uint32_t>(
            registry_entry_path.reply_offset +
            ((path_size + sizeof(std::uint32_t) - 1U) &
                ~(sizeof(std::uint32_t) - 1U)));
        if (receive_size < reply_size)
            return mach_rcv_invalid_data;
        const std::array<std::uint32_t, 11> reply {
            mach_reply_bits,
            reply_size,
            local_port,
            0,
            0,
            message_id + mig_reply_id_delta,
            mach_ndr_native,
            mach_ndr_little_endian,
            iokit_abi::success,
            8U | (8U << 8U) |
                (static_cast<std::uint32_t>(registry_entry_path.wire_size)
                    << 16U) |
                (1U << 28U),
            path_size,
        };
        if (write_reply(memory, message_address, reply) != 0 ||
            !memory.copy_in(message_address + registry_entry_path.reply_offset,
                std::span<const std::byte> {
                    reinterpret_cast<const std::byte*>(path.data()),
                    path.size() })) {
            return mach_rcv_invalid_data;
        }
        output.write("[iokit] path pid=" + std::to_string(process.pid) +
                     " service-object=" + std::to_string(remote_object) +
                     " path=" + path.substr(0, path.size() - 1U) + "\n");
        return 0;
    }

    if (message_id ==
            device_mig::id(
                device_mig::Routine::io_registry_entry_get_parent_iterator) ||
        message_id ==
            device_mig::id(
                device_mig::Routine::io_registry_entry_get_child_iterator)) {
        if (receive_size < 40U)
            return mach_rcv_invalid_data;
        std::uint32_t iterator_object = 0;
        std::uint32_t iterator_name = 0;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            iterator_object = shared_state.allocate_mach_object();
            static_cast<void>(
                shared_state.mach_port_objects.create(iterator_object));
            auto [iterator, inserted] =
                shared_state.iokit_iterators.try_emplace(iterator_object);
            static_cast<void>(inserted);
            if (message_id == device_mig::id(device_mig::Routine::
                                      io_registry_entry_get_parent_iterator)) {
                if (const auto service =
                        shared_state.iokit_services.find(remote_object);
                    service != shared_state.iokit_services.end() &&
                    service->second.parent_object != 0) {
                    iterator->second.pending.push_back(service->second.parent_object);
                }
            } else {
                for (const auto& [object, service] :
                    shared_state.iokit_services) {
                    if (service.parent_object == remote_object)
                        iterator->second.pending.push_back(object);
                }
            }
            iterator_name =
                copyout_send_locked(shared_state, process.pid, iterator_object);
        }
        return write_port_reply(
            memory, message_address, local_port, message_id, iterator_name);
    }

    if (message_id ==
        device_mig::id(device_mig::Routine::io_registry_entry_get_properties)) {
        constexpr std::uint32_t property_reply_size = 52U;
        if (receive_size < property_reply_size)
            return mach_rcv_invalid_data;

        std::optional<kernel_iokit::SerializedRegistryProperties> serialized;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            const auto options = resolve_task_name_locked(
                shared_state, process.pid, process.io_registry_options_port);
            serialized = kernel_iokit::serialize_registry_properties_locked(
                shared_state, remote_object, options);
        }
        if (!serialized)
            return mach_rcv_invalid_data;

        const auto serialized_size =
            static_cast<std::uint32_t>(serialized->bytes.size());
        const auto mapped_size =
            (serialized_size + AddressSpace::page_size - 1U) &
            ~(AddressSpace::page_size - 1U);
        const auto region = mach_support::find_free_guest_region(
            memory, mach_support::ool_results_base, mapped_size);
        if (!region ||
            !memory.map(*region, mapped_size,
                MemoryPermission::Read | MemoryPermission::Write) ||
            !memory.copy_in(*region, serialized->bytes)) {
            if (region)
                static_cast<void>(memory.unmap(*region, mapped_size));
            return mach_rcv_invalid_data;
        }
        const std::array<std::uint32_t,
            property_reply_size / sizeof(std::uint32_t)>
            reply { darwin::mig_wire::message_bits(
                        darwin::mig_wire::disposition_move_send_once, 0, true),
                property_reply_size, local_port, 0, 0,
                message_id + mig_reply_id_delta, 1, *region, serialized_size,
                darwin::mig_wire::ool_descriptor_metadata(
                    false, darwin::mig_wire::ool_copy_physical),
                mach_ndr_native, mach_ndr_little_endian, serialized_size };
        const auto result = write_reply(memory, message_address, reply);
        if (result != 0)
            static_cast<void>(memory.unmap(*region, mapped_size));
        output.write("[iokit] properties pid=" + std::to_string(process.pid) +
                     " service-object=" + std::to_string(remote_object) +
                     " count=" + std::to_string(serialized->count) + "\n");
        return result;
    }

    if (message_id == static_cast<std::uint32_t>(
                          iokit_abi::Message::RegistryEntryGetProperty) ||
        message_id == device_mig::id(device_mig::Routine::
                              io_registry_entry_get_property_recursively)) {
        constexpr std::uint32_t simple_reply_size = 36U;
        constexpr std::uint32_t property_reply_size =
            registry_property_value.reply_count_offset +
            darwin::mig_wire::word_size;
        if (receive_size < simple_reply_size)
            return mach_rcv_invalid_data;

        std::optional<std::vector<std::byte>> name_bytes;
        std::uint32_t service_search_options = 0;
        if (message_id == static_cast<std::uint32_t>(
                              iokit_abi::Message::RegistryEntryGetProperty)) {
            const auto name_count =
                memory
                    .read32(message_address +
                            registry_property_name.request_count_offset)
                    .value_or(0);
            if (name_count != 0 &&
                name_count <= registry_property_name.wire_size &&
                registry_property_name.request_offset + name_count <=
                    send_size) {
                name_bytes = memory.read_bytes(
                    message_address + registry_property_name.request_offset,
                    name_count);
            }
        } else {
            std::array<std::uint32_t, recursive_registry_property.size()>
                element_counts { };
            element_counts[1] =
                memory
                    .read32(message_address +
                            recursive_registry_property[1].request_count_offset)
                    .value_or(0);
            const auto plane_layout =
                xnu::mig::compute_wire_layout(recursive_registry_property,
                    xnu::mig::WireLayoutSide::Request, element_counts);
            if (!plane_layout)
                return mach_rcv_invalid_data;
            element_counts[2] =
                memory.read32(message_address + (*plane_layout)[2].count_offset)
                    .value_or(0);
            const auto layout =
                xnu::mig::compute_wire_layout(recursive_registry_property,
                    xnu::mig::WireLayoutSide::Request, element_counts);
            if (!layout || element_counts[1] == 0 ||
                element_counts[1] > recursive_registry_property[1].wire_size ||
                element_counts[2] == 0 ||
                element_counts[2] > recursive_registry_property[2].wire_size ||
                (*layout)[3].offset + recursive_registry_property[3].wire_size >
                    send_size) {
                return mach_rcv_invalid_data;
            }
            const auto plane = memory.read_c_string(
                message_address + (*layout)[1].offset, element_counts[1]);
            const auto options =
                memory.read32(message_address + (*layout)[3].offset);
            if (!plane || !options)
                return mach_rcv_invalid_data;
            if (*plane == "IOService")
                service_search_options = *options;
            name_bytes = memory.read_bytes(
                message_address + (*layout)[2].offset, element_counts[2]);
        }
        if (!name_bytes)
            return mach_rcv_invalid_data;

        std::string property_name;
        property_name.reserve(name_bytes->size());
        for (const auto byte : *name_bytes)
            property_name.push_back(
                static_cast<char>(std::to_integer<unsigned char>(byte)));
        if (!property_name.empty() && property_name.back() == '\0')
            property_name.pop_back();

        std::optional<KernelSharedState::IOKitRegistryProperty> property;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            if (requests_property_keys(
                    shared_state.darwin_version, property_name)) {
                const auto options = resolve_task_name_locked(shared_state,
                    process.pid, process.io_registry_options_port);
                property = read_registry_properties_locked(shared_state,
                    remote_object, options, registry_property_keys);
            } else if (shared_state.iokit_registry_root_object ==
                       remote_object) {
                const auto properties = registry_root_properties(shared_state);
                const auto value = properties.find(property_name);
                if (value != properties.end())
                    property = value->second;
            }
            if (!property &&
                resolve_task_name_locked(shared_state, process.pid,
                    process.io_registry_options_port) == remote_object) {
                const auto properties =
                    registry_options_properties(shared_state);
                const auto value = properties.find(property_name);
                if (value != properties.end())
                    property = value->second;
            }
            if (!property)
                property = service_property_locked(shared_state, remote_object,
                    property_name, service_search_options);
        }
        if (!property) {
            const std::array<std::uint32_t,
                simple_reply_size / sizeof(std::uint32_t)>
                reply { darwin::mig_wire::message_bits(
                            darwin::mig_wire::disposition_move_send_once),
                    simple_reply_size, local_port, 0, 0,
                    message_id + mig_reply_id_delta, mach_ndr_native,
                    mach_ndr_little_endian, iokit_abi::not_found };
            output.write("[iokit] property pid=" + std::to_string(process.pid) +
                         " service-object=" + std::to_string(remote_object) +
                         " name=" + property_name + " result=not-found\n");
            return write_reply(memory, message_address, reply);
        }

        if (receive_size < property_reply_size)
            return mach_rcv_invalid_data;
        const auto serialized = serialize_property(*property);
        const auto serialized_size =
            static_cast<std::uint32_t>(serialized.size());
        const auto mapped_size =
            (serialized_size + AddressSpace::page_size - 1U) &
            ~(AddressSpace::page_size - 1U);
        const auto region = mach_support::find_free_guest_region(
            memory, mach_support::ool_results_base, mapped_size);
        if (!region ||
            !memory.map(*region, mapped_size,
                MemoryPermission::Read | MemoryPermission::Write) ||
            !memory.copy_in(*region, serialized)) {
            if (region)
                static_cast<void>(memory.unmap(*region, mapped_size));
            return mach_rcv_invalid_data;
        }

        const std::array<std::uint32_t,
            property_reply_size / sizeof(std::uint32_t)>
            reply { darwin::mig_wire::message_bits(
                        darwin::mig_wire::disposition_move_send_once, 0, true),
                property_reply_size, local_port, 0, 0,
                message_id + mig_reply_id_delta, 1, *region, serialized_size,
                darwin::mig_wire::ool_descriptor_metadata(
                    false, darwin::mig_wire::ool_copy_physical),
                mach_ndr_native, mach_ndr_little_endian, serialized_size };
        const auto result = write_reply(memory, message_address, reply);
        if (result != 0)
            static_cast<void>(memory.unmap(*region, mapped_size));
        output.write("[iokit] property pid=" + std::to_string(process.pid) +
                     " service-object=" + std::to_string(remote_object) +
                     " name=" + property_name +
                     " bytes=" + std::to_string(property->value.size()) +
                     " result=success\n");
        return result;
    }

    if (message_id == static_cast<std::uint32_t>(
                          iokit_abi::Message::RegistryEntrySetProperties) ||
        message_id ==
            device_mig::id(device_mig::Routine::io_connect_set_properties)) {
        if (receive_size < 40U)
            return mach_rcv_invalid_data;
        const auto descriptor_count =
            memory
                .read32(message_address +
                        darwin::mig_wire::complex_descriptor_count_offset)
                .value_or(0);
        const auto data_address =
            memory.read32(message_address + set_properties_data.request_offset)
                .value_or(0);
        const auto data_size =
            memory
                .read32(message_address + set_properties_data.request_offset +
                        darwin::mig_wire::word_size)
                .value_or(0);
        const auto data = descriptor_count == 1 && data_size <= 64U * 1024U
                              ? memory.read_bytes(data_address, data_size)
                              : std::nullopt;
        auto result = iokit_abi::bad_argument;
        if (data) {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            using namespace kernel_iokit::seatbelt;
            const auto connection =
                shared_state.iokit_connections.find(remote_object);
            const auto entry_write =
                message_id ==
                static_cast<std::uint32_t>(
                    iokit_abi::Message::RegistryEntrySetProperties);
            if (!can_write_locked(shared_state, process.pid) ||
                (!entry_write &&
                    connection != shared_state.iokit_connections.end() &&
                    !can_use_locked(
                        shared_state, process.pid, remote_object))) {
                result = iokit_abi::not_permitted;
            } else if (entry_write) {
                result = iokit_abi::success;
                const auto service =
                    shared_state.iokit_services.find(remote_object);
                if (service != shared_state.iokit_services.end() &&
                    service->second.properties.contains("backlight-control")) {
                    result = kernel_iokit::BacklightControl::set_properties(
                        shared_state, service->second, *data);
                } else if (service != shared_state.iokit_services.end() &&
                           service->second.user_client_kind ==
                               KernelSharedState::IOKitUserClientKind::AmbientLightHid) {
                    result = kernel_iokit::environment::set_hid_properties_locked(
                        shared_state, service->second, *data);
                } else if (service != shared_state.iokit_services.end() &&
                           service->second.user_client_kind ==
                               KernelSharedState::IOKitUserClientKind::HidEventService) {
                    result = remote_object == shared_state.ambient_light_hid_service
                        ? kernel_iokit::environment::set_hid_properties_locked(
                              shared_state, service->second, *data)
                        : iokit_abi::unsupported;
                } else {
                    shared_state.nvram_serialized = *data;
                }
            } else if (connection != shared_state.iokit_connections.end()) {
                const auto service = shared_state.iokit_services.find(
                    connection->second.service_port);
                if (service != shared_state.iokit_services.end() &&
                    service->second.class_name == io_network_stack_class)
                    result = iokit_abi::success;
            }
        }
        const std::array<std::uint32_t, 10> reply {
            18,
            40,
            local_port,
            0,
            0,
            message_id + 100,
            0x00000000U,
            0x00000001U,
            0,
            result,
        };
        return write_reply(memory, message_address, reply);
    }

    if (message_id ==
        static_cast<std::uint32_t>(iokit_abi::Message::ServiceGetBusyState)) {
        // IOKitGetBusyState queries the master service plane as well as
        // individual IOService objects. The modeled tree has no asynchronous
        // service-start work, so its XNU getBusyState value is consistently
        // quiet.
        constexpr std::uint32_t reply_size = 40U;
        if (receive_size < reply_size)
            return mach_rcv_invalid_data;
        const std::array<std::uint32_t, reply_size / sizeof(std::uint32_t)>
            reply {
                mach_reply_bits,
                reply_size,
                local_port,
                0,
                0,
                message_id + mig_reply_id_delta,
                mach_ndr_native,
                mach_ndr_little_endian,
                iokit_abi::success,
                iokit_abi::service_busy_state_quiet,
            };
        output.write("[iokit] busy-state pid=" + std::to_string(process.pid) +
                     " service-object=" + std::to_string(remote_object) +
                     " state=quiet\n");
        return write_reply(memory, message_address, reply);
    }

    if (message_id ==
        device_mig::id(device_mig::Routine::io_service_get_state)) {
        // IOService::getState() reports the stable state bits from the
        // registry entry. All services exposed by the modeled registry have
        // completed registration, matching, publication, and first-match
        // notification before they can be returned to a client.
        constexpr std::uint64_t active_state =
            iokit_abi::published_service_state;
        const bool busy_accounting =
            (shared_state.darwin_version >= DarwinGeneration::IphoneOs3);
        const std::uint32_t reply_size = busy_accounting ? 56U : 44U;
        if (receive_size < reply_size)
            return mach_rcv_invalid_data;

        bool valid_service = false;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            valid_service = shared_state.iokit_services.contains(remote_object);
        }
        const auto result = valid_service ? iokit_abi::success
                                          : iokit_abi::bad_argument;
        const std::array<std::uint32_t, 11>
            reply {
                mach_reply_bits,
                reply_size,
                local_port,
                0U,
                0U,
                message_id + mig_reply_id_delta,
                mach_ndr_native,
                mach_ndr_little_endian,
                result,
                valid_service ? static_cast<std::uint32_t>(active_state) : 0U,
                valid_service ? static_cast<std::uint32_t>(active_state >> 32U)
                              : 0U,
            };
        output.write("[iokit] service-state pid=" +
                     std::to_string(process.pid) + " service-object=" +
                     std::to_string(remote_object) + " state=" +
                     std::to_string(valid_service ? active_state : 0U) +
                     " result=" + std::to_string(result) + "\n");
        const auto write_result = write_reply(memory, message_address, reply);
        if (write_result != 0 || !busy_accounting)
            return write_result;
        // Services are published synchronously: no outstanding busy work or
        // accumulated busy time. ARM32 MIG packs these fields at 4-byte
        // alignment, including the trailing uint64_t.
        const std::array<std::uint32_t, 3> accounting {
            iokit_abi::service_busy_state_quiet, 0U, 0U
        };
        return write_reply(memory, message_address + 44U, accounting);
    }

    if (message_id == device_mig::id(
                          device_mig::Routine::io_service_wait_quiet)) {
        // All modeled services are synchronously published. IOServiceWaitQuiet
        // therefore completes immediately, which is also the contract needed
        // by MultitouchSupport before it opens the HID user client.
        if (receive_size < 36U)
            return mach_rcv_invalid_data;
        const std::array<std::uint32_t, 9> reply {
            mach_reply_bits,
            36U,
            local_port,
            0U,
            0U,
            message_id + mig_reply_id_delta,
            mach_ndr_native,
            mach_ndr_little_endian,
            iokit_abi::success,
        };
        output.write("[iokit] wait-quiet pid=" + std::to_string(process.pid) +
                     " service-object=" + std::to_string(remote_object) +
                     " result=success\n");
        return write_reply(memory, message_address, reply);
    }

    if (message_id ==
        static_cast<std::uint32_t>(iokit_abi::Message::ServiceOpen)) {
        if (receive_size < 40U)
            return mach_rcv_invalid_data;
        // The task port is one complex descriptor and connect_type follows
        // its NDR record, exactly as emitted by the target firmware stub.
        const auto descriptor_count =
            memory
                .read32(message_address +
                        darwin::mig_wire::complex_descriptor_count_offset)
                .value_or(0);
        if (descriptor_count != 1)
            return mach_rcv_invalid_data;
        const auto owning_task_name =
            memory
                .read32(
                    message_address + service_open_owning_task.request_offset)
                .value_or(0);
        if (owning_task_name == xnu::ipc::null_name) {
            return mach_rcv_invalid_data;
        }
        const auto connect_type =
            memory
                .read32(
                    message_address + service_open_connect_type.request_offset)
                .value_or(0);
        std::uint32_t connection_object = 0;
        std::uint32_t connection_name = 0;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            const auto owning_task = resolve_task_name_locked(
                shared_state, process.pid, owning_task_name);
            const auto owning_pid =
                shared_state.task_port_pids.find(owning_task);
            if (owning_pid == shared_state.task_port_pids.end() ||
                owning_pid->second != process.pid) {
                return mach_rcv_invalid_data;
            }
            const auto service =
                shared_state.iokit_services.find(remote_object);
            if (service == shared_state.iokit_services.end()) {
                return write_port_reply(
                    memory, message_address, local_port, message_id, 0);
            }
            if (!kernel_iokit::seatbelt::can_open_locked(shared_state,
                    process.pid, service->second.user_client_kind)) {
                return write_status_reply(memory, message_address, local_port,
                    message_id, iokit_abi::not_permitted);
            }
            connection_object = shared_state.allocate_mach_object();
            static_cast<void>(
                shared_state.mach_port_objects.create(connection_object));
            shared_state.mach_queues.try_emplace(connection_object);
            shared_state.iokit_connections.emplace(connection_object,
                KernelSharedState::IOKitConnection {
                    remote_object, process.pid, connect_type });
            kernel_iokit::display::open_connection_locked(
                shared_state, connection_object, connect_type);
            connection_name = copyout_send_locked(
                shared_state, process.pid, connection_object);
        }
        output.write("[iokit] open pid=" + std::to_string(process.pid) +
                     " service-object=" + std::to_string(remote_object) +
                     " connection-name=" + std::to_string(connection_name) +
                     " connection-object=" + std::to_string(connection_object) +
                     " type=" + std::to_string(connect_type) + "\n");
        return write_port_reply(
            memory, message_address, local_port, message_id, connection_name);
    }

    if (message_id ==
        static_cast<std::uint32_t>(iokit_abi::Message::ServiceOpenExtended)) {
        using namespace iokit_abi::service_open_extended;
        if (receive_size < reply_size)
            return mach_rcv_invalid_data;
        const auto descriptor_count =
            memory
                .read32(message_address +
                        darwin::mig_wire::complex_descriptor_count_offset)
                .value_or(0);
        if (descriptor_count != request_descriptor_count) {
            return mach_rcv_invalid_data;
        }
        const auto requested_connect_type =
            send_size >= connect_type_offset + connect_type_size
                ? memory.read32(message_address + connect_type_offset)
                      .value_or(0)
                : 0U;
        std::uint32_t connection_object = 0;
        std::uint32_t connection_name = 0;
        auto result = iokit_abi::unsupported;
        KernelSharedState::IOKitUserClientKind profile {
            KernelSharedState::IOKitUserClientKind::None
        };
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            const auto service =
                shared_state.iokit_services.find(remote_object);
            if (service != shared_state.iokit_services.end()) {
                profile = service->second.user_client_kind;
                if (profile != KernelSharedState::IOKitUserClientKind::None)
                    result = kernel_iokit::seatbelt::can_open_locked(
                                 shared_state, process.pid, profile)
                                 ? iokit_abi::success
                                 : iokit_abi::not_permitted;
            }
            if (result == iokit_abi::success) {
                connection_object = shared_state.allocate_mach_object();
                static_cast<void>(
                    shared_state.mach_port_objects.create(connection_object));
                shared_state.mach_queues.try_emplace(connection_object);
                shared_state.iokit_connections.emplace(connection_object,
                    KernelSharedState::IOKitConnection { remote_object,
                        process.pid,
                        connection_type_for_kind(
                            profile, requested_connect_type) });
                kernel_iokit::display::open_connection_locked(
                    shared_state, connection_object, requested_connect_type);
                connection_name = copyout_send_locked(
                    shared_state, process.pid, connection_object);
            }
        }
        const std::array<std::uint32_t, reply_word_count> reply {
            0x80000012U,
            reply_size,
            local_port,
            0,
            0,
            message_id + 100,
            1,
            connection_name,
            0,
            0x00110000U,
            0x00000000U,
            0x00000001U,
            result,
        };
        output.write(
            "[iokit] open-extended pid=" + std::to_string(process.pid) +
            " service-object=" + std::to_string(remote_object) +
            " connection-name=" + std::to_string(connection_name) +
            " connection-object=" + std::to_string(connection_object) +
            " profile=" + std::string { user_client_kind_name(profile) } +
            " type=" + std::to_string(requested_connect_type) + " result=" +
            (result == iokit_abi::success            ? "success"
                : result == iokit_abi::not_permitted ? "not-permitted"
                                                     : "unsupported") +
            "\n");
        return write_reply(memory, message_address, reply);
    }

    if (async_method || message_id ==
            static_cast<std::uint32_t>(iokit_abi::Message::ConnectMethod)) {
        std::uint32_t decode_error = 0;
        auto request = ConnectMethodCodec::read(memory, message_address,
            send_size, shared_state.darwin_version, decode_error,
            !async_method && native_call && native_call->connection == remote_port
                ? native_call : nullptr,
            async_method);
        if (!request) {
            if (decode_error != darwin::mig::bad_arguments)
                return decode_error;
            return ConnectMethodCodec::write_error(memory, message_address,
                local_port, message_id, receive_size, decode_error);
        }
        using Kind = KernelSharedState::IOKitUserClientKind;
        std::optional<Kind> kind;
        std::uint32_t wake_port = 0;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            kind = connection_user_client_kind_locked(shared_state, remote_object);
            if (!kind)
                return ConnectMethodCodec::write_error(memory, message_address,
                    local_port, message_id, receive_size,
                    iokit_abi::bad_argument);
            if (async_method) {
                // A MAKE_SEND descriptor requires the caller's receive
                // right. As in is_io_connect_async_method, reference[0] is
                // reserved for the resolved wake port, never a guest pointer.
                const auto entry = shared_state.mach_namespaces.lookup(
                    process.pid, request->wake_port_name);
                constexpr auto receive =
                    xnu::ipc::type_mask(xnu::ipc::Right::Receive);
                if (!entry || (entry->type & receive) == 0U ||
                    !shared_state.mach_port_objects.contains(entry->object))
                    return ConnectMethodCodec::write_error(memory,
                        message_address, local_port, message_id, receive_size,
                        iokit_abi::bad_argument);
                wake_port = entry->object;
                request->references[0] = wake_port;
            }
        }
        // These virtual clients expose inline structure handlers. Match the
        // IOUserClient legacy bridge: descriptors require a descriptor-aware
        // handler, and must never be silently converted into empty input.
        // Address presence (not length) selects a descriptor in XNU.
        if (request->out_of_line_input.address != 0 ||
            request->out_of_line_output.address != 0) {
            return ConnectMethodCodec::write_error(memory, message_address,
                local_port, message_id, receive_size, iokit_abi::ipc_error);
        }
        const std::span<const std::uint64_t> scalars {
            request->scalar_input.data(), request->scalar_input_count };
        ConnectMethodResult result;
        const auto accept = [&result](auto reply) {
            if (!reply)
                return; // Unhandled methods retain the unsupported reply.
            result.return_code = reply->return_code;
            if constexpr (requires { reply->scalar_output; })
                result.scalar_output = std::move(reply->scalar_output);
            if constexpr (requires { reply->inband_output; })
                result.inband_output = std::move(reply->inband_output);
        };
        const auto dispatch = [&](auto method, auto&... args) {
            accept(method(args..., remote_object, request->selector, scalars,
                request->inband_input, request->scalar_output_capacity,
                request->inband_output_capacity));
        };
        if (async_method && *kind != Kind::CameraAccelerator)
            return ConnectMethodCodec::write_error(memory, message_address,
                local_port, message_id, receive_size, iokit_abi::unsupported);
        switch (*kind) {
        case Kind::None:
        case Kind::CoreSurface:
        case Kind::AmbientLightHid:
        case Kind::PowerRoot:
        case Kind::Baseband:
        case Kind::NetworkStack:
        case Kind::AesAccelerator:
            // These client kinds have no method handler on the 32-bit path.
            break;
        case Kind::Display:
            dispatch(kernel_iokit::display::dispatch_connect_method,
                shared_state, process);
            break;
        case Kind::Generic:
        case Kind::IpAppender:
        case Kind::SerialMultiplexer:
            dispatch(kernel_iokit::baseband::dispatch_connect_method,
                shared_state, process);
            break;
        case Kind::Audio:
            dispatch(kernel_iokit::audio::dispatch_connect_method,
                shared_state, process);
            break;
        case Kind::CameraSensor:
        case Kind::CameraAccelerator:
            if (async_method) {
                const auto references = std::span { request->references }.first(
                    request->reference_count);
                accept(kernel_iokit::camera::dispatch_async_method(shared_state,
                    process, memory, surfaces, remote_object, request->selector,
                    wake_port, references, scalars, request->inband_input,
                    request->scalar_output_capacity,
                    request->inband_output_capacity, &output));
                break;
            }
            accept(kernel_iokit::camera::dispatch_connect_method(shared_state,
                process, memory, surfaces, remote_object, request->selector,
                scalars, request->inband_input, request->scalar_output_capacity,
                &output, request->inband_output_capacity));
            break;
        case Kind::JpegAccelerator:
            dispatch(kernel_iokit::jpeg::dispatch_connect_method,
                shared_state, process, memory, surfaces);
            break;
        case Kind::Mbx:
            dispatch(kernel_iokit::mbx::dispatch_connect_method,
                memory, shared_state, process);
            break;
        case Kind::GraphicsAccelerator:
            dispatch(kernel_iokit::graphics::dispatch_connect_method,
                memory, shared_state, process);
            break;
        case Kind::MobileFileIntegrity:
            dispatch(kernel_iokit::mobile_file_integrity::dispatch_connect_method,
                shared_state, process);
            break;
        case Kind::AppleKeyStore:
            dispatch(kernel_iokit::keybag::dispatch_connect_method,
                shared_state, process);
            break;
        case Kind::AppleEffaceableStorage:
            dispatch(kernel_iokit::keybag::dispatch_effaceable_storage_connect_method,
                shared_state, process);
            break;
        case Kind::MultitouchHid:
        case Kind::HidEventService:
            dispatch(kernel_iokit::hid::dispatch_connect_method,
                shared_state, process);
            break;
        }
        std::uint64_t method_call_count = 0;
        bool vsync_enabled = false;
        if (*kind == Kind::Display &&
            iokit_abi::is_mobile_framebuffer_vsync_selector(request->selector)) {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            if (const auto registration =
                    shared_state.iokit_display_vsync.find(remote_object);
                registration != shared_state.iokit_display_vsync.end()) {
                method_call_count = registration->second.method_call_count;
                vsync_enabled = registration->second.enabled;
            }
        }
        const auto log_method =
            method_call_count == 0 || trace_repeated_call(method_call_count);
        if (log_method) {
            output.write(
                "[iokit] method pid=" + std::to_string(process.pid) +
                " connection-name=" + std::to_string(remote_port) +
                " connection-object=" + std::to_string(remote_object) +
                " selector=" + std::to_string(request->selector) +
                " scalar-in=" + std::to_string(request->scalar_input_count) +
                (request->scalar_input_count >= 1U
                        ? " scalar0=" + std::to_string(request->scalar_input[0])
                        : "") +
                (request->scalar_input_count >= 2U
                        ? " scalar1=" + std::to_string(request->scalar_input[1])
                        : "") +
                " inband-in=" + std::to_string(request->inband_input.size()) +
                " scalar-cap=" +
                std::to_string(request->scalar_output_capacity) +
                " inband-cap=" +
                std::to_string(request->inband_output_capacity) +
                " scalar-out=" + std::to_string(result.scalar_output.size()) +
                " result=" + std::to_string(result.return_code) +
                (method_call_count == 0
                        ? std::string { }
                        : " call=" + std::to_string(method_call_count) +
                              " enabled=" + std::to_string(vsync_enabled)) +
                (method_call_count == 0 ? std::string { }
                                        : format_call_site(memory, call_site)) +
                "\n");
        }
        return ConnectMethodCodec::write_reply(memory, message_address,
            local_port, message_id, receive_size, result,
            request->profile, request->out_of_line_output.size);
    }

    if (message_id ==
        static_cast<std::uint32_t>(iokit_abi::Message::ServiceClose)) {
        if (receive_size < 24)
            return mach_rcv_invalid_data;
        using Kind = KernelSharedState::IOKitUserClientKind;
        std::optional<Kind> kind;
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            kind = connection_user_client_kind_locked(shared_state, remote_object);
        }
        switch (kind.value_or(Kind::None)) {
        case Kind::Audio:
            kernel_iokit::audio::close_connection(memory, shared_state, remote_object);
            break;
        case Kind::GraphicsAccelerator:
            kernel_iokit::graphics::close_connection(memory, shared_state, remote_object);
            break;
        case Kind::Mbx:
            kernel_iokit::mbx::close_connection(memory, shared_state, remote_object);
            break;
        case Kind::MultitouchHid:
        case Kind::HidEventService:
            kernel_iokit::hid::close_connection(memory, shared_state, remote_object);
            break;
        default:
            break;
        }
        {
            std::lock_guard mach_lock { shared_state.mach_mutex };
            if (kind == Kind::CameraSensor || kind == Kind::CameraAccelerator)
                kernel_iokit::camera::close_connection_locked(
                    shared_state, remote_object);
            // ServiceClose is an ipc_port teardown, not just an IOKit map
            // erase. Convert foreign Send rights to dead names and discard
            // queued transfers through the common lifecycle path; the old
            // direct erase left stale connection/notification state and could
            // resurrect a queue when a delayed reply was copied out.
            static_cast<void>(
                shared_state.mach_namespaces.mark_object_dead(remote_object));
            mach_support::remove_port_object_locked(
                shared_state, remote_object);
            static_cast<void>(shared_state.mach_namespaces.deallocate(
                process.pid, remote_port));
        }
        const std::array<std::uint32_t, 9> reply {
            18,
            36,
            local_port,
            0,
            0,
            message_id + 100,
            0x00000000U,
            0x00000001U,
            iokit_abi::success,
        };
        return write_reply(memory, message_address, reply);
    }

    if (output.enabled("[iokit]")) {
        output.write("[iokit] unhandled pid=" + std::to_string(process.pid) +
                     " id=" + std::to_string(message_id) +
                     " remote-object=" + std::to_string(remote_object) + "\n");
    }
    return std::nullopt;
}

} // namespace ilemu
