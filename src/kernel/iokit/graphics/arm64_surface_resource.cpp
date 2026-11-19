// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_surface_resource.hpp"

#include "../../mach/support.hpp"
#include "foundation/address_space64.hpp"
#include "kernel/arm64_display_resources.hpp"
#include "kernel/iokit_abi.hpp"

#include <array>
#include <limits>

namespace ilemu::kernel_iokit::graphics {
namespace {

    using Connection = KernelSharedState::IOKitGraphicsConnectionState;
    constexpr auto read_write =
        MemoryPermission::Read | MemoryPermission::Write;
    constexpr auto page_size = AddressSpace64::user_page_size;
    constexpr std::uint32_t iosurface_texture = 0x82;
    constexpr std::size_t texture_info_size = 0x58;
    constexpr std::size_t surface_id_offset = 0x30;
    constexpr std::size_t resource_reply_size = 0x20;
    constexpr std::size_t resource_id_offset = 0xa0;
    constexpr std::size_t resource_shared_offset = 0x100;
    constexpr std::size_t event_count = 4;
    constexpr std::size_t event_size = 0x28;
    constexpr std::size_t event_index_offset = 0x1c;

    MethodResult status(std::uint32_t error) { return { error, { }, { } }; }

    void append_address(std::vector<std::byte>& reply, std::uint64_t address)
    {
        for (std::size_t index = 0; index < sizeof(address); ++index) {
            reply.push_back(static_cast<std::byte>(address & 0xffU));
            address >>= 8U;
        }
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
        if (next_id == 0)
            return status(iokit_abi::no_memory);
        if (next_id == 0xdeadbeefU)
            ++next_id; // Stock IOAccelContextAddResource rejects this sentinel.

        std::array<std::byte, resource_id_offset + sizeof(next_id)>
            metadata { };
        mach_support::write_little_word(metadata, resource_id_offset, next_id);
        for (std::size_t i = 0; i < event_count; ++i) {
            // The native predicate interprets a negative index as unused.
            mach_support::write_little_word(metadata,
                i * event_size + event_index_offset,
                std::numeric_limits<std::uint32_t>::max());
        }
        const auto surface_size = surface->mapping.mapping_size;
        const auto total_size = surface_size + page_size;
        const auto base = memory.allocate(total_size, read_write, 0, page_size);
        if (!base)
            return status(iokit_abi::no_memory);
        const auto client_shared = *base + surface_size;
        const auto resource_shared = client_shared + resource_shared_offset;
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
            next_id++, Connection::Arm64SurfaceResource {
                           *base, total_size, std::move(surface->lease) });
        const auto data = *base + surface->data_offset;
        std::vector<std::byte> reply;
        reply.reserve(resource_reply_size);
        append_address(reply, data); // Virtual address of the same backing.
        append_address(reply, data); // CPU alias used by IOAccelResource.
        append_address(reply, client_shared);
        append_address(reply, resource_shared);
        return { iokit_abi::success, { }, std::move(reply) };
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
        if (!state.arm64_display ||
            mach_support::read_little_word(input, 0) != iosurface_texture)
            return status(iokit_abi::unsupported);
        return create_surface_resource(memory, state, pid, connection, input);
    case 1: {
        if (scalars.size() != 1 || scalar_output_capacity != 0 ||
            !input.empty() || inband_output_capacity != 0 ||
            scalars.front() > std::numeric_limits<std::uint32_t>::max())
            return status(iokit_abi::bad_argument);
        const auto share = state.iokit_graphics_connections.find(connection);
        if (share == state.iokit_graphics_connections.end())
            return status(iokit_abi::not_found);
        auto& resources = share->second.arm64_surfaces;
        const auto resource =
            resources.find(static_cast<std::uint32_t>(scalars.front()));
        if (resource == resources.end())
            return status(iokit_abi::not_found);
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
