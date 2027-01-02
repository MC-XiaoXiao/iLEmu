// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64.hpp"
#include "../../hid_digitizer.hpp"
#include "../../mach/transport/kernel_reply.hpp"
#include "../arm64_memory_map.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/sensor_input.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_mach_task_identity.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace ilemu::kernel_iokit::hid {
namespace {
    using Message = KernelSharedState::MachMessage;
    using Property = KernelSharedState::IOKitRegistryProperty;
    using namespace darwin::mig_wire;
    using mach_support::read_little_word;
    using mach_support::write_little_word;

    constexpr std::uint32_t queue_size = AddressSpace64::user_page_size;
    constexpr std::uint32_t queue_header_size = 12;
    constexpr std::uint32_t set_notification_port = 2867;

    void write_wide(
        std::span<std::byte> bytes, std::size_t offset, std::uint64_t value)
    {
        write_little_word(bytes, offset, static_cast<std::uint32_t>(value));
        write_little_word(
            bytes, offset + 4, static_cast<std::uint32_t>(value >> 32U));
    }

    Property string(std::string_view value)
    {
        const auto data = std::as_bytes(std::span { value });
        return { Property::Kind::String, { data.begin(), data.end() } };
    }

    Property number(std::uint32_t value)
    {
        Property result { Property::Kind::Number, std::vector<std::byte>(4) };
        write_little_word(result.value, 0, value);
        return result;
    }

    Property dictionary(std::map<std::string, Property> values)
    {
        Property result;
        result.kind = Property::Kind::Dictionary;
        result.dictionary_value = std::move(values);
        return result;
    }

    // IOHIDEventCreateWithBytes consumes a packed IOHIDSystemQueueElement.
    // The newer wire format drops creationTime and adds a trailing word
    // to each digitizer record. Event sizes include the record header.
    struct EventLayout {
        std::size_t header_size;
        std::uint32_t digitizer_size;
    };

    constexpr EventLayout event_layout(DarwinVersion version)
    {
        // IOHIDEventCreateWithBytes enforces a minimum size per event
        // type. iOS 9 extends the digitizer payload by three words, even
        // for contacts that leave the extra fields at zero.
        if (version >= DarwinGeneration::Ios9)
            return { 28, 104 };
        return version >= DarwinGeneration::Ios8 ? EventLayout { 28, 92 }
                                                 : EventLayout { 36, 88 };
    }

    constexpr std::size_t ambient_light_size = 40;

    void queue_header(std::span<std::byte> bytes, std::uint32_t service,
        std::uint64_t timestamp, std::uint32_t count)
    {
        write_wide(bytes, 0, timestamp);
        if (bytes.size() == 36)
            write_wide(bytes, 8, timestamp);
        // senderID, options, attribute length and event count. These
        // reports have no attributes and the buffer is zero-initialized.
        write_wide(bytes, bytes.size() - 20, service);
        write_little_word(bytes, bytes.size() - 4, count);
    }

    std::vector<std::byte> keyboard_event(EventLayout layout,
        const SystemButtonInput& input,
        std::uint32_t service, std::uint64_t timestamp, bool extended)
    {
        // The HIDD client validates the extended keyboard payload. Legacy
        // clients use the same usage page, usage and down prefix.
        const auto keyboard_size = extended ? 32U : 24U;
        std::vector<std::byte> bytes(layout.header_size + keyboard_size);
        queue_header(std::span { bytes }.first(layout.header_size), service, timestamp, 1);
        auto body = std::span { bytes }.subspan(layout.header_size);
        const auto key = hid_button_input(input);
        write_little_word(body, 0, keyboard_size);
        write_little_word(body, 4, 3); // kIOHIDEventTypeKeyboard
        write_little_word(body, 8, 1);
        write_little_word(body, 16, key.usage_page | (key.usage << 16U));
        write_little_word(body, 20, key.down ? 1U : 0U);
        if (extended)
            body[28] = std::byte { 1 }; // one press
        return bytes;
    }

    std::vector<std::byte> ambient_light_event(EventLayout layout,
        std::uint32_t lux, std::uint32_t service,
        std::uint64_t timestamp)
    {
        std::vector<std::byte> bytes(layout.header_size + ambient_light_size);
        queue_header(std::span { bytes }.first(layout.header_size), service, timestamp, 1);
        auto body = std::span { bytes }.subspan(layout.header_size);
        // The native iOS 7 factory stores calibrated lux in the first
        // payload word. This sensor input has no raw photodiode channels.
        write_little_word(body, 0, ambient_light_size);
        write_little_word(body, 4, 12); // kIOHIDEventTypeAmbientLightSensor
        write_little_word(body, 8, 1); // kIOHIDEventOptionIsAbsolute
        write_little_word(body, 16, lux);
        return bytes;
    }

