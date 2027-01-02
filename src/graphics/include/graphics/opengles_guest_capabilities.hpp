// SPDX-License-Identifier: GPL-3.0-or-later
//
// Resolve guest GPU capabilities without exposing host renderer
// identity.

#pragma once

#include "graphics/gles_pixel_unpack.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace ilemu {

class UserlandHleCall;

enum class EaglContextAbi {
    HostManagedPublicAbi,
    FirmwareMacroDispatch,
};

[[nodiscard]] EaglContextAbi detect_eagl_context_abi(
    const UserlandHleCall& call);

enum class OpenGlesGuestCapabilitySet {
    MbxLiteLegacy,
    MbxLiteFramebufferObjects,
    Sgx535,
    Sgx535FramebufferObjects,
    Sgx543,
    PowerVrG6430,
};

// Guest-visible capabilities of the firmware GPU driver. Host renderer names
// and limits never cross this boundary: UIKit and QuartzCore use these values
// to select paths supported by the emulated device.
struct OpenGlesGuestCapabilities {
    std::string_view name;
    std::string_view vendor;
    std::string_view renderer;
    std::string_view version;
    std::string_view extensions;
    std::uint32_t maximum_texture_dimension;
    std::uint32_t maximum_viewport_dimension;
    std::uint32_t texture_units { 2 };
    std::uint32_t maximum_texture_anisotropy { };
};

[[nodiscard]] const OpenGlesGuestCapabilities& open_gles_guest_capabilities(
    OpenGlesGuestCapabilitySet kind);

[[nodiscard]] OpenGlesGuestCapabilitySet open_gles_framebuffer_capabilities(
    OpenGlesGuestCapabilitySet kind);

[[nodiscard]] GlesClientBitmapProfile open_gles_client_bitmap_profile(
    OpenGlesGuestCapabilitySet kind);

// Shader capabilities follow the context API, not the firmware or host GPU.
[[nodiscard]] std::string open_gles_extensions(
    OpenGlesGuestCapabilitySet kind, std::uint32_t client_api);

} // namespace ilemu
