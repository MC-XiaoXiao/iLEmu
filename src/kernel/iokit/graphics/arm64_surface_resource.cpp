// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_surface_resource.hpp"
#include "device_client.hpp"

#include "../../mach/support.hpp"
#include "foundation/address_space64.hpp"
#include "kernel/arm64_display_resources.hpp"
#include "kernel/iokit_abi.hpp"

#include <array>
#include <limits>
#include <new>
#include <utility>

namespace ilemu::kernel_iokit::graphics {
namespace {

    using Connection = KernelSharedState::IOKitGraphicsConnectionState;
    constexpr auto read_write =
        MemoryPermission::Read | MemoryPermission::Write;
    constexpr auto page_size = AddressSpace64::user_page_size;
    constexpr std::uint32_t data_resource = 0;
    constexpr std::uint32_t iosurface_texture = 0x82;
    constexpr std::size_t texture_info_size = 0x58;
    constexpr std::size_t surface_id_offset = 0x30;
    constexpr std::size_t resource_reply_size = 0x20;
    constexpr std::size_t resource_id_offset = 0xa0;
    constexpr std::size_t resource_shared_offset = 0x100;
    constexpr std::size_t event_count = 4;
    constexpr std::size_t event_size = 0x28;
    constexpr std::size_t event_index_offset = 0x1c;
    constexpr std::uint32_t no_resources = 0xe00002beU;

    MethodResult status(std::uint32_t error) { return { error, { }, { } }; }

    void append_address(std::vector<std::byte>& reply, std::uint64_t address)
    {
        for (std::size_t index = 0; index < sizeof(address); ++index) {
            reply.push_back(static_cast<std::byte>(address & 0xffU));
            address >>= 8U;
        }
    }

    void initialize_resource_metadata(std::span<std::byte> metadata, std::uint32_t id)
    {
        mach_support::write_little_word(metadata, resource_id_offset, id);
        for (std::size_t i = 0; i < event_count; ++i) {
            // A negative event index denotes an unissued fence.
            mach_support::write_little_word(metadata,
                i * event_size + event_index_offset,
                std::numeric_limits<std::uint32_t>::max());
        }
    }

    std::uint32_t available_resource_id(std::uint32_t next_id)
    {
        // Stock IOAccelContextAddResource rejects this sentinel.
        return next_id == 0xdeadbeefU ? next_id + 1 : next_id;
    }

    MethodResult resource_reply(std::uint64_t gpu_address, std::uint64_t cpu_address,
        std::uint64_t client_shared, std::vector<std::byte> reply)
    {
        append_address(reply, gpu_address);
        append_address(reply, cpu_address);
        append_address(reply, client_shared);
        append_address(reply, client_shared + resource_shared_offset);
        return { iokit_abi::success, { }, std::move(reply) };
    }

    MethodResult create_data_resource(AddressSpace64& memory,
        KernelSharedState& state, std::uint32_t connection,
        std::span<const std::byte> input)
    {
        // IOAccelSharedUserClient2 checks ordinary buffer cache-mode flags
        // and caps the requested size at 3/4 of the accelerator's memory.
        constexpr std::uint32_t cache_mode_flags = 0x700;
        const auto flags = mach_support::read_little_word(input, 4);
        const auto size = mach_support::read_little_word(input, 0x44);
        if ((flags & ~cache_mode_flags) != 0 || input[0x18] != std::byte { 1 } ||
            size == 0 || size > state.device_ram_bytes / 4U * 3U)
            return status(iokit_abi::bad_argument);

        auto& graphics = state.iokit_graphics_connections[connection];
        const auto id = available_resource_id(graphics.next_arm64_resource_id);
        if (id == 0)
            return status(no_resources);
        // The linked type 2 user client owns the resource and its guest
        // mapping. Native CPU and GPU addresses resolve to this same backing.
        constexpr auto kernel_page = AddressSpace64::page_size;
        const auto rounded_size = (size + kernel_page - 1) & ~(kernel_page - 1);
        try {
            auto [entry, inserted] = graphics.arm64_memory_mappings.try_emplace(id);
            if (!inserted)
                return status(no_resources);
            auto& mapping = entry->second;
            std::vector<std::byte> reply;
            reply.reserve(resource_reply_size);
            mapping.pages.resize(rounded_size / kernel_page + 1);
            for (auto& page : mapping.pages)
                page = std::make_shared<GuestPageBacking>();
            initialize_resource_metadata(mapping.pages.back()->bytes, id);
            const auto data = memory.map_page_backings(0, mapping.pages, read_write,
                page_size, { .maximum_permissions = read_write,
                    .inheritance = VmInheritance::None }, std::nullopt, false);
            if (data) {
                mapping.address = *data;
                graphics.next_arm64_resource_id = id + 1;
                return resource_reply(*data, *data, *data + rounded_size, std::move(reply));
            }
        } catch (const std::bad_alloc&) {
            // Release any reserved backing before reporting the native error.
        }
        static_cast<void>(release_arm64_data_resource_locked(memory, state, connection, id));
        return status(no_resources);
    }