    std::uint32_t touch_origin_locked(
        KernelSharedState& state, const TouchInput& input)
    {
        auto& origins = state.arm64_touch_origins;
        if (input.phase == TouchPhase::Down) {
            const auto geometry = state.user_interface_geometry;
            const auto mask = hid_digitizer::origin_mask(input.x, input.y,
                static_cast<float>(geometry.width),
                static_cast<float>(geometry.height));
            if (mask != 0)
                origins.insert_or_assign(input.contact_id, mask);
            else
                origins.erase(input.contact_id);
            return mask;
        }
        const auto found = origins.find(input.contact_id);
        if (found == origins.end())
            return 0U;
        const auto mask = found->second;
        if (input.phase == TouchPhase::Up || input.phase == TouchPhase::Cancel)
            origins.erase(found);
        return mask;
    }

    std::vector<std::byte> digitizer_event(EventLayout layout,
        const TouchInput& input, DisplayGeometry geometry, std::uint32_t origin,
        std::uint32_t service, std::uint64_t timestamp)
    {
        const auto digitizer_size = layout.digitizer_size;
        const auto active =
            input.phase == TouchPhase::Down || input.phase == TouchPhase::Move;
        const auto changes = hid_digitizer::change_mask(input.phase) | origin;
        const auto x = static_cast<std::uint32_t>(
            65'536.0 * std::clamp(static_cast<double>(input.x) / geometry.width,
                           0.0, 1.0));
        const auto y = static_cast<std::uint32_t>(
            65'536.0 *
            std::clamp(
                static_cast<double>(input.y) / geometry.height, 0.0, 1.0));
        std::vector<std::byte> bytes(
            layout.header_size + 2 * digitizer_size);
        queue_header(std::span { bytes }.first(layout.header_size), service, timestamp, 2);
        const auto write_digitizer = [&](bool collection) {
            auto body = std::span { bytes }.subspan(
                layout.header_size + (collection ? 0 : digitizer_size));
            constexpr std::uint32_t integrated_display = 0x80000;
            constexpr std::uint32_t in_range = 0x10000;
            constexpr std::uint32_t in_contact = 0x20000;
            constexpr std::uint32_t collection_bit = 2;
            write_little_word(body, 0, digitizer_size);
            write_little_word(body, 4, 11); // kIOHIDEventTypeDigitizer
            write_little_word(body, 8,
                1U | integrated_display | (collection ? collection_bit : 0U) |
                    (active ? in_range | in_contact : 0U));
            body[12] = static_cast<std::byte>(collection ? 0 : 1); // depth
            write_little_word(body, 16, x);
            write_little_word(body, 20, y);
            write_little_word(body, 28, 1); // transducer index
            write_little_word(body, 32, collection ? 3 : 2); // hand, finger
            write_little_word(body, 36, 1); // contact identity
            write_little_word(body, 40, changes);
            write_little_word(body, 52, active ? 0x10000U : 0U); // pressure
            if (!collection) {
                // Values set by the stock IOHIDEventCreateDigitizerFingerEvent.
                write_little_word(body, 64, 2);
                write_little_word(body, 68, 0x10000);
                write_wide(body, 72, 0x1000000010000ULL);
                write_wide(body, 80, 0x5000000050000ULL);
            }
        };
        write_digitizer(true);
        write_digitizer(false);
        return bytes;
    }

    const Message::PortTransfer* port_argument(
        const Message& request, std::size_t offset)
    {
        const auto found = std::ranges::find(request.port_transfers,
            static_cast<std::uint32_t>(offset),
            &Message::PortTransfer::descriptor_offset);
        return found != request.port_transfers.end() &&
                       found->right == xnu::ipc::Right::Send
                   ? &*found
                   : nullptr;
    }

    bool is_ambient_light_connection(
        const KernelSharedState& state, std::uint32_t connection)
    {
        const auto owner = state.iokit_connections.find(connection);
        return state.ambient_light_hid_service != 0 &&
               owner != state.iokit_connections.end() &&
               owner->second.service_port == state.ambient_light_hid_service;
    }

    bool is_ready_ambient_light_connection(const KernelSharedState& state,
        std::uint32_t connection,
        const KernelSharedState::Arm64HidConnection& client)
    {
        return client.started && client.queue != 0 &&
               client.notification_port != 0 &&
               state.mach_port_objects.contains(client.notification_port) &&
               is_ambient_light_connection(state, connection);
    }

    void update_ambient_light_schedule_locked(KernelSharedState& state)
    {
        const bool subscribed = state.sensors &&
            std::ranges::any_of(state.arm64_hid_connections,
                [&](const auto& entry) {
                    return is_ready_ambient_light_connection(
                        state, entry.first, entry.second);
                });
        state.ambient_light_input.set_open(subscribed, state.clock.now());
    }
}

