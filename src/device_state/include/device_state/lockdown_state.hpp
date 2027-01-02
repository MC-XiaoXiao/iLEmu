// SPDX-License-Identifier: GPL-3.0-or-later
//
// Read and update the configured guest Lockdown activation state.

#pragma once

#include <filesystem>
#include <optional>
#include <string_view>

#include "foundation/arm_cpu_model.hpp"

namespace ilemu {

enum class LockdownActivation {
    Preserve,
    Activated,
    Unactivated,
};

struct LockdownCapabilities {
    bool registration_state { true };
    bool brick_state { };
};

// An explicit virtual-device public read model shared by a boot's processes.
// Empty means the firmware owns the result. This is not a credential or an
// authorization decision for native device operations.
struct LockdownPublicModel {
    std::optional<bool> activated;
    LockdownCapabilities capabilities;
};

struct LockdownStateUpdate {
    std::filesystem::path path;
    bool changed { };
};

[[nodiscard]] std::optional<LockdownActivation> parse_lockdown_activation(
    std::string_view value);

// Select the Lockdown state contract from symbols imported by the firmware.
// This models API capabilities rather than product or build-version names.
[[nodiscard]] LockdownCapabilities detect_lockdown_capabilities(
    const std::filesystem::path& rootfs,
    ArmArchitectureVersion architecture = ArmArchitectureVersion::Armv6K);

// data_ark.plist belongs to the simulated device's writable /var state, not
// the source firmware image. Seeding it models an already activated or factory
// device without emulating a baseband activation transaction.
[[nodiscard]] LockdownStateUpdate apply_lockdown_state(
    const std::filesystem::path& rootfs, LockdownActivation activation,
    const LockdownCapabilities& profile);

} // namespace ilemu
