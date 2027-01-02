// SPDX-License-Identifier: GPL-3.0-or-later
//
// Expose the emulated hardware audio-route state to guest CoreMedia
// sessions.

#pragma once

#include "foundation/camera_input.hpp"
#include <optional>

namespace ilemu {

class UserlandHleRegistry;

// CoreMedia asks its session manager for the current hardware audio route
// while MediaToolbox brings up the remote player service. The emulated device
// has no physical route, so this adapter returns the firmware's supported
// empty-route result and leaves all other media logic in the guest.
class CoreMediaHle {
public:
    using CameraSource = std::function<std::optional<CameraPreview>(
        std::uint32_t, unsigned, unsigned)>;
    explicit CoreMediaHle(UserlandHleRegistry& registry, CameraSource = { });

private:
    static void copy_device_route_for_audio_category(
        class UserlandHleCall& call);
};

} // namespace ilemu
