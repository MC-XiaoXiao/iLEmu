// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Publish profile-driven environmental sensor registry services.

#include "environment.hpp"

#include "hid/arm64.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_iokit_hid.hpp"
#include "kernel/kernel_shared_state.hpp"

#ifdef ILEMU_HAS_LIBPLIST
#include <plist/plist.h>
#endif

#include <memory>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ilemu::kernel_iokit::environment {
namespace {

    constexpr std::string_view io_service_class { "IOService" };
    constexpr std::string_view hid_event_service_class { "IOHIDEventService" };
#ifdef ILEMU_HAS_LIBPLIST
    using Plist = std::unique_ptr<void, decltype(&plist_free)>;
    Plist parse(std::span<const std::byte> data)
    {
        if (data.empty())
            return { nullptr, plist_free };
        const auto text =
            std::string_view { reinterpret_cast<const char*>(data.data()),
                data.size() };
        const auto xml = std::string { "<plist version=\"1.0\">" } +
                         std::string { text.substr(0, text.find('\0')) } +
                         "</plist>";
        plist_t parsed = nullptr;
        plist_from_xml(
            xml.data(), static_cast<std::uint32_t>(xml.size()), &parsed);
        return { parsed, plist_free };
    }

    bool is_true(plist_t item)
    {
        if (!item || plist_get_node_type(item) != PLIST_BOOLEAN)
            return false;
        std::uint8_t value = 0;
        plist_get_bool_val(item, &value);
        return value != 0;
    }

    bool matches_ambient_light_usage(plist_t properties)
    {
        const auto page_item =
            plist_dict_get_item(properties, "PrimaryUsagePage");
        const auto usage_item = plist_dict_get_item(properties, "PrimaryUsage");
        if (!page_item || plist_get_node_type(page_item) != PLIST_UINT ||
            !usage_item || plist_get_node_type(usage_item) != PLIST_UINT)
            return false;
        std::uint64_t page = 0, usage = 0;
        plist_get_uint_val(page_item, &page);
        plist_get_uint_val(usage_item, &usage);
        return page == 0xff00U && usage == 4U;
    }
#endif

