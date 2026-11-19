// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "device_client.hpp"
#include "arm64_surface_resource.hpp"

#include "../../mach/support.hpp"
#include "foundation/address_space.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/macho.hpp"
#include "kernel/ioaccel_event_abi.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <algorithm>
#include <limits>
#include <string_view>
#include <utility>

namespace ilemu {
std::optional<IOAccelEventAbi> IOAccelEventAbi::detect(const MachOImage& image)
{
    const auto exports = [&](std::string_view name) {
        return std::any_of(image.symbols().begin(), image.symbols().end(),
            [&](const MachSymbol& symbol) {
                return symbol.name == name && symbol.section != 0U &&
                       symbol.value != 0U;
            });
    };
    if (exports("_IOAccelDeviceTestEventBasic"))
        return IOAccelEventAbi { "IOAccelDeviceTestEventBasic" };
    if (exports("_IOAccelDeviceTestEventFast"))
        return IOAccelEventAbi { "IOAccelDeviceTestEventFast" };
    return std::nullopt;
}
} // namespace ilemu

namespace ilemu::kernel_iokit::graphics {
namespace {
    // Internal mapping key, not an IOConnectMapMemory memory selector.
    constexpr auto device_mapping_key =
        std::numeric_limits<std::uint32_t>::max();
    enum class MappingReplyProfile { CompactEventQueue, ExtendedEventQueue };

    [[nodiscard]] std::optional<MappingReplyProfile> mapping_reply_profile(
        std::uint32_t capacity)
    {
        switch (capacity) {
        case 0x258U: return MappingReplyProfile::CompactEventQueue;
        case 0x260U: return MappingReplyProfile::ExtendedEventQueue;
        default: return std::nullopt;
        }
    }
    constexpr std::uint32_t config_reply_size = 32U;
    constexpr std::uint32_t extended_config_reply_size = 40U;
    constexpr std::uint32_t name_reply_size = 64U;
    // The two reply sizes are distinct ABI profiles.  The compact profile
    // packs the queue metadata four bytes earlier; the extended profile used
    // by the 608-byte iPhone5 accelerator reply retains the legacy padding.
    struct MappingReplyLayout {
        std::size_t queue_count_offset;
        std::size_t predicate_offset;
    };

    [[nodiscard]] constexpr MappingReplyLayout mapping_reply_layout(
        MappingReplyProfile profile)
    {
        return profile == MappingReplyProfile::CompactEventQueue
            ? MappingReplyLayout { 0x14U, 0x18U }
            : MappingReplyLayout { 0x1cU, 0x20U };
    }
    constexpr std::uint32_t arena_size = 2U * AddressSpace::page_size;
    constexpr std::uint64_t arm64_arena_size =
        2 * AddressSpace64::user_page_size;
    constexpr std::uint32_t n51_device_mapping_reply_size = 0x160U;
    // The N51 kernelcache maps GPU registers 0x00013200 and 0x00014100
    // to this chip ID. Use this supported revision for the virtual G6430.
    constexpr std::uint32_t n51_virtual_agx_chip_id = 0x01320403U;
    constexpr std::uint64_t maximum_memory_bytes = 512ULL * 1024U * 1024U;

    void word(std::vector<std::byte>& bytes, std::size_t offset,
        std::uint32_t value)
    {
        for (std::size_t index = 0; index < sizeof(value); ++index)
            bytes[offset + index] =
                static_cast<std::byte>((value >> (index * 8U)) & 0xffU);
    }

    void string(std::vector<std::byte>& bytes, std::size_t offset,
        std::string_view value)
    {
        std::transform(value.begin(), value.end(), bytes.begin() + offset,
            [](char c) { return static_cast<std::byte>(c); });
    }