std::uint32_t ensure_arm64_service_locked(
    KernelSharedState& state, std::uint32_t parent, bool keyboard)
{
    auto& existing = keyboard ? state.native_button_hid_service
                              : state.native_touch_hid_service;
    if (existing != 0)
        return existing;
    const auto object = state.allocate_mach_object();
    if (!state.mach_port_objects.create(object))
        return 0;
    const bool n51 = state.device_board_config == "N51AP";
    const bool n51_buttons = n51 && keyboard;
    const auto button_class = n51_buttons ? n51_button_service_class
                                          : std::string_view { "AppleEmbeddedKeyboard" };
    const std::string name { keyboard ? button_class : service_class };
    // AppleM68Buttons publishes Telephony / Phone as the service usage.
    // Its individual Home and Sleep/Wake reports use the Consumer page.
    const std::uint32_t button_usage_page = n51_buttons ? 0x0b : 0x0c;
    const std::uint32_t usage_page = keyboard ? button_usage_page : 0x0d;
    constexpr std::uint32_t touchscreen_usage = 0x04;
    constexpr std::uint32_t multiple_point_digitizer_usage = 0x0c;
    // The N51 MultitouchHID plug-in publishes the digitizer collection as
    // primary and includes both it and the touchscreen in DeviceUsagePairs.
    const bool n51_digitizer = n51 && !keyboard;
    const auto digitizer_usage = n51_digitizer ? multiple_point_digitizer_usage
                                              : touchscreen_usage;
    const std::uint32_t usage = keyboard ? 1 : digitizer_usage;
    std::map<std::string, Property> properties {
        { "HIDServiceSupport",
            { Property::Kind::Boolean, { std::byte { 1 } } } },
        { "Built-In", { Property::Kind::Boolean, { std::byte { 1 } } } },
        { "Transport", string(keyboard ? "Embedded" : "SPI") },
        { "Product", string(name) },
        { "Manufacturer", string("Apple Inc.") },
        { "PrimaryUsagePage", number(usage_page) },
        { "PrimaryUsage", number(usage) },
        { "IORegistryEntryID", number(object) },
        { "IOCFPlugInTypes",
            dictionary({ { "0516B563-B15B-11DA-96EB-0014519758EF",
                string("IOHIDFamily.kext/PlugIns/IOHIDLib.plugin") } }) },
    };
    // BackBoard matches integrated digitizers before registering the
    // system gesture context. The per-report option alone arrives too late.
    if (!keyboard)
        properties.emplace("DisplayIntegrated",
            Property { Property::Kind::Boolean, { std::byte { 1 } } });
    Property pairs;
    pairs.kind = Property::Kind::Array;
    pairs.array_value.push_back(dictionary({
        { "DeviceUsagePage", number(usage_page) },
        { "DeviceUsage", number(usage) },
    }));
    if (n51_digitizer) {
        pairs.array_value.push_back(dictionary({
            { "DeviceUsagePage", number(usage_page) },
            { "DeviceUsage", number(touchscreen_usage) },
        }));
    }
    properties.emplace("DeviceUsagePairs", std::move(pairs));
    state.mach_queues.try_emplace(object);
    state.iokit_services.emplace(
        object, KernelSharedState::IOKitService { name,
                    { "IOHIDEventService", "IOService" }, std::move(properties),
                    "IOService:/IOPlatformExpertDevice/" + name, parent,
                    KernelSharedState::IOKitUserClientKind::HidEventService });
    existing = object;
    return object;
}