    bool contains(std::span<const std::byte> bytes, std::string_view value)
    {
        return std::search(bytes.begin(), bytes.end(), value.begin(),
                   value.end(), [](std::byte byte, char character) {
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

} // namespace

bool matches_service(
    std::span<const std::byte> matching, const KernelSharedState& state)
{
    return !state.ambient_light_sensor.service_class.empty() &&
           contains(matching, state.ambient_light_sensor.service_class);
}

std::uint32_t ensure_service_locked(KernelSharedState& state)
{
    const auto service_class = state.ambient_light_sensor.service_class;
    const auto existing = std::find_if(state.iokit_services.begin(),
        state.iokit_services.end(), [service_class](const auto& entry) {
            return entry.second.class_name == service_class;
        });
    if (existing != state.iokit_services.end())
        return existing->first;

    const auto object = state.allocate_mach_object();
    static_cast<void>(state.mach_port_objects.create(object));
    state.mach_queues.try_emplace(object);

    std::map<std::string, KernelSharedState::IOKitRegistryProperty> properties;
    properties.emplace("Product", string_property("ambient"));
    properties.emplace("ALSCh0Gain",
        number_property(state.ambient_light_sensor.channel0_gain));
    properties.emplace("ALSCh1Gain",
        number_property(state.ambient_light_sensor.channel1_gain));
    properties.emplace("ALSIntegrationCycles",
        number_property(state.ambient_light_sensor.integration_cycles));
    properties.emplace("PrimaryUsagePage", number_property(0x01U));
    properties.emplace("PrimaryUsage", number_property(0x04U));

    std::string registry_path { "IOService:/" };
    registry_path += service_class;
    state.iokit_services.emplace(object,
        KernelSharedState::IOKitService { std::string { service_class },
            { std::string { io_service_class } }, std::move(properties),
            std::move(registry_path), state.iokit_registry_root_object });
    return object;
}

bool matches_hid_service(std::span<const std::byte> matching)
{
#ifdef ILEMU_HAS_LIBPLIST
    const auto root = parse(matching);
    if (!root || plist_get_node_type(root.get()) != PLIST_DICT)
        return false;
    const auto properties = plist_dict_get_item(root.get(), "IOPropertyMatch");
    return properties && plist_get_node_type(properties) == PLIST_DICT &&
           matches_ambient_light_usage(properties);
#else
    return false;
#endif
}

bool supports_builtin_hid_service(const KernelSharedState& state)
{
    return state.device_board_config == "N51AP";
}

BuiltinHidMatch match_builtin_hid_service(
    [[maybe_unused]] std::span<const std::byte> matching)
{
#ifdef ILEMU_HAS_LIBPLIST
    const auto root = parse(matching);
    if (!root || plist_get_node_type(root.get()) != PLIST_DICT)
        return BuiltinHidMatch::None;
    const auto properties = plist_dict_get_item(root.get(), "IOPropertyMatch");
    const auto provider_item =
        plist_dict_get_item(root.get(), "IOProviderClass");
    const auto name_item = plist_dict_get_item(root.get(), "IONameMatch");
    const auto size = plist_dict_get_size(root.get());
    if (size == 1U) {
        // IOServiceMatching and IOServiceNameMatching produce single-key
        // dictionaries. The named virtual entries use their service classes.
        const auto item = provider_item ? provider_item : name_item;
        if (item && plist_get_node_type(item) == PLIST_STRING) {
            const auto value = plist_get_string_ptr(item, nullptr);
            if (value && value == hid::service_class)
                return BuiltinHidMatch::Digitizer;
            if (value && value == hid::n51_button_service_class)
                return BuiltinHidMatch::Buttons;
        }
    }
    const auto hid_support =
        plist_dict_get_item(root.get(), "HIDServiceSupport");
    const auto matching_keys = (properties ? 1U : 0U) +
                               (provider_item ? 1U : 0U) +
                               (hid_support ? 1U : 0U);
    if (size != matching_keys)
        return BuiltinHidMatch::None;

    std::string_view provider;
    if (provider_item) {
        if (plist_get_node_type(provider_item) != PLIST_STRING)
            return BuiltinHidMatch::None;
        const auto name = plist_get_string_ptr(provider_item, nullptr);
        if (!name ||
            (name != io_service_class && name != hid_event_service_class))
            return BuiltinHidMatch::None;
        provider = name;
    }
    if (hid_support && !is_true(hid_support))
        return BuiltinHidMatch::None;
    if (properties && plist_get_node_type(properties) != PLIST_DICT)
        return BuiltinHidMatch::None;

    std::uint32_t matched = 0;
    if (properties) {
        for (const auto* key :
            { "HIDServiceSupport", "Built-In", "UseAABPlugin" }) {
            const auto item = plist_dict_get_item(properties, key);
            if (!item)
                continue;
            if (!is_true(item))
                return BuiltinHidMatch::None;
            ++matched;
        }
        const auto has_usage =
            plist_dict_get_item(properties, "PrimaryUsagePage") ||
            plist_dict_get_item(properties, "PrimaryUsage");
        if (has_usage) {
            return matched + 2U == plist_dict_get_size(properties) &&
                           matches_ambient_light_usage(properties)
                       ? BuiltinHidMatch::Sensor
                       : BuiltinHidMatch::None;
        }
        if (matched != plist_dict_get_size(properties))
            return BuiltinHidMatch::None;
        if (plist_dict_get_item(properties, "UseAABPlugin"))
            return BuiltinHidMatch::Sensor;
    }

    // The legacy HID path accepts HIDServiceSupport at the root, as well as
    // inside IOPropertyMatch. A class-only IOHIDEventService query is generic.
    if (provider == hid_event_service_class ||
        (provider == io_service_class &&
            (hid_support || (properties && plist_dict_get_item(properties,
                                               "HIDServiceSupport")))))
        return BuiltinHidMatch::Generic;
#endif
    return BuiltinHidMatch::None;
}

std::uint32_t ensure_hid_service_locked(KernelSharedState& state)
{
    if (state.ambient_light_hid_service != 0U)
        return state.ambient_light_hid_service;
    const auto object = state.allocate_mach_object();
    state.ambient_light_hid_service = object;
    static_cast<void>(state.mach_port_objects.create(object));
    state.mach_queues.try_emplace(object);

    using Property = KernelSharedState::IOKitRegistryProperty;
    Property plugins;
    plugins.kind = Property::Kind::Dictionary;
    plugins.dictionary_value.emplace("0516B563-B15B-11DA-96EB-0014519758EF",
        string_property("IOHIDFamily.kext/PlugIns/IOHIDLib.plugin"));
    std::map<std::string, Property> properties;
    properties.emplace("HIDServiceSupport",
        Property { Property::Kind::Boolean, { std::byte { 1 } } });
    // AutoBrightness selects its primary sensor by this CFBoolean property.
    properties.emplace("Built-In",
        Property { Property::Kind::Boolean, { std::byte { 1 } } });
    // The sensor reports calibrated lux; firmware's adaptive plugin consumes
    // that format instead of the legacy raw photodiode channels.
    properties.emplace("UseAABPlugin",
        Property { Property::Kind::Boolean, { std::byte { 1 } } });
    properties.emplace("IOProviderClass", string_property("IOService"));
    properties.emplace(
        "Product", string_property("Virtual Ambient Light Sensor"));
    properties.emplace("PrimaryUsagePage", number_property(0xff00U));
    properties.emplace("PrimaryUsage", number_property(4U));
    Property usage;
    usage.kind = Property::Kind::Dictionary;
    usage.dictionary_value.emplace("DeviceUsagePage", number_property(0xff00U));
    usage.dictionary_value.emplace("DeviceUsage", number_property(4U));
    Property usages;
    usages.kind = Property::Kind::Array;
    usages.array_value.push_back(std::move(usage));
    properties.emplace("DeviceUsagePairs", std::move(usages));
    properties.emplace("IOCFPlugInTypes", std::move(plugins));
    state.iokit_services.emplace(object,
        KernelSharedState::IOKitService {
            std::string { hid_event_service_class },
            { std::string { io_service_class } }, std::move(properties),
            "IOService:/AmbientLightSensor", state.iokit_registry_root_object,
            supports_builtin_hid_service(state)
                ? KernelSharedState::IOKitUserClientKind::AmbientLightHid
                : KernelSharedState::IOKitUserClientKind::HidEventService });
    return object;
}

std::uint32_t set_hid_properties_locked(KernelSharedState& state,
    KernelSharedState::IOKitService& service, std::span<const std::byte> data)
{
#ifdef ILEMU_HAS_LIBPLIST
    const auto properties = parse(data);
    for (const auto* key : { "IOHIDALSContinuousMode", "ReportInterval",
             "ReportMode", "IOHIDALSTestMode", "IOHIDBacklightLevel" }) {
        const auto item = plist_dict_get_item(properties.get(), key);
        if (!item)
            continue;
        std::uint64_t value = 0;
        plist_get_uint_val(item, &value);
        service.properties[key] =
            number_property(static_cast<std::uint32_t>(value));
        if (std::string_view { key } == "IOHIDALSContinuousMode")
            state.ambient_light_input.set_continuous(
                value != 0U, state.clock.now());
        else if (std::string_view { key } == "ReportInterval")
            state.ambient_light_input.set_report_interval(
                static_cast<std::uint32_t>(value), state.clock.now());
    }
    state.note_kernel_event_transition();
    return iokit_abi::success;
#else
    return iokit_abi::unsupported;
#endif
}

} // namespace ilemu::kernel_iokit::environment
