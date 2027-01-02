// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace ilemu {

class AddressSpace;

// Identify the complete guest implementation, including any inline constants.
// Instruction-fetch overlays leave the bytes observed by read_bytes intact.
struct FirmwareRoutine {
    std::size_t size;
    std::array<std::uint8_t, 32> digest;

    [[nodiscard]] bool matches(std::span<const std::byte> bytes) const;
    [[nodiscard]] bool matches(AddressSpace& memory, std::uint32_t entry) const;
};

} // namespace ilemu