    std::vector<std::byte> memory_configuration(
        const KernelSharedState& state, std::uint32_t size)
    {
        std::vector<std::byte> result(size);
        // GPUSupport reads the two allocation limits as uint64 in either ABI.
        const auto bytes = static_cast<std::uint32_t>(
            std::min(state.device_ram_bytes, maximum_memory_bytes));
        word(result, 8U, bytes);
        word(result, 16U, bytes);
        return result;
    }
} // namespace

std::optional<MethodResult> dispatch_device_method_locked(AddressSpace& memory,
    KernelSharedState& state, std::uint32_t connection_object,
    std::uint32_t selector, std::span<const std::uint64_t> scalar_input,
    std::span<const std::byte> inband_input,
    std::uint32_t scalar_output_capacity,
    std::uint32_t inband_output_capacity)
{
    const auto client = state.iokit_connections.find(connection_object);
    if (client == state.iokit_connections.end() || client->second.type != 1U)
        return std::nullopt;

    auto& connection = state.iokit_graphics_connections[connection_object];
    auto mapping = connection.memory_mappings.find(device_mapping_key);
    const bool initialized = mapping != connection.memory_mappings.end();
    const auto reply_profile = mapping_reply_profile(inband_output_capacity);
    const bool mapping_request = selector == 2U && reply_profile.has_value();
    if (!initialized && !mapping_request)
        return std::nullopt;
    if (!scalar_input.empty() || !inband_input.empty() ||
        scalar_output_capacity != 0U)
        return MethodResult { iokit_abi::bad_argument, {}, {} };

    std::vector<std::byte> result;
    switch (selector) {
    case 2U: {
        if (!reply_profile)
            return MethodResult { iokit_abi::bad_argument, {}, {} };
        if (!initialized) {
            const auto address = mach_support::find_free_guest_region(
                memory, 0x1d000000U, arena_size);
            if (!address || !memory.map(*address, arena_size,
                    MemoryPermission::Read | MemoryPermission::Write))
                return MethodResult { iokit_abi::no_memory, {}, {} };
            mapping = connection.memory_mappings.emplace(device_mapping_key,
                KernelSharedState::IOKitGraphicsConnectionState::MemoryMapping {
                    *address, arena_size, arena_size }).first;
        }
        result.resize(inband_output_capacity);
        // Native IOAccelDeviceCreate consumes two 64-bit guest addresses,
        // a queue count, and the firmware event predicate's symbol name.
        // The host GL dispatch backend does not submit kernel GPU commands.
        // This is one initially idle event queue, with no active resources;
        // never mark an outstanding event complete to bypass a wait.
        word(result, 0U, mapping->second.address);
        word(result, 8U, mapping->second.address + AddressSpace::page_size);
        const auto layout = mapping_reply_layout(*reply_profile);
        word(result, layout.queue_count_offset, 1U);
        string(result, layout.predicate_offset,
            state.ioaccel_event_abi.predicate);
        break;
    }
    case 0U: {
        if (inband_output_capacity != config_reply_size &&
            inband_output_capacity != extended_config_reply_size)
            return MethodResult { iokit_abi::bad_argument, {}, {} };
        result = memory_configuration(state, inband_output_capacity);
        break;
    }
    case 1U:
        if (inband_output_capacity != name_reply_size)
            return MethodResult { iokit_abi::bad_argument, {}, {} };
        result.resize(name_reply_size);
        string(result, 0U, "iLEmu graphics accelerator");
        break;
    default:
        return MethodResult { iokit_abi::unsupported, {}, {} };
    }
    return MethodResult { iokit_abi::success, {}, std::move(result) };
}

MethodResult dispatch_arm64_device_method_locked(AddressSpace64& memory,
    KernelSharedState& state, std::uint32_t connection_object,
    std::uint32_t selector, std::span<const std::uint64_t> scalar_input,
    std::span<const std::byte> inband_input,
    std::uint32_t scalar_output_capacity, std::uint32_t inband_output_capacity)
{
    const auto client = state.iokit_connections.find(connection_object);
    if (client == state.iokit_connections.end() ||
        state.graphics_accelerator != GraphicsAcceleratorKind::PowerVrG6430)
        return { iokit_abi::unsupported, { }, { } };
    if (client->second.type == arm64_shared_connection_type)
        return dispatch_arm64_surface_resource_locked(memory, state,
            client->second.owner_pid, connection_object, selector, scalar_input,
            inband_input, scalar_output_capacity, inband_output_capacity);
    if (client->second.type != arm64_device_connection_type)
        return { iokit_abi::unsupported, { }, { } };
    if (!scalar_input.empty() || !inband_input.empty() ||
        scalar_output_capacity != 0)
        return { iokit_abi::bad_argument, { }, { } };

    auto& arena =
        state.iokit_graphics_connections[connection_object].arm64_device_arena;
    std::vector<std::byte> result;
    switch (selector) {
    case 2: {
        if (inband_output_capacity < n51_device_mapping_reply_size)
            return { iokit_abi::bad_argument, { }, { } };
        if (arena == 0) {
            const auto address = memory.allocate(arm64_arena_size,
                MemoryPermission::Read | MemoryPermission::Write, 0,
                AddressSpace64::user_page_size);
            if (!address)
                return { iokit_abi::no_memory, { }, { } };
            arena = *address;
        }
        // Stock IOAccelDeviceCreate's 352-byte reply contains a queue
        // completion counter address, an event table address, a queue count
        // and the event predicate's dlsym name. A newly opened queue is idle.
        result.resize(n51_device_mapping_reply_size);
        const auto event_table = arena + AddressSpace64::user_page_size;
        word(result, 0, static_cast<std::uint32_t>(arena));
        word(result, 4, static_cast<std::uint32_t>(arena >> 32U));
        word(result, 8, static_cast<std::uint32_t>(event_table));
        word(result, 12, static_cast<std::uint32_t>(event_table >> 32U));
        word(result, 0x1c, 1);
        string(result, 0x20, "IOAccelDeviceTestEventBasic");
        break;
    }
    case 0:
        if (arena == 0 || inband_output_capacity < config_reply_size)
            return { iokit_abi::bad_argument, { }, { } };
        result = memory_configuration(state, config_reply_size);
        break;
    case 1:
        if (arena == 0 || inband_output_capacity < name_reply_size)
            return { iokit_abi::bad_argument, { }, { } };
        result.resize(name_reply_size);
        string(result, 0, agx_g6430_service_class);
        break;
    case 5:
        if (arena == 0 || inband_output_capacity < sizeof(n51_virtual_agx_chip_id))
            return { iokit_abi::bad_argument, { }, { } };
        result.resize(sizeof(n51_virtual_agx_chip_id));
        word(result, 0, n51_virtual_agx_chip_id);
        break;
    default:
        return { iokit_abi::unsupported, { }, { } };
    }
    return { iokit_abi::success, { }, std::move(result) };
}

void close_arm64_device_locked(AddressSpace64& memory, KernelSharedState& state,
    std::uint32_t connection_object)
{
    const auto found = state.iokit_graphics_connections.find(connection_object);
    if (found == state.iokit_graphics_connections.end())
        return;
    if (const auto arena = found->second.arm64_device_arena; arena != 0)
        static_cast<void>(memory.unmap(arena, arm64_arena_size));
    for (const auto& [id, resource] : found->second.arm64_surfaces) {
        static_cast<void>(id);
        static_cast<void>(memory.unmap(resource.base, resource.size));
    }
    state.iokit_graphics_connections.erase(found);
}

std::uint32_t link_arm64_accelerator_client_locked(KernelSharedState& state,
    std::uint32_t context_object, std::uint32_t shared_object)
{
    const auto context = state.iokit_connections.find(context_object);
    const auto shared = state.iokit_connections.find(shared_object);
    if (context == state.iokit_connections.end() ||
        shared == state.iokit_connections.end() ||
        context->second.owner_pid != shared->second.owner_pid ||
        context->second.service_port != shared->second.service_port ||
        context->second.type != arm64_gl_context_connection_type ||
        shared->second.type != arm64_shared_connection_type)
        return iokit_abi::bad_argument;
    auto& connection = state.iokit_graphics_connections[context_object];
    if (connection.shared_connection_object != 0 &&
        connection.shared_connection_object != shared_object)
        return iokit_abi::bad_argument;
    connection.shared_connection_object = shared_object;
    return iokit_abi::success;
}

void retire_arm64_devices_locked(KernelSharedState& state, std::uint32_t pid)
{
    std::vector<std::uint32_t> devices;
    for (const auto& [object, connection] : state.iokit_connections) {
        if (connection.owner_pid != pid)
            continue;
        const auto service = state.iokit_services.find(connection.service_port);
        if (service != state.iokit_services.end() &&
            service->second.class_name == agx_g6430_service_class)
            devices.push_back(object);
    }
    // Exec and exit dispose of the old task VM, including the device arena.
    for (const auto object : devices) {
        state.iokit_graphics_connections.erase(object);
        mach_support::terminate_receive_object_locked(state, object);
    }
}

} // namespace ilemu::kernel_iokit::graphics
