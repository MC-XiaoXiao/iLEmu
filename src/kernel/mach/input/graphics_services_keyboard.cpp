// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "kernel/graphics_services_keyboard.hpp"
#include "foundation/macho.hpp"
#include "kernel/graphics_services_input_abi.hpp"

#include <bit>
#include <cstdint>

namespace ilemu {
std::optional<std::vector<GraphicsServicesKeyboard::Payload>>
GraphicsServicesKeyboard::encode(
    std::string_view utf8, KeyboardWireProfile profile)
{
    // Bound one host submission before conversion/allocation. A malformed
    // submission is rejected atomically, never partially typed.
    if (profile == KeyboardWireProfile::Unavailable || utf8.empty() ||
        utf8.size() > 64U * 1024U)
        return std::nullopt;
    std::vector<Payload> result;
    while (!utf8.empty()) {
        const auto first = static_cast<unsigned char>(utf8.front());
        const auto width = std::countl_one(first);
        if (width == 1 || width > 4 || static_cast<std::size_t>(width) > utf8.size())
            return std::nullopt;
        std::uint32_t scalar = first & (0x7fU >> width);
        for (int i = 1; i < width; ++i) {
            const auto next = static_cast<unsigned char>(utf8[static_cast<std::size_t>(i)]);
            if ((next & 0xc0U) != 0x80U)
                return std::nullopt;
            scalar = (scalar << 6) | (next & 0x3fU);
        }
        utf8.remove_prefix(width ? static_cast<std::size_t>(width) : 1U);
        // Reject NUL, overlong encodings and non-scalar values before
        // constructing a surrogate pair for the two-unit wire profiles.
        constexpr std::uint32_t minimum[] { 1, 0, 0x80, 0x800, 0x10000 };
        if (scalar < minimum[width] || scalar > 0x10ffff ||
            (scalar >= 0xd800 && scalar <= 0xdfff))
            return std::nullopt;
        std::uint16_t text[2] { static_cast<std::uint16_t>(scalar), 0 };
        std::uint16_t count = 1;
        if (scalar >= 0x10000) {
            scalar -= 0x10000;
            text[0] = static_cast<std::uint16_t>(0xd800U + (scalar >> 10));
            text[1] = static_cast<std::uint16_t>(0xdc00U + (scalar & 0x3ffU));
            count = 2;
        }
        const auto flags_at_158 =
            profile == KeyboardWireProfile::Utf16ExtendedFlagsAt158;
        const auto extended = flags_at_158 ||
                              profile == KeyboardWireProfile::Utf16Extended;
        Payload info(extended ? 162U : 10U, std::byte { 0 });
        const auto half = [&info](std::size_t at, std::uint16_t value) {
            info[at] = static_cast<std::byte>(value);
            info[at + 1U] = static_cast<std::byte>(value >> 8U);
        };
        if (!extended) {
            // Scalar key records carry one UTF16 unit per event. Keep a
            // surrogate pair adjacent; firmware owns decoding/editing.
            for (std::size_t i = 0; i < count; ++i) {
                half(0U, text[i]);
                half(2U, text[i]);
                half(4U, text[i]);
                result.push_back(info);
            }
            continue;
        }
        half(8U, count);
        half(58U, count);
        for (std::size_t i = 0; i < count; ++i) {
            half(10U + i * 2U, text[i]);
            half(60U + i * 2U, text[i]);
        }
        // The host has already committed its IME composition.
        half(flags_at_158 ? 158U : 154U, 4U);
        result.push_back(std::move(info));
    }
    return result;
}
KeyboardWireProfile GraphicsServicesKeyboard::detect(const MachOImage& image)
{
    const auto size = GraphicsServicesInputAbi::detect_record_size(image);
    if (!image.find_symbol("_GSEventCopyCharacters"))
        return KeyboardWireProfile::Unavailable;
    if (size == 48U)
        return KeyboardWireProfile::ScalarCompact;
    if (size != 52U)
        return KeyboardWireProfile::Unavailable;
    if (!image.find_symbol("_GSEventSetCharacters"))
        return KeyboardWireProfile::ScalarExtended;
    if (const auto* accessor =
            image.find_symbol("_GSEventIsKeyShouldSkipCandidateSelection");
        accessor && accessor->thumb_definition()) {
        const auto address = accessor->value & ~1U;
        // LDRH.W r0, [r0, #0xda] reads the flags after the 8-byte
        // CFRuntime base and the 52-byte event record.
        if (image.read_vm_u16(address) == 0xf8b0U &&
            image.read_vm_u16(address + 2U) == 0x00daU) {
            return KeyboardWireProfile::Utf16ExtendedFlagsAt158;
        }
    }
    return KeyboardWireProfile::Utf16Extended;
}
} // namespace ilemu
