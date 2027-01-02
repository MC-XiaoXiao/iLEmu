/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "sandbox.hpp"

#include <optional>
#include <string>

namespace ilemu::bsd::sandbox {

struct FileExtensionIssue {
    AuditToken issuer;
    std::uint64_t issuer_incarnation;
    std::string_view issuer_signing_identifier;
    std::string_view extension_class;
    std::string_view guest_path;
    std::uint32_t mount_device;
    std::uint32_t catalog_id;
    std::uint32_t permanent_id;
    std::uint32_t vnode_type;
    std::array<std::uint64_t, 2> host_vnode_identity;
    std::uint32_t host_change_seconds;
    std::uint32_t host_change_nanoseconds;
};

// This key serves one emulated kernel session. Issuance holds no kernel-side
// reference to the reply and never installs authority in a process label.
class Arm64FileExtensionIssuer {
public:
    static std::unique_ptr<Arm64FileExtensionIssuer> create();
    ~Arm64FileExtensionIssuer();
    Arm64FileExtensionIssuer(const Arm64FileExtensionIssuer&) = delete;
    Arm64FileExtensionIssuer& operator=(const Arm64FileExtensionIssuer&) = delete;

    [[nodiscard]] std::optional<std::string> issue(const FileExtensionIssue& claims) const;
    [[nodiscard]] bool matches(std::string_view record,
        const FileExtensionIssue& claims) const;

private:
    Arm64FileExtensionIssuer() = default;
    [[nodiscard]] std::optional<std::string> seal(const FileExtensionIssue& claims,
        std::span<const std::byte, 16> nonce) const;
    std::array<std::byte, 32> key_ { };
};

} // namespace ilemu::bsd::sandbox
