// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Recognize the ARM32 EAGL context and dispatch-table calling
// convention.

#include "graphics/eagl_dispatch_profile.hpp"

#include <array>
#include <bit>
#include <limits>

namespace ilemu {
namespace {
    std::uint32_t thumb_modified_immediate(std::uint32_t imm12)
    {
        const auto byte = imm12 & 0xffU;
        switch (imm12 >> 8U) {
        case 0: return byte;
        case 1: return (byte << 16U) | byte;
        case 2: return (byte << 24U) | (byte << 8U);
        case 3: return byte * 0x01010101U;
        default:
            return std::rotr(0x80U | (imm12 & 0x7fU),
                static_cast<int>((imm12 >> 7U) & 31U));
        }
    }
}

std::optional<EaglContextFirstArm32Profile>
EaglContextFirstArm32Profile::from_dispatch_bytes(std::uint32_t bytes)
{
    if (bytes == 0xe24U || bytes == 0xe48U || bytes == 0x102cU)
        return EaglContextFirstArm32Profile { bytes };
    return std::nullopt;
}

std::optional<std::uint32_t> EaglContextFirstArm32Profile::client_api(
    std::uint32_t flags) const
{
    const bool extended_api = dispatch_bytes_ == 0x102cU;
    const auto api_flags = flags & (extended_api ? 0x78U : 0x0cU);
    if (api_flags == (extended_api ? 0x10U : 0x04U))
        return 1U;
    if (api_flags == (extended_api ? 0x20U : 0x08U))
        return 2U;
    if (extended_api && api_flags == 0x40U)
        return 3U;
    return std::nullopt;
}

std::optional<std::uint32_t> EaglContextFirstArm32Profile::dispatch_slot(
    std::span<const std::byte> code) const
{
    const auto halfword = [&](std::size_t offset) {
        return std::to_integer<std::uint32_t>(code[offset]) |
               (std::to_integer<std::uint32_t>(code[offset + 1U]) << 8U);
    };
    std::array<bool, 16> private_context { };
    std::array<std::optional<std::uint32_t>, 16> function_offsets { };
    std::array<std::optional<std::uint32_t>, 16> immediates { };
    std::optional<std::uint32_t> tls_register;
    const auto write_immediate = [&](std::uint32_t rd, std::uint32_t value) {
        private_context[rd] = false;
        function_offsets[rd].reset();
        immediates[rd] = value;
    };
    bool passes_context = false;
    for (std::size_t offset = 0; offset + 2U <= code.size();) {
        const auto first = halfword(offset);
        const bool wide = (first & 0xf800U) >= 0xe800U;
        if (wide && offset + 4U > code.size())
            return std::nullopt;
        const auto second = wide ? halfword(offset + 2U) : 0U;
        // Follow the non-null context path. Some wrappers use ITT EQ to
        // return zero in r0, which still holds the private context on the
        // path that reaches the dispatch load.
        if (private_context[0] && first == 0xbf04U &&
            offset + 6U <= code.size() && halfword(offset + 2U) == 0x2000U &&
            halfword(offset + 4U) == 0x4770U) {
            offset += 6U;
            continue;
        }
        std::optional<std::uint32_t> base;
        std::uint32_t destination { };
        std::uint32_t immediate { };
        if (wide && first == 0xee1dU && (second & 0x0fffU) == 0x0f70U) {
            tls_register = second >> 12U; // MRC p15, 0, Rt, c13, c0, 3
            private_context[*tls_register] = false;
            function_offsets[*tls_register].reset();
            immediates[*tls_register].reset();
        } else if ((first & 0xf800U) == 0x2000U) { // MOVS
            write_immediate((first >> 8U) & 7U, first & 0xffU);
        } else if ((second & 0x8000U) == 0U &&
                   ((first & 0xfbf0U) == 0xf240U ||
                       (first & 0xfbefU) == 0xf04fU)) {
            const auto imm12 = (((first >> 10U) & 1U) << 11U) |
                               (((second >> 12U) & 7U) << 8U) | (second & 0xffU);
            const auto value = (first & 0xfbf0U) == 0xf240U
                ? ((first & 15U) << 12U) | imm12 // MOVW
                : thumb_modified_immediate(imm12); // MOV{S}.W
            write_immediate((second >> 8U) & 15U, value);
        } else if ((first & 0xfe00U) == 0x5800U ||
                   ((first & 0xfff0U) == 0xf850U && (second & 0x0fc0U) == 0U)) {
            // Large tables need a register offset. Read both operands before
            // overwriting Rt, which is often also the index register.
            auto rn = wide ? first & 15U : (first >> 3U) & 7U;
            auto rm = wide ? second & 15U : (first >> 6U) & 7U;
            if (!wide && private_context[rm])
                std::swap(rn, rm);
            const auto shift = wide ? (second >> 4U) & 3U : 0U;
            destination = wide ? second >> 12U : first & 7U;
            base = rn;
            if (private_context[rn] && immediates[rm] &&
                *immediates[rm] <= (std::numeric_limits<std::uint32_t>::max() >> shift))
                immediate = *immediates[rm] << shift;
        } else if (!wide && (first & 0xf800U) == 0x6800U) {
            base = (first >> 3U) & 7U;
            destination = first & 7U;
            immediate = ((first >> 6U) & 31U) * 4U;
        } else if (wide && (first & 0xfff0U) == 0xf8d0U) {
            base = first & 15U;
            destination = second >> 12U;
            immediate = second & 0xfffU;
        } else if (!wide && (first & 0xff00U) == 0x4600U) {
            // Some wrappers load the dispatch pointer into LR, then move it
            // to IP before restoring LR and tail-calling. Track register
            // copies instead of requiring BX to use the original LDR target.
            const auto source = (first >> 3U) & 15U;
            destination = (first & 7U) | ((first >> 4U) & 8U);
            function_offsets[destination] = function_offsets[source];
            private_context[destination] = private_context[source];
            immediates[destination] = immediates[source];
        } else if (!wide && (first & 0xff07U) == 0x4700U) {
            const auto target = (first >> 3U) & 15U;
            if (passes_context && function_offsets[target])
                return (*function_offsets[target] - front_dispatch_offset) / 4U;
            // Leaf wrappers tail-call the driver with BX; their earlier
            // conditional BX LR handles a missing current context.
            if (target != 14U || (first & 0x80U) != 0U)
                return std::nullopt;
        }
        if (!tls_register && (offset >= 24U || first == 0x4770U ||
                (first & 0xff00U) == 0xbd00U ||
                (!wide && (first & 0xf800U) == 0xe000U)))
            return std::nullopt;
        if (base) {
            const bool from_private = private_context[*base];
            function_offsets[destination].reset();
            immediates[destination].reset();
            private_context[destination] = tls_register == base && immediate == 0x78U;
            if (from_private) {
                if (destination == 0U && immediate == context_offset)
                    passes_context = true;
                else if (immediate >= front_dispatch_offset &&
                         immediate - front_dispatch_offset < dispatch_bytes_ &&
                         (immediate & 3U) == 0U)
                    function_offsets[destination] = immediate;
            }
        }
        offset += wide ? 4U : 2U;
    }
    return std::nullopt;
}

} // namespace ilemu
