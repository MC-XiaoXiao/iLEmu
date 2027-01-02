/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "guest_file_security.hpp"

#include <cstring>

namespace ilemu::bsd::file_security {

// Darwin kauth_ace entries use a network-order numeric suffix for the
// compatibility UUIDs, but native-endian flags and vnode rights.
struct VnodeAcl {
    static constexpr std::uint32_t read_data = 1U << 1;
    static constexpr std::uint32_t write_data = 1U << 2;
    static constexpr std::uint32_t execute = 1U << 3;
    static constexpr std::uint32_t add_subdirectory = 1U << 5;
    static constexpr std::uint32_t delete_child = 1U << 6;
    static constexpr std::uint32_t read_xattr = 1U << 9;
    static constexpr std::uint32_t write_xattr = 1U << 10;

    static constexpr std::uint32_t permit = 1;
    static constexpr std::uint32_t inherited = 1U << 4;
    static constexpr std::uint32_t file_inherit = 1U << 5;
    static constexpr std::uint32_t directory_inherit = 1U << 6;
    static constexpr std::uint32_t limit_inherit = 1U << 7;
    static constexpr std::uint32_t only_inherit = 1U << 8;
    static constexpr std::uint32_t controls =
        file_inherit | directory_inherit | limit_inherit | only_inherit;

    struct Entry {
        std::array<std::uint8_t, 12> prefix;
        std::array<std::uint8_t, 4> suffix;
        std::uint32_t flags;
        std::uint32_t rights;

        std::uint32_t id() const
        {
            std::uint32_t value = 0;
            for (auto byte : suffix)
                value = (value << 8U) | byte;
            return value;
        }
    };
    static_assert(sizeof(Entry) == 24);

    static constexpr std::array<std::uint8_t, 12> user { 0xff, 0xff, 0xee, 0xee,
        0xdd, 0xdd, 0xcc, 0xcc, 0xbb, 0xbb, 0xaa, 0xaa };
    static constexpr std::array<std::uint8_t, 12> group { 0xab, 0xcd, 0xef,
        0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef, 0xab, 0xcd, 0xef };

    // Permit-only lists extend POSIX access. Never silently accept a deny
    // entry or an unknown principal as an ineffective permission change.
    template <class Visit>
    static bool visit_grants(std::span<const std::byte> security, Visit visit)
    {
        if (security.size() < GuestFileSecurity::header_size)
            return false;
        std::uint32_t magic, count;
        std::memcpy(&magic, security.data(), sizeof(magic));
        std::memcpy(&count, security.data() + GuestFileSecurity::acl_offset,
            sizeof(count));
        if (magic != GuestFileSecurity::magic)
            return false;
        auto entries = security.subspan(GuestFileSecurity::header_size);
        if (count == UINT32_MAX)
            return entries.empty();
        if (count > 128 || entries.size() != count * sizeof(Entry))
            return false;
        while (!entries.empty()) {
            Entry entry;
            std::memcpy(&entry, entries.data(), sizeof(entry));
            if ((entry.flags & ~(controls | inherited)) != permit ||
                (entry.prefix != user && entry.prefix != group))
                return false;
            visit(entry);
            entries = entries.subspan(sizeof(entry));
        }
        return true;
    }

    template <class InGroup>
    static bool grants(std::span<const std::byte> security, std::uint32_t uid,
        InGroup in_group, std::uint32_t requested)
    {
        const bool valid = visit_grants(security, [&](const Entry& entry) {
            if (!(entry.flags & only_inherit) &&
                (entry.prefix == user ? entry.id() == uid
                                      : in_group(entry.id())))
                requested &= ~entry.rights;
        });
        return valid && !requested;
    }

    static std::optional<std::vector<std::byte>> inherit(
        std::span<const std::byte> parent, bool directory)
    {
        std::vector<std::byte> result;
        std::uint32_t count = 0;
        const bool valid = visit_grants(parent, [&](Entry entry) {
            if (!(entry.flags & (directory ? directory_inherit : file_inherit)))
                return;
            entry.flags |= inherited;
            entry.flags &= ~only_inherit;
            if (!directory || (entry.flags & limit_inherit))
                entry.flags &= ~controls;
            if (!count)
                result.resize(GuestFileSecurity::header_size);
            const auto bytes = std::as_bytes(std::span { &entry, 1 });
            result.insert(result.end(), bytes.begin(), bytes.end());
            ++count;
        });
        if (!valid || !count)
            return std::nullopt;
        // Neither the parent's owner/group UUIDs nor its ACL flags propagate.
        std::memcpy(
            result.data(), &GuestFileSecurity::magic, sizeof(std::uint32_t));
        std::memcpy(result.data() + GuestFileSecurity::acl_offset, &count,
            sizeof(count));
        return result;
    }
};

} // namespace ilemu::bsd::file_security
