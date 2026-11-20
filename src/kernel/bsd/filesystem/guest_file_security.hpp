// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

// XNU bsd/sys/kauth.h: a kauth_filesec header precedes up to 128 ACEs.

#include "foundation/address_space.hpp"
#include "kernel/darwin_abi.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace ilemu::bsd::file_security {

inline constexpr char attribute_name[] = "com.apple.system.Security";

struct GuestFileSecurity {
    std::vector<std::byte> bytes;
    std::uint32_t error { };

    static constexpr std::uint32_t magic = 0x012cc16dU;
    static constexpr std::size_t identity_offset = 4U;
    static constexpr std::size_t acl_offset = 36U;
    static constexpr std::size_t header_size = 44U;

    [[nodiscard]] static bool contains_aces(std::span<const std::byte> security)
    {
        if (security.size() < header_size)
            return true;
        const auto count = security.subspan(acl_offset, sizeof(std::uint32_t));
        return !std::ranges::all_of(count, [](std::byte byte) { return byte == std::byte { }; }) &&
               !std::ranges::all_of(count, [](std::byte byte) { return byte == std::byte { 0xff }; });
    }

    template<class Memory, class Address>
    [[nodiscard]] static GuestFileSecurity read(const Memory& memory, Address address)
    {
        constexpr std::uint32_t no_acl = std::numeric_limits<std::uint32_t>::max();
        constexpr std::uint32_t maximum_entries = 128U;
        constexpr std::size_t entry_size = 24U;
        std::array<std::byte, header_size> header;
        if (address > std::numeric_limits<Address>::max() - header_size ||
            !memory.copy_out(address, header))
            return { { }, darwin::error::bad_address };
        const auto word = [&header](std::size_t offset) {
            std::uint32_t value = 0;
            for (std::size_t byte = 0; byte < 4U; ++byte)
                value |= std::to_integer<std::uint32_t>(header[offset + byte])
                    << (byte * 8U);
            return value;
        };
        const auto count = word(acl_offset);
        if (word(0U) != magic || (count != no_acl && count > maximum_entries))
            return { { }, darwin::error::invalid_argument };
        const auto size = header_size +
            (count == no_acl ? 0U : count) * entry_size;
        std::vector<std::byte> payload(size);
        std::ranges::copy(header, payload.begin());
        if (size != header_size &&
            !memory.copy_out(static_cast<Address>(address + header_size),
                std::span { payload }.subspan(header_size)))
            return { { }, darwin::error::bad_address };
        return { std::move(payload), 0U };
    }

    [[nodiscard]] static std::optional<std::vector<std::byte>> replace_acl(
        const std::optional<std::vector<std::byte>>& current,
        std::optional<std::vector<std::byte>> replacement)
    {
        std::array<std::byte, acl_offset - identity_offset> identities { };
        if (current && current->size() >= header_size)
            std::copy_n(current->begin() + identity_offset, identities.size(), identities.begin());

        if (replacement && std::ranges::all_of(
                std::span { *replacement }.subspan(acl_offset, 4),
                [](std::byte byte) { return byte == std::byte { 0xff }; })) {
            replacement.reset();
        }
        if (!replacement) {
            if (std::ranges::all_of(identities,
                    [](std::byte byte) { return byte == std::byte { }; }))
                return std::nullopt;
            replacement.emplace(header_size);
            for (std::size_t i = 0; i < 4; ++i)
                (*replacement)[i] = static_cast<std::byte>(magic >> (8U * i));
            std::fill_n(replacement->begin() + acl_offset, 4, std::byte { 0xff });
        }
        // fchmod_extended changes the ACL only. UUIDs belong to the vnode.
        std::ranges::copy(identities, replacement->begin() + identity_offset);
        return replacement;
    }

    [[nodiscard]] static std::uint32_t copy_out(AddressSpace& memory,
        std::uint32_t address, std::uint32_t size_address,
        const std::optional<std::vector<std::byte>>& stored)
    {
        if (address == 0U)
            return 0U;
        if (size_address == 0U)
            return darwin::error::bad_address;
        const auto capacity = memory.read32(size_address);
        if (!capacity)
            return darwin::error::bad_address;
        const auto size = stored ? static_cast<std::uint32_t>(stored->size()) : 0U;
        if (!memory.write32(size_address, size))
            return darwin::error::bad_address;
        if (stored && *capacity >= size && !memory.copy_to_user(address, *stored))
            return darwin::error::bad_address;
        return 0U;
    }

    template<class Memory>
    [[nodiscard]] static std::uint32_t copy_out64(Memory& memory,
        std::uint64_t address, std::uint64_t size_address,
        const std::optional<std::vector<std::byte>>& stored)
    {
        if (address == 0)
            return 0;
        if (!stored)
            return memory.write64(size_address, 0) ? 0U : darwin::error::bad_address;
        const auto capacity = memory.read64(size_address);
        if (!capacity || !memory.write64(size_address, stored->size()))
            return darwin::error::bad_address;
        if (*capacity >= stored->size() && !memory.copy_to_user(address, *stored))
            return darwin::error::bad_address;
        return 0;
    }
};

} // namespace ilemu::bsd::file_security
