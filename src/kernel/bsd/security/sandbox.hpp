// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Declare guest sandbox query results and dispatch interfaces.

#pragma once

#include "seatbelt_profile.hpp"
#include "foundation/darwin_version.hpp"
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>

namespace ilemu {

class AddressSpace;
class AddressSpace64;
class PlatformTrustCache;
struct KernelSharedState;

namespace bsd::sandbox {

enum class CallResult {
    Unsupported,
    Success,
    BadAddress,
    InvalidArgument,
    NoMemory,
};

[[nodiscard]] CallResult dispatch(AddressSpace& memory, DarwinVersion version,
    std::uint32_t operation, std::uint32_t argument, bool lane = false);

inline constexpr std::uint32_t check_operation = 2U;
inline constexpr std::size_t ios7_daemon_profile_size = 1482;
inline constexpr std::uint32_t compiled_profile_operation = 0U;
inline constexpr std::uint32_t named_profile_operation = 1U;
inline constexpr std::uint32_t container_path_operation = 4U;
inline constexpr std::uint32_t issue_extension_operation = 5U;
inline constexpr std::uint32_t consume_extension_operation = 6U;
inline constexpr std::uint32_t release_extension_operation = 7U;
inline constexpr std::uint32_t register_container_operation = 13U;

using AuditToken = std::array<std::uint32_t, 8>;

enum class Enforcement : std::uint32_t {
    Vfs = 1U << 0U,
    Network = 1U << 1U,
    MachAndIpc = 1U << 2U,
    Iokit = 1U << 3U,
    Process = 1U << 4U,
    System = 1U << 5U,
    VerifiedExecution = 1U << 6U,
};

[[nodiscard]] bool is_preferences_manager_locked(const KernelSharedState& state, std::uint32_t pid);
[[nodiscard]] bool use_compatibility_provider(DarwinVersion version,
    const std::filesystem::path& rootfs);
void configure_arm64_enforcement_locked(KernelSharedState& state);

[[nodiscard]] std::uint32_t enforce_locked(const KernelSharedState& state,
    std::uint32_t subject, const Request& request);
[[nodiscard]] std::uint32_t enforce(KernelSharedState& state,
    std::uint32_t subject, const Request& request);
[[nodiscard]] std::shared_ptr<const SeatbeltProfile> active_profile(
    KernelSharedState& state, std::uint32_t subject);
[[nodiscard]] std::uint32_t evaluate(
    const std::shared_ptr<const SeatbeltProfile>& profile, const Request& request);

using FilePathQuery = std::function<std::uint32_t(
    const std::shared_ptr<const SeatbeltProfile>&, std::string_view,
    std::string_view)>;
[[nodiscard]] std::uint32_t check_arm64(AddressSpace64& memory,
    KernelSharedState& state, std::uint32_t caller, std::uint64_t argument,
    std::span<const AuditToken> authenticated_senders = { },
    const FilePathQuery& check_file_path = { }, const std::filesystem::path& rootfs = {});
[[nodiscard]] std::uint32_t container_path_arm64(AddressSpace64& memory,
    KernelSharedState& state, std::uint32_t caller, std::uint64_t argument);
[[nodiscard]] std::uint32_t install_compiled_arm64(AddressSpace64& memory,
    KernelSharedState& state, std::uint32_t caller, std::uint64_t argument,
    const std::filesystem::path& rootfs);
[[nodiscard]] std::uint32_t install_named_arm64(AddressSpace64& memory,
    KernelSharedState& state, std::uint32_t caller, std::uint64_t argument,
    const std::filesystem::path& rootfs, std::string_view* installed_name = nullptr);
struct FirmwareProfileIdentity {
    std::string_view name;
    std::string_view signing_identifier;
};

[[nodiscard]] const FirmwareProfileIdentity* ios7_compiled_profile(
    std::span<const std::byte> declaration);
[[nodiscard]] const FirmwareProfileIdentity* named_profile_identity(std::string_view name);
[[nodiscard]] std::shared_ptr<const SeatbeltProfile> load_firmware_profile(
    const std::filesystem::path& rootfs, const PlatformTrustCache& trust,
    std::string_view name, DarwinVersion version,
    std::span<const std::byte> declaration = {});

} // namespace bsd::sandbox
} // namespace ilemu
