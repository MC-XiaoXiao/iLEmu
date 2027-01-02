/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "foundation/darwin_version.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

namespace ilemu {
class PlatformTrustCache;
}

namespace ilemu::bsd::sandbox {

enum class Decision { Allow, Deny, Unavailable };

struct Request {
    std::string_view operation;
    std::optional<std::string_view> guest_path { };
    // Includes the vnode type bits when known.
    std::optional<std::uint16_t> file_mode { };
    bool known_missing_vnode { };
    std::optional<std::string_view> global_name { };
    std::optional<std::string_view> user_client_class { };
    std::optional<bool> signal_self { };
    std::optional<std::string_view> information_type { };
    std::optional<std::string_view> posix_ipc_name { };
    std::optional<std::string_view> extension_class { };
    std::optional<std::string_view> local_name { };
    std::optional<std::string_view> preference_domain { };
    std::optional<std::string_view> network_control_name { };
};

class SeatbeltProfile {
public:
    // Decode an individual policy with the operation table for its ABI.
    [[nodiscard]] static std::shared_ptr<const SeatbeltProfile> decode_individual(
        std::span<const std::byte> bytes, std::span<const std::string_view> operations,
        std::span<const std::byte> entitlements = {});

    [[nodiscard]] Decision decide(const Request& request) const;
    [[nodiscard]] std::string_view firmware_signing_identifier() const
    {
        return firmware_signing_identifier_;
    }

private:
    friend std::shared_ptr<const SeatbeltProfile> load_firmware_profile(
        const std::filesystem::path&, const PlatformTrustCache&, std::string_view, DarwinVersion,
        std::span<const std::byte>, std::span<const std::byte>);
    struct Policy;
    explicit SeatbeltProfile(std::shared_ptr<const Policy> policy,
        std::string_view firmware_signing_identifier = { });
    std::shared_ptr<const Policy> policy_;
    std::string_view firmware_signing_identifier_;
};

} // namespace ilemu::bsd::sandbox
