// SPDX-License-Identifier: GPL-3.0-or-later
//
// Recognize the guest ARM32 prime-field context used by modular
// arithmetic.

#pragma once

#include <cstdint>
#include <optional>

namespace ilemu {

class AddressSpace;

struct PrimeFieldLayout {
    std::uint32_t modulus_offset;

    // Recognize compact and options-bearing ARM32 headers by their standard
    // reduction callback. Nonzero options and specialized reductions retain
    // firmware execution.
    [[nodiscard]] static std::optional<PrimeFieldLayout> resolve(
        const AddressSpace& memory, std::uint32_t context,
        std::uint32_t standard_reduction);
};

} // namespace ilemu