    MethodResult create_surface_resource(AddressSpace64& memory,
        KernelSharedState& state, std::uint32_t pid, std::uint32_t connection,
        std::span<const std::byte> input)
    {
        // N51 GPUSupportMercury passes an 88-byte descriptor for an
        // IOSurface texture. It gives a transport ID, not a CPU address.
        const auto surface_id =
            mach_support::read_little_word(input, surface_id_offset);
        auto surface =
            state.arm64_display->retain_surface_pages(pid, surface_id);
        if (!surface)
            return status(iokit_abi::not_found);
        auto& graphics = state.iokit_graphics_connections[connection];
        auto& next_id = graphics.next_arm64_resource_id;
        const auto id = available_resource_id(next_id);
        if (id == 0)
            return status(iokit_abi::no_memory);

        std::array<std::byte, resource_id_offset + sizeof(id)>
            metadata { };
        initialize_resource_metadata(metadata, id);
        const auto surface_size = surface->mapping.mapping_size;
        const auto total_size = surface_size + page_size;
        const auto base = memory.allocate(total_size, read_write, 0, page_size);
        if (!base)
            return status(iokit_abi::no_memory);
        const auto client_shared = *base + surface_size;
        if (!memory.unmap(*base, surface_size) ||
            !memory.map_page_backings(*base, surface->pages, read_write) ||
            !memory.inherit(*base, total_size, VmInheritance::None) ||
            !memory.write(client_shared, metadata)) {
            static_cast<void>(memory.unmap(*base, total_size));
            return status(iokit_abi::no_memory);
        }
        // The stock wrapper uses OSAtomicAdd32 on resource_shared + 0x18
        // to acquire its initial reference, then releases it before method 1.
        graphics.arm64_surfaces.emplace(
            id, Connection::Arm64SurfaceResource {
                           *base, total_size, std::move(surface->lease) });
        next_id = id + 1;
        const auto data = *base + surface->data_offset;
        std::vector<std::byte> reply;
        reply.reserve(resource_reply_size);
        return resource_reply(data, data, client_shared, std::move(reply));
    }

} // namespace

MethodResult dispatch_arm64_surface_resource_locked(AddressSpace64& memory,
    KernelSharedState& state, std::uint32_t pid, std::uint32_t connection,
    std::uint32_t selector, std::span<const std::uint64_t> scalars,
    std::span<const std::byte> input, std::uint32_t scalar_output_capacity,
    std::uint32_t inband_output_capacity)
{
    switch (selector) {
    case 0:
        if (!scalars.empty() || scalar_output_capacity != 0 ||
            inband_output_capacity < resource_reply_size ||
            input.size() != texture_info_size)
            return status(iokit_abi::bad_argument);
        switch (mach_support::read_little_word(input, 0)) {
        case data_resource:
            return create_data_resource(memory, state, connection, input);
        case iosurface_texture:
            if (state.arm64_display)
                return create_surface_resource(memory, state, pid, connection, input);
            break;
        }
        return status(iokit_abi::unsupported);
    case 1: {
        if (scalars.size() != 1 || scalar_output_capacity != 0 ||
            !input.empty() || inband_output_capacity != 0 ||
            scalars.front() > std::numeric_limits<std::uint32_t>::max())
            return status(iokit_abi::bad_argument);
        const auto share = state.iokit_graphics_connections.find(connection);
        if (share == state.iokit_graphics_connections.end())
            return status(iokit_abi::not_found);
        auto& resources = share->second.arm64_surfaces;
        const auto id = static_cast<std::uint32_t>(scalars.front());
        const auto resource = resources.find(id);
        if (resource == resources.end())
            return status(release_arm64_data_resource_locked(memory, state, connection, id)
                    ? iokit_abi::success : iokit_abi::not_found);
        static_cast<void>(
            memory.unmap(resource->second.base, resource->second.size));
        resources.erase(resource);
        return status(iokit_abi::success);
    }
    default:
        return status(iokit_abi::unsupported);
    }
}

} // namespace ilemu::kernel_iokit::graphics
