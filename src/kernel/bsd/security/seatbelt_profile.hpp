/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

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
    std::optional<std::uint16_t> file_mode { };
    bool known_missing_vnode { };
    std::optional<std::string_view> global_name { };
    std::optional<std::string_view> user_client_class { };
    std::optional<bool> signal_self { };
    std::optional<std::string_view> information_type { };
    std::optional<std::string_view> posix_ipc_name { };
    std::optional<std::string_view> extension_class { };
};

class SeatbeltProfile {
public:
    // Decode the individual policy format used by 11A470a. Operation
    // names come from the matching firmware's Seatbelt tables.
    [[nodiscard]] static std::shared_ptr<const SeatbeltProfile> decode_ios7(
        std::span<const std::byte> bytes, std::span<const std::string_view> operations);

    [[nodiscard]] Decision decide(const Request& request) const;
    [[nodiscard]] std::string_view firmware_signing_identifier() const
    {
        return firmware_signing_identifier_;
    }

private:
    friend std::shared_ptr<const SeatbeltProfile> load_ios7_named_profile(
        const std::filesystem::path&, const PlatformTrustCache&, std::string_view);
    struct Policy;
    explicit SeatbeltProfile(std::shared_ptr<const Policy> policy,
        std::string_view firmware_signing_identifier = { });
    std::shared_ptr<const Policy> policy_;
    std::string_view firmware_signing_identifier_;
};

} // namespace ilemu::bsd::sandbox