bool dispatch_arm64_request_locked(AddressSpace64& memory,
    KernelSharedState& state, const ProcessContext& process, Message& request,
    std::uint32_t identifier)
{
    if (identifier != arm64_map_memory && identifier != arm64_unmap_memory &&
        identifier != set_notification_port)
        return false;
    auto& client = state.arm64_hid_connections[request.destination];
    const auto update_ambient_light = [&] {
        if (is_ambient_light_connection(state, request.destination))
            update_ambient_light_schedule_locked(state);
    };
    const auto reply = [&](std::uint32_t result) {
        const std::array payload { 0U, 1U, result };
        static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(
            state, request, identifier, payload));
        return true;
    };
    if (identifier == set_notification_port) {
        const auto port = port_argument(request, complex_descriptor_base);
        if (!port || request.port_transfers.size() != 1)
            return reply(darwin::mig::bad_arguments);
        if (request.bytes.size() != 60 ||
            read_little_word(request.bytes, 48) != 0 ||
            !state.mach_port_objects.contains(port->object))
            return reply(iokit_abi::bad_argument);
        client.notification_port = port->object;
        update_ambient_light();
        return reply(iokit_abi::success);
    }
    const auto mapping = decode_arm64_memory_map(request, identifier);
    if (!mapping)
        return reply(darwin::mig::bad_arguments);
    if (mapping->task !=
            mach_task_identity::control_port_locked(state, process) ||
        mapping->type != 0)
        return reply(iokit_abi::bad_argument);
    if (identifier == arm64_unmap_memory) {
        if (client.queue == 0 || mapping->address != client.queue ||
            !memory.unmap(client.queue, queue_size))
            return reply(iokit_abi::bad_argument);
        client.queue = 0;
        update_ambient_light();
        return reply(iokit_abi::success);
    }
    if (mapping->options != 1)
        return reply(iokit_abi::bad_argument);
    if (client.queue == 0) {
        const auto region = memory.allocate(queue_size,
            MemoryPermission::Read | MemoryPermission::Write, 0, queue_size);
        if (!region)
            return reply(iokit_abi::no_memory);
        if (!memory.write32(*region, queue_size - queue_header_size)) {
            static_cast<void>(memory.unmap(*region, queue_size));
            return reply(iokit_abi::ipc_error);
        }
        client.queue = *region;
        update_ambient_light();
    }
    const auto payload = arm64_memory_map_reply(client.queue, queue_size);
    static_cast<void>(mach_ipc::enqueue_kernel_reply_locked(
        state, request, identifier, payload));
    return true;
}

MethodResult arm64_method_locked(KernelSharedState& state,
    std::uint32_t connection, std::uint32_t selector,
    std::span<const std::uint64_t> scalars, std::span<const std::byte> input,
    std::uint32_t scalar_output_capacity)
{
    if (selector == 2) { // IOHIDEventServiceUserClient::copyEvent
        if (scalars.size() != 2 || scalar_output_capacity != 0)
            return { iokit_abi::bad_argument, { }, { } };
        const auto client = state.iokit_connections.find(connection);
        if (client == state.iokit_connections.end())
            return { iokit_abi::bad_argument, { }, { } };
        // The virtual buttons deliver transitions through the queue. There is
        // no modeled headset switch for BackBoard's startup keyboard query.
        // Both devices still deliver their physical input on the queue.
        constexpr std::uint32_t keyboard = 3;
        if (client->second.service_port == state.native_button_hid_service ||
            static_cast<std::uint32_t>(scalars.front()) == keyboard)
            return { iokit_abi::error, { }, { } };
    }
    if (selector > 1)
        return { iokit_abi::unsupported, { }, { } };
    if (scalars.size() != 1 || !input.empty())
        return { iokit_abi::bad_argument, { }, { } };
    state.arm64_hid_connections[connection].started = selector == 0;
    if (is_ambient_light_connection(state, connection))
        update_ambient_light_schedule_locked(state);
    return { iokit_abi::success, { }, { } };
}

void note_arm64_queue_wake_locked(
    KernelSharedState& state, std::uint32_t sender, std::uint32_t destination)
{
    if (state.arm64_touch_origins.empty())
        return;
    const auto* port = state.mach_port_objects.find(destination);
    if (!port || !port->receive_owner || port->receive_owner == sender)
        return;
    for (auto& [object, client] : state.arm64_hid_connections) {
        const auto connection = state.iokit_connections.find(object);
        if (!client.started || !client.queue || !client.notification_port ||
            connection == state.iokit_connections.end() ||
            connection->second.service_port != state.native_touch_hid_service ||
            connection->second.owner_pid != sender)
            continue;
        client.forwarded_wake = { destination, port->sequence_number };
    }
}

bool arm64_touch_backlogged_locked(
    KernelSharedState& state, std::uint32_t contact_id)
{
    if (!state.arm64_touch_origins.contains(contact_id))
        return false;
    for (auto& [object, client] : state.arm64_hid_connections) {
        auto& wake = client.forwarded_wake;
        if (!client.started || !wake)
            continue;
        const auto queue = state.mach_queues.find(wake->port);
        if (queue == state.mach_queues.end() || queue->second.empty() ||
            state.mach_port_objects.sequence_number(wake->port) !=
                wake->sequence) {
            wake.reset();
            continue;
        }
        // A single pending wake is normal. Report pressure only if the
        // same notification remains unread across consecutive reports.
        if (std::exchange(wake->observed, true))
            return true;
    }
    return false;
}

