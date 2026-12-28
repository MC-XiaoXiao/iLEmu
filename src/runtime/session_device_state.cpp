// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "session_device_state.hpp"

#include "foundation/output.hpp"

#include <string>

namespace ilemu::runtime_detail {
namespace {

    std::string_view activation_name(LockdownActivation activation)
    {
        switch (activation) {
        case LockdownActivation::Activated:
            return "activated";
        case LockdownActivation::Unactivated:
            return "unactivated";
        case LockdownActivation::Preserve:
            return "preserve";
        }
        return "preserve";
    }

} // namespace

SessionDeviceState configure_session_device_state(
    const std::filesystem::path& rootfs, LockdownActivation activation,
    ArmArchitectureVersion architecture, const FirmwareActivation& firmware,
    DeviceIdentity& identity, Output& output)
{
    SessionDeviceState state { activation,
        detect_lockdown_capabilities(rootfs, architecture),
        activation == LockdownActivation::Preserve
            ? std::optional<bool> { }
            : std::optional<bool> {
                  activation == LockdownActivation::Activated } };
    const auto result =
        apply_lockdown_state(rootfs, activation, state.lockdown_capabilities);
    output.line("[device-state] activation=" +
                std::string { activation_name(activation) } +
                " path=" + result.path.string() + " changed=" +
                std::to_string(result.changed) + " registration-profile=" +
                std::to_string(state.lockdown_capabilities.registration_state) +
                " brick-profile=" +
                std::to_string(state.lockdown_capabilities.brick_state));
    firmware.apply(identity, state.activation_override.value_or(false));
    return state;
}

void persist_session_device_state(const std::filesystem::path& rootfs,
    const SessionDeviceState& state, Output& output)
{
    if (state.activation == LockdownActivation::Preserve)
        return;
    // Native lockdownd can publish a runtime decision during boot. Reapply the
    // explicit simulator configuration after retirement, without racing it.
    const auto result = apply_lockdown_state(
        rootfs, state.activation, state.lockdown_capabilities);
    output.line("[device-state] shutdown-reapply=" +
                std::string { activation_name(state.activation) } +
                " path=" + result.path.string() +
                " changed=" + std::to_string(result.changed));
}

} // namespace ilemu::runtime_detail
