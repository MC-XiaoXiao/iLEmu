// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "kernel/kernel_shared_state.hpp"

namespace ilemu::kernel_iokit {

// Registry contract for the built-in panel's integer and luminance controls.
// Native IOHIDDisplay owns brightness curves and session properties.
class BacklightControl {
public:
    [[nodiscard]] static bool matches(std::span<const std::byte> matching);
    static void publish(KernelSharedState::IOKitService& service);
    [[nodiscard]] static std::uint32_t set_properties(KernelSharedState& state,
        KernelSharedState::IOKitService& service,
        std::span<const std::byte> data);
};

} // namespace ilemu::kernel_iokit