bool enqueue_arm64_input(
    KernelSharedState& state, const Arm64Input& input, std::uint64_t timestamp)
{
    std::lock_guard lock { state.mach_mutex };
    const auto layout = event_layout(state.darwin_version);
    const auto touch = std::get_if<TouchInput>(&input);
    const auto service = touch ? state.native_touch_hid_service
                               : state.native_button_hid_service;
    if (service == 0 ||
        (touch && (!state.user_interface_geometry.valid() ||
                      !std::isfinite(touch->x) || !std::isfinite(touch->y))))
        return false;
    // Advance the physical contact once, even if multiple tasks subscribe
    // or a full queue drops this sample.
    const auto origin = touch ? touch_origin_locked(state, *touch) : 0U;
    bool queued = false;
    std::vector<std::byte> bytes;
    for (auto& [object, client] : state.arm64_hid_connections) {
        if (touch && touch->phase == TouchPhase::Down)
            client.forwarded_wake.reset();
        if (client.queue == 0 || !client.started ||
            client.notification_port == 0)
            continue;
        const auto connection = state.iokit_connections.find(object);
        if (connection == state.iokit_connections.end() ||
            connection->second.service_port != service)
            continue;
        const auto pid = connection->second.owner_pid;
        const auto memory = state.arm64_task_address_spaces.find(pid);
        if (memory == state.arm64_task_address_spaces.end())
            continue;
        if (!touch) {
            bytes = keyboard_event(layout, std::get<SystemButtonInput>(input),
                service, timestamp,
                connection->second.type == event_service_client);
        } else if (bytes.empty()) {
            bytes = digitizer_event(layout, *touch,
                state.user_interface_geometry, origin, service, timestamp);
        }
        if (enqueue_native_report_locked(*memory->second, state, client.queue,
                queue_size, client.notification_port, bytes)) {
            // A nonempty IODataQueue coalesces Mach notifications. Its owner
            // may still need a readiness check without a new port generation.
            state.note_task_wait_locked(pid);
            queued = true;
        }
    }
    return queued;
}

void deliver_arm64_ambient_light_locked(KernelSharedState& state,
    std::uint64_t timestamp,
    const std::function<AddressSpace64*(std::uint32_t)>& resolve_memory)
{
    const auto deadline = state.ambient_light_input.next_deadline();
    const auto now = state.clock.now();
    if (!deadline || *deadline > now)
        return;
    update_ambient_light_schedule_locked(state);
    if (!state.sensors)
        return;
    const auto event = state.ambient_light_input.sample(
        now, state.sensors->ambient_light());
    if (!event)
        return;
    const auto bytes = ambient_light_event(event_layout(state.darwin_version),
        std::get<HidEventQueue::AmbientLight>(event->input).lux,
        state.ambient_light_hid_service, timestamp);
    for (const auto& [object, client] : state.arm64_hid_connections) {
        if (!is_ready_ambient_light_connection(state, object, client))
            continue;
        const auto owner = state.iokit_connections.at(object).owner_pid;
        if (auto* memory = resolve_memory(owner)) {
            static_cast<void>(enqueue_native_report_locked(*memory, state,
                client.queue, queue_size, client.notification_port, bytes));
        }
    }
}

void close_arm64_connection_locked(
    AddressSpace64& memory, KernelSharedState& state, std::uint32_t connection)
{
    const auto found = state.arm64_hid_connections.find(connection);
    if (found == state.arm64_hid_connections.end())
        return;
    if (found->second.queue != 0)
        static_cast<void>(memory.unmap(found->second.queue, queue_size));
    state.arm64_hid_connections.erase(found);
    if (is_ambient_light_connection(state, connection))
        update_ambient_light_schedule_locked(state);
}

void retire_arm64_input(KernelSharedState& state, std::uint32_t pid)
{
    std::lock_guard lock { state.mach_mutex };
    std::erase_if(state.arm64_hid_connections, [&](const auto& entry) {
        const auto connection = state.iokit_connections.find(entry.first);
        return connection == state.iokit_connections.end() ||
               connection->second.owner_pid == pid;
    });
    if (state.ambient_light_hid_service != 0)
        update_ambient_light_schedule_locked(state);
}

} // namespace ilemu::kernel_iokit::hid
