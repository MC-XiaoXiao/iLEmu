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
#include <array>
#include <limits>
#include <new>
#include <numeric>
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
    constexpr std::uint64_t n51_device_event_list_size = 0x3ff000;
    constexpr std::uint64_t arm64_arena_size =
        AddressSpace64::user_page_size + n51_device_event_list_size;
    constexpr std::uint32_t n51_device_mapping_reply_size = 0x160U;
    // The N51 kernelcache maps GPU registers 0x00013200 and 0x00014100
    // to this chip ID. Use this supported revision for the virtual G6430.
    constexpr std::uint32_t n51_virtual_agx_chip_id = 0x01320403U;
    constexpr std::uint64_t maximum_memory_bytes = 512ULL * 1024U * 1024U;

    using DeviceMemory = KernelSharedState::IOKitGraphicsConnectionState::
        Arm64MemoryMapping;
    constexpr auto read_write =
        MemoryPermission::Read | MemoryPermission::Write;
    constexpr std::uint32_t sideband_memory_type = 0;
    constexpr std::uint32_t fence_bookkeeping_memory_type = 1;
    constexpr std::uint32_t fence_event_memory_type = 2;
    // Private arena key in Arm64MemoryMapping, outside the clientMemoryForType ABI.
    constexpr auto data_buffer_mapping_key = std::numeric_limits<std::uint32_t>::max();
    constexpr std::uint32_t sideband_initial_size = 0x4000;
    constexpr std::uint32_t sideband_maximum_size = 0x40000;
    constexpr std::uint32_t n51_kernel_page_size = 0x1000;
    constexpr std::uint32_t io_map_anywhere = 1;
    constexpr std::uint32_t no_resources = 0xe00002beU;
    // AGXGLContext initializes fifteen IOAccel data-buffer classes. Mercury
    // supplies space for sixteen classes on its first, empty submission.
    constexpr std::array<std::uint32_t, 15> n51_data_buffer_sizes {
        0x4000, 0x4000, 0x4000, 0x4000, 0x4000, 0x4000, 0x4000, 0x4000,
        0x4000, 0x4000, 0x4000, 0x4000, 0x3000, 0x2000, 0x1000
    };
    constexpr std::size_t context_data_input_size = 0x88;
    constexpr std::size_t context_data_reply_header_size = 0x10;
    constexpr std::size_t context_data_record_size = 0x30;
    constexpr std::size_t context_data_reply_size = context_data_reply_header_size +
        n51_data_buffer_sizes.size() * context_data_record_size;
    constexpr std::size_t context_data_input_count = 16;
    constexpr std::size_t resource_metadata_stride = 0x200;
    constexpr std::size_t resource_shared_offset = 0x100;
    constexpr std::array<std::uint32_t, 4> empty_sideband_commands {
        0x00020100U, 0U, 0x00000200U, 0U
    };
    static_assert(AddressSpace64::page_size % resource_metadata_stride == 0);

    bool owns_device_page(AddressSpace64& memory, const DeviceMemory& mapping,
        std::size_t index)
    {
        const auto address =
            mapping.address + index * AddressSpace64::page_size;
        return memory.shared_memory_identity(address) ==
               SharedMemoryIdentity { mapping.pages[index], 0 };
    }

    void unmap_device_memory(AddressSpace64& memory, DeviceMemory& mapping)
    {
        if (mapping.address == 0)
            return;
        for (std::size_t page = 0; page < mapping.pages.size(); ++page) {
            if (owns_device_page(memory, mapping, page)) {
                static_cast<void>(memory.unmap(
                    mapping.address + page * AddressSpace64::page_size,
                    AddressSpace64::page_size));
            }
        }
        mapping.address = 0;
    }

    bool device_mapping_live(AddressSpace64& memory, const DeviceMemory& mapping,
        std::uint32_t size, MemoryPermission permissions)
    {
        if (mapping.address == 0 ||
            !memory.accessible(mapping.address, size, permissions))
            return false;
        for (std::size_t index = 0; index < mapping.pages.size(); ++index) {
            if (!owns_device_page(memory, mapping, index))
                return false;
        }
        return true;
    }

    void initialize_fence_events(std::span<std::byte> page)
    {
        constexpr std::size_t event_size = 0x28;
        constexpr std::size_t event_index = 0x1c;
        constexpr std::size_t event_tag = 0x20;
        // N51 AGXEventMachine uses IOAccelEventMachineList2's initial records.
        // A negative event index denotes a fence that has never been issued.
        for (std::size_t offset = 0; offset + event_size <= page.size();
            offset += event_size) {
            mach_support::write_little_word(page, offset + event_index,
                std::numeric_limits<std::uint32_t>::max());
            mach_support::write_little_word(page, offset + event_tag, 0x4e495645U);
            mach_support::write_little_word(page, offset + event_tag + 4, 0x5449U);
        }
    }

    bool initialize_sideband(AddressSpace64& memory, std::uint64_t address)
    {
        // IOAccelContext2 initializes the two dword capacities and the
        // record headers at offsets 0x10 and 0x18 each time it returns type 0.
        constexpr std::array words {
            sideband_initial_size / 4U - 4U, sideband_maximum_size / 4U - 4U,
            0U, 0U, empty_sideband_commands[0], empty_sideband_commands[1],
            empty_sideband_commands[2], empty_sideband_commands[3]
        };
        std::array<std::byte, sizeof(words)> header { };
        for (std::size_t index = 0; index < words.size(); ++index) {
            mach_support::write_little_word(header, index * sizeof(std::uint32_t),
                words[index]);
        }
        return memory.write(address, header);
    }

    void word(std::vector<std::byte>& bytes, std::size_t offset,
        std::uint32_t value)
    {
        for (std::size_t index = 0; index < sizeof(value); ++index)
            bytes[offset + index] =
                static_cast<std::byte>((value >> (index * 8U)) & 0xffU);
    }

    void address(std::vector<std::byte>& bytes, std::size_t offset,
        std::uint64_t value)
    {
        word(bytes, offset, static_cast<std::uint32_t>(value));
        word(bytes, offset + 4, static_cast<std::uint32_t>(value >> 32U));
    }

    MethodResult initialize_context_data(AddressSpace64& memory,
        KernelSharedState& state, std::uint32_t connection_object,
        std::span<const std::uint64_t> scalars, std::span<const std::byte> input,
        std::uint32_t scalar_output_capacity, std::uint32_t output_capacity)
    {
        if (!scalars.empty() || scalar_output_capacity != 0 ||
            input.size() != context_data_input_size ||
            output_capacity < context_data_reply_header_size +
                context_data_input_count * context_data_record_size)
            return { iokit_abi::bad_argument, { }, { } };
        if (mach_support::read_little_word(input, 0) != 0 ||
            mach_support::read_little_word(input, 4) != context_data_input_count ||
            !std::ranges::all_of(input.subspan(8), [](std::byte value) {
                return value == std::byte { };
            }))
            return { iokit_abi::unsupported, { }, { } };

        const auto found = state.iokit_graphics_connections.find(connection_object);
        if (found == state.iokit_graphics_connections.end())
            return { iokit_abi::bad_argument, { }, { } };
        auto& context = found->second;
        const auto shared = state.iokit_graphics_connections.find(
            context.shared_connection_object);
        const auto sideband = context.arm64_memory_mappings.find(sideband_memory_type);
        if (shared == state.iokit_graphics_connections.end() ||
            sideband == context.arm64_memory_mappings.end() ||
            !device_mapping_live(memory, sideband->second, sideband_initial_size,
                MemoryPermission::Read))
            return { iokit_abi::bad_argument, { }, { } };
        std::array<std::uint32_t, empty_sideband_commands.size()> commands;
        if (context.arm64_memory_mappings.contains(data_buffer_mapping_key) ||
            !memory.copy_out(sideband->second.address + 0x10,
                std::as_writable_bytes(std::span { commands })) ||
            commands != empty_sideband_commands)
            return { iokit_abi::unsupported, { }, { } };

        auto next_id = shared->second.next_arm64_resource_id;
        if (next_id == 0 || next_id > std::numeric_limits<std::uint32_t>::max() -
                n51_data_buffer_sizes.size() - 1)
            return { no_resources, { }, { } };
        constexpr auto data_bytes = std::accumulate(n51_data_buffer_sizes.begin(),
            n51_data_buffer_sizes.end(), std::size_t { });
        constexpr auto metadata_pages = (n51_data_buffer_sizes.size() *
            resource_metadata_stride + AddressSpace64::page_size - 1) /
            AddressSpace64::page_size;
        DeviceMemory mapping;
        try {
            std::vector<std::byte> reply(context_data_reply_size);
            mapping.pages.resize(data_bytes / AddressSpace64::page_size + metadata_pages);
            for (auto& page : mapping.pages)
                page = std::make_shared<GuestPageBacking>();
            std::size_t metadata_offset = data_bytes;
            for (std::size_t index = 0; index < n51_data_buffer_sizes.size(); ++index) {
                if (next_id == 0xdeadbeefU)
                    ++next_id;
                auto& page = mapping.pages[metadata_offset / AddressSpace64::page_size];
                auto metadata = std::span { page->bytes }.subspan(
                    metadata_offset % AddressSpace64::page_size, resource_metadata_stride);
                initialize_fence_events(metadata.first(0xa0));
                mach_support::write_little_word(metadata, 0xa0, next_id);
                metadata[resource_shared_offset + 0xc] = std::byte { 1 };
                metadata[resource_shared_offset + 0x1c] = std::byte { 1 };
                const auto record = context_data_reply_header_size +
                    index * context_data_record_size;
                word(reply, record + 0x28, next_id++);
                metadata_offset += resource_metadata_stride;
            }
            const auto base = memory.map_page_backings(0, mapping.pages, read_write,
                AddressSpace64::user_page_size,
                { .maximum_permissions = read_write, .inheritance = VmInheritance::None },
                std::nullopt, false);
            if (!base)
                return { no_resources, { }, { } };
            mapping.address = *base;
            auto data = *base;
            auto metadata = *base + data_bytes;
            for (std::size_t index = 0; index < n51_data_buffer_sizes.size(); ++index) {
                const auto record = context_data_reply_header_size +
                    index * context_data_record_size;
                address(reply, record, data);
                word(reply, record + 8, n51_data_buffer_sizes[index]);
                address(reply, record + 0x10, data);
                address(reply, record + 0x18, metadata);
                address(reply, record + 0x20, metadata + resource_shared_offset);
                data += n51_data_buffer_sizes[index];
                metadata += resource_metadata_stride;
            }
            word(reply, 0, static_cast<std::uint32_t>(n51_data_buffer_sizes.size()));
            context.arm64_memory_mappings.try_emplace(data_buffer_mapping_key,
                std::move(mapping));
            shared->second.next_arm64_resource_id = next_id;
            // This request contains neither data nor a GPU job. The returned
            // buffers are live, and all event records remain unissued.
            return { iokit_abi::success, { }, std::move(reply) };
        } catch (const std::bad_alloc&) {
            unmap_device_memory(memory, mapping);
            return { no_resources, { }, { } };
        }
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
    if (client->second.type == arm64_gl_context_connection_type && selector == 2)
        return initialize_context_data(memory, state, connection_object, scalar_input,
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
        string(result, 0x20, "IOAccelDeviceTestEventList");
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

Arm64DeviceMemoryResult map_arm64_device_memory_locked(AddressSpace64& memory,
    KernelSharedState& state, std::uint32_t connection_object, std::uint32_t type,
    std::uint32_t options)
{
    const auto connection = state.iokit_connections.find(connection_object);
    if (connection == state.iokit_connections.end() ||
        connection->second.type != arm64_gl_context_connection_type ||
        type > fence_event_memory_type || options != io_map_anywhere)
        return { iokit_abi::unsupported };

    auto& mappings = state.iokit_graphics_connections[connection_object]
                         .arm64_memory_mappings;
    // Each 40-byte event has a corresponding 16-byte bookkeeping record.
    // The initial native event mapping and its rounded bookkeeping both
    // occupy one 4 KiB N51 kernel page.
    if (type == fence_bookkeeping_memory_type &&
        !mappings.contains(fence_event_memory_type))
        return { no_resources };
    auto& mapping = mappings[type];
    const auto size =
        type == sideband_memory_type ? sideband_initial_size : n51_kernel_page_size;
    const auto permissions = type == fence_event_memory_type
                                 ? MemoryPermission::Read : read_write;
    if (!device_mapping_live(memory, mapping, size, permissions)) {
        unmap_device_memory(memory, mapping);
        const auto page_count = size / AddressSpace64::page_size;
        if (mapping.pages.empty()) {
            mapping.pages.reserve(page_count);
            for (std::size_t index = 0; index < page_count; ++index)
                mapping.pages.push_back(std::make_shared<GuestPageBacking>());
            if (type == fence_event_memory_type)
                initialize_fence_events(mapping.pages.front()->bytes);
        }
        const auto address = memory.map_page_backings(0, mapping.pages,
            permissions, AddressSpace64::user_page_size,
            { .maximum_permissions = permissions,
                .inheritance = VmInheritance::None },
            std::nullopt, false);
        if (!address)
            return { type == sideband_memory_type ? iokit_abi::no_memory : no_resources };
        mapping.address = *address;
    }

    if (type == sideband_memory_type && !initialize_sideband(memory, mapping.address)) {
        unmap_device_memory(memory, mapping);
        return { iokit_abi::ipc_error };
    }
    return { iokit_abi::success, mapping.address, size };
}

std::uint32_t unmap_arm64_device_memory_locked(AddressSpace64& memory,
    KernelSharedState& state, std::uint32_t connection_object, std::uint32_t type,
    std::uint64_t address)
{
    if (type > fence_event_memory_type)
        return iokit_abi::unsupported;
    const auto found = state.iokit_graphics_connections.find(connection_object);
    if (found == state.iokit_graphics_connections.end() || address == 0)
        return iokit_abi::bad_argument;
    auto& mappings = found->second.arm64_memory_mappings;
    const auto mapping = mappings.find(type);
    if (mapping == mappings.end() || mapping->second.address != address)
        return iokit_abi::bad_argument;
    unmap_device_memory(memory, mapping->second);
    return iokit_abi::success;
}

void close_arm64_device_locked(AddressSpace64& memory, KernelSharedState& state,
    std::uint32_t connection_object)
{
    const auto found = state.iokit_graphics_connections.find(connection_object);
    if (found == state.iokit_graphics_connections.end())
        return;
    if (const auto arena = found->second.arm64_device_arena; arena != 0)
        static_cast<void>(memory.unmap(arena, arm64_arena_size));
    for (auto& [type, mapping] : found->second.arm64_memory_mappings) {
        static_cast<void>(type);
        unmap_device_memory(memory, mapping);
    }
    for (const auto& [id, resource] : found->second.arm64_surfaces) {
        static_cast<void>(id);
        static_cast<void>(memory.unmap(resource.base, resource.size));
    }
    state.iokit_graphics_connections.erase(found);
}

bool release_arm64_data_resource_locked(AddressSpace64& memory,
    KernelSharedState& state, std::uint32_t connection, std::uint32_t resource)
{
    const auto found = state.iokit_graphics_connections.find(connection);
    if (found == state.iokit_graphics_connections.end())
        return false;
    auto& mappings = found->second.arm64_memory_mappings;
    const auto mapping = mappings.find(resource);
    if (mapping == mappings.end())
        return false;
    unmap_device_memory(memory, mapping->second);
    mappings.erase(mapping);
    return true;
}

AddressSpace64* arm64_data_resource_owner_locked(const KernelSharedState& state,
    std::uint32_t connection)
{
    const auto found = state.iokit_graphics_connections.find(connection);
    if (found == state.iokit_graphics_connections.end() ||
        found->second.arm64_memory_mappings.empty())
        return nullptr;
    const auto client = state.iokit_connections.find(connection);
    if (client == state.iokit_connections.end() ||
        client->second.type != arm64_shared_connection_type)
        return nullptr;
    const auto owner = state.arm64_task_address_spaces.find(client->second.owner_pid);
    return owner == state.arm64_task_address_spaces.end() ? nullptr : owner->second;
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
    // Context data buffers and IOSurface resources share the namespace owned
    // by the type 2 client, even before its first resource method.
    state.iokit_graphics_connections.try_emplace(shared_object);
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
