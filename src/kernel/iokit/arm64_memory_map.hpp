// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "../mach/support.hpp"

#include <array>

namespace ilemu::kernel_iokit {

inline constexpr std::uint32_t arm64_map_memory = 2863;
inline constexpr std::uint32_t arm64_unmap_memory = 2864;

struct Arm64MemoryMapRequest {
    std::uint32_t task;
    std::uint32_t type;
    std::uint64_t address;
    std::uint32_t options;
};

inline std::optional<Arm64MemoryMapRequest> decode_arm64_memory_map(
    const KernelSharedState::MachMessage& request, std::uint32_t identifier)
{
    using namespace darwin::mig_wire;
    using mach_support::read_little_word;
    const bool map = identifier == arm64_map_memory;
    const std::span<const std::byte> bytes { request.bytes };
    if (bytes.size() != (map ? 72U : 60U) ||
        (read_little_word(bytes, header_bits_offset) & message_complex_bit) == 0 ||
        read_little_word(bytes, complex_descriptor_count_offset) != 1 ||
        request.port_transfers.size() != 1)
        return std::nullopt;
    const auto& task = request.port_transfers.front();
    if (task.descriptor_offset != complex_descriptor_base ||
        task.right != xnu::ipc::Right::Send)
        return std::nullopt;

    // The packed address and size fields are in/out in the stock ABI. With
    // kIOMapAnywhere the client need not initialize either one.
    const auto address = std::uint64_t { read_little_word(bytes, 52) } |
                         (std::uint64_t { read_little_word(bytes, 56) } << 32U);
    return Arm64MemoryMapRequest {
        task.object, read_little_word(bytes, 48), address,
        map ? read_little_word(bytes, 68) : 0
    };
}

inline std::array<std::uint32_t, 7> arm64_memory_map_reply(
    std::uint64_t address, std::uint64_t size)
{
    return { 0U, 1U, 0U, static_cast<std::uint32_t>(address),
        static_cast<std::uint32_t>(address >> 32U),
        static_cast<std::uint32_t>(size), static_cast<std::uint32_t>(size >> 32U) };
}

} // namespace ilemu::kernel_iokit
