// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "device_state/firmware_activation.hpp"
#include "device_state/lockdown_state.hpp"

#include <memory>

namespace ilemu {
class KeyStore;
class Output;

namespace runtime_detail {

    [[nodiscard]] std::shared_ptr<KeyStore> open_session_key_store(
        const std::filesystem::path& rootfs);

    struct SessionDeviceState {
        LockdownActivation activation;
        LockdownCapabilities lockdown_capabilities;
        std::optional<bool> activation_override;
    };

    // Configure only this virtual device's writable state and session identity.
    // The firmware's public queries may consume this state; no activation
    // transaction or signed activation record is created here.
    [[nodiscard]] SessionDeviceState configure_session_device_state(
        const std::filesystem::path& rootfs, LockdownActivation activation,
        ArmArchitectureVersion architecture, const FirmwareActivation& firmware,
        DeviceIdentity& identity, Output& output);

    // Call after all guest runtimes have retired. Preserve never rewrites
    // state.
    void persist_session_device_state(const std::filesystem::path& rootfs,
        const SessionDeviceState& state, Output& output);

} // namespace runtime_detail
} // namespace ilemu
