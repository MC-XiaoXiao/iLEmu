// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Resolve guest GPU capabilities without exposing host renderer
// identity.

#include "graphics/opengles_guest_capabilities.hpp"

#include "foundation/userland_hle.hpp"

namespace ilemu {
namespace {

    constexpr std::string_view common_vendor { "Imagination Technologies" };
    constexpr std::string_view common_renderer {
        "PowerVR MBXLite with VGPLite"
    };
    constexpr std::string_view common_version { "OpenGL ES-CM 1.1" };
    constexpr std::string_view sgx535_renderer { "PowerVR SGX 535" };
    constexpr std::string_view sgx535_version {
        "OpenGL ES-CM 1.1 IMGSGX535-31.4"
    };
    // Use the extension's minimum guest limit independently of the host GPU.
    constexpr std::uint32_t texture_anisotropy_limit = 2;

    constexpr OpenGlesGuestCapabilities legacy_mbx_lite {
        "mbx-lite-legacy",
        common_vendor,
        common_renderer,
        common_version,
        "GL_APPLE_client_storage GL_APPLE_texture_rectangle "
        "GL_IMG_read_format GL_IMG_texture_compression_pvrtc "
        "GL_IMG_texture_env_enhanced_fixed_function "
        "GL_IMG_texture_format_BGRA8888 GL_IMG_texture_stream "
        "GL_IMG_user_clip_planes GL_IMG_vertex_program "
        "GL_OES_byte_coordinates GL_OES_compressed_paletted_texture "
        "GL_OES_draw_texture GL_OES_fixed_point GL_OES_matrix_palette "
        "GL_OES_point_size_array GL_OES_point_sprite GL_OES_query_matrix "
        "GL_OES_read_format GL_OES_single_precision",
        2048,
        2048,
    };

    constexpr OpenGlesGuestCapabilities framebuffer_object_mbx_lite {
        "mbx-lite-framebuffer-object",
        common_vendor,
        common_renderer,
        common_version,
        "GL_EXT_texture_filter_anisotropic GL_EXT_texture_lod_bias "
        "GL_IMG_read_format GL_IMG_texture_compression_pvrtc "
        "GL_IMG_texture_format_BGRA8888 GL_OES_blend_subtract "
        "GL_OES_compressed_paletted_texture GL_OES_depth24 "
        "GL_OES_draw_texture GL_OES_framebuffer_object GL_OES_mapbuffer "
        "GL_OES_matrix_palette GL_OES_point_size_array GL_OES_point_sprite "
        "GL_OES_read_format GL_OES_rgb8_rgba8 "
        "GL_OES_texture_mirrored_repeat GL_APPLE_client_storage "
        "GL_APPLE_core_surface_texture GL_APPLE_texture_rectangle",
        2048,
        2048,
        2,
        texture_anisotropy_limit,
    };

    // The profile supplies the ES 1 version. ES 2 contexts select their
    // programmable version and extensions at query time.
    constexpr OpenGlesGuestCapabilities sgx535 {
        "sgx535-fixed-function",
        common_vendor,
        sgx535_renderer,
        sgx535_version,
        "GL_EXT_texture_filter_anisotropic GL_EXT_texture_lod_bias "
        "GL_IMG_read_format GL_IMG_texture_compression_pvrtc "
        "GL_APPLE_texture_format_BGRA8888 GL_IMG_texture_format_BGRA8888 "
        "GL_OES_blend_subtract "
        "GL_OES_compressed_paletted_texture GL_OES_depth24 "
        "GL_OES_draw_texture GL_OES_framebuffer_object GL_OES_mapbuffer "
        "GL_OES_matrix_palette GL_OES_point_size_array GL_OES_point_sprite "
        "GL_OES_read_format GL_OES_rgb8_rgba8 "
        "GL_OES_texture_mirrored_repeat GL_APPLE_client_storage "
        "GL_APPLE_core_surface_texture GL_APPLE_texture_rectangle",
        2048,
        2048,
        2,
        texture_anisotropy_limit,
    };

    constexpr OpenGlesGuestCapabilities sgx535_framebuffer_objects {
        "sgx535-framebuffer-object",
        common_vendor,
        sgx535_renderer,
        sgx535_version,
        sgx535.extensions,
        sgx535.maximum_texture_dimension,
        sgx535.maximum_viewport_dimension,
        sgx535.texture_units,
        sgx535.maximum_texture_anisotropy,
    };

    // Share the implemented SGX fixed-function contract; hardware identity
    // stays separate from the host Vulkan renderer and from ES 2 support.
    constexpr OpenGlesGuestCapabilities sgx543 = [] {
        auto capabilities = sgx535_framebuffer_objects;
        capabilities.name = "sgx543-framebuffer-object";
        capabilities.texture_units = 4;
        capabilities.renderer = "PowerVR SGX 543";
        capabilities.version = "OpenGL ES-CM 1.1";
        return capabilities;
    }();

    constexpr OpenGlesGuestCapabilities powervr_g6430 = [] {
        auto capabilities = sgx543;
        capabilities.name = "powervr-g6430-framebuffer-object";
        capabilities.renderer = "PowerVR G6430";
        return capabilities;
    }();

} // namespace

EaglContextAbi detect_eagl_context_abi(const UserlandHleCall& call)
{
    // Stripped framework builds retain the C macro-context accessor even
    // when the Objective-C implementation name is absent from the symbol table.
    return (call.symbol_address("-[EAGLContext GetMacroContextPrivate]") ||
               call.symbol_address("_EAGLGetCurrentMacroContextPrivate"))
               ? EaglContextAbi::FirmwareMacroDispatch
               : EaglContextAbi::HostManagedPublicAbi;
}

const OpenGlesGuestCapabilities& open_gles_guest_capabilities(
    OpenGlesGuestCapabilitySet kind)
{
    switch (kind) {
    case OpenGlesGuestCapabilitySet::MbxLiteLegacy:
        return legacy_mbx_lite;
    case OpenGlesGuestCapabilitySet::MbxLiteFramebufferObjects:
        return framebuffer_object_mbx_lite;
    case OpenGlesGuestCapabilitySet::Sgx535:
        return sgx535;
    case OpenGlesGuestCapabilitySet::Sgx535FramebufferObjects:
        return sgx535_framebuffer_objects;
    case OpenGlesGuestCapabilitySet::Sgx543:
        return sgx543;
    case OpenGlesGuestCapabilitySet::PowerVrG6430:
        return powervr_g6430;
    }
    return legacy_mbx_lite;
}

OpenGlesGuestCapabilitySet open_gles_framebuffer_capabilities(
    OpenGlesGuestCapabilitySet kind)
{
    switch (kind) {
    case OpenGlesGuestCapabilitySet::MbxLiteLegacy:
    case OpenGlesGuestCapabilitySet::MbxLiteFramebufferObjects:
        return OpenGlesGuestCapabilitySet::MbxLiteFramebufferObjects;
    case OpenGlesGuestCapabilitySet::Sgx535:
    case OpenGlesGuestCapabilitySet::Sgx535FramebufferObjects:
        return OpenGlesGuestCapabilitySet::Sgx535FramebufferObjects;
    case OpenGlesGuestCapabilitySet::Sgx543:
    case OpenGlesGuestCapabilitySet::PowerVrG6430:
        return kind;
    }
    return OpenGlesGuestCapabilitySet::MbxLiteFramebufferObjects;
}

GlesClientBitmapProfile open_gles_client_bitmap_profile(
    OpenGlesGuestCapabilitySet kind)
{
    return kind == OpenGlesGuestCapabilitySet::Sgx543
               ? GlesClientBitmapProfile::Sgx543AlignedClientBitmap
               : GlesClientBitmapProfile::Standard;
}

std::string open_gles_extensions(
    OpenGlesGuestCapabilitySet kind, std::uint32_t client_api)
{
    if (client_api >= 3U)
        return "GL_APPLE_copy_texture_levels GL_APPLE_rgb_422 GL_APPLE_sync "
               "GL_APPLE_texture_format_BGRA8888 GL_APPLE_texture_max_level "
               "GL_EXT_color_buffer_half_float GL_EXT_debug_label "
               "GL_EXT_debug_marker GL_EXT_discard_framebuffer "
               "GL_EXT_instanced_arrays GL_EXT_map_buffer_range "
               "GL_EXT_occlusion_query_boolean GL_EXT_separate_shader_objects "
               "GL_EXT_shader_framebuffer_fetch GL_EXT_texture_filter_anisotropic "
               "GL_EXT_texture_storage GL_IMG_read_format "
               "GL_IMG_texture_compression_pvrtc";
    if (client_api == 2U)
        return "GL_APPLE_framebuffer_multisample GL_APPLE_texture_format_BGRA8888 "
               "GL_APPLE_sync GL_APPLE_copy_texture_levels "
               "GL_EXT_discard_framebuffer GL_EXT_map_buffer_range "
               "GL_EXT_texture_storage GL_EXT_occlusion_query_boolean "
               "GL_EXT_instanced_arrays GL_EXT_separate_shader_objects "
               "GL_EXT_debug_label GL_EXT_debug_marker "
               "GL_EXT_shader_framebuffer_fetch GL_EXT_texture_filter_anisotropic "
               "GL_EXT_texture_lod_bias GL_OES_vertex_array_object "
               "GL_OES_mapbuffer GL_OES_depth24 GL_OES_rgb8_rgba8 "
               "GL_OES_element_index_uint GL_OES_packed_depth_stencil "
               "GL_OES_texture_mirrored_repeat GL_IMG_texture_compression_pvrtc "
               "GL_IMG_read_format";

    std::string result { open_gles_guest_capabilities(kind).extensions };
    if (kind == OpenGlesGuestCapabilitySet::Sgx535 ||
        kind == OpenGlesGuestCapabilitySet::Sgx535FramebufferObjects ||
        kind == OpenGlesGuestCapabilitySet::Sgx543)
        result += " GL_APPLE_framebuffer_multisample";
    if (kind == OpenGlesGuestCapabilitySet::Sgx543)
        result += " GL_OES_vertex_array_object";
    result += " GL_EXT_debug_label GL_EXT_debug_marker";
    if (kind != OpenGlesGuestCapabilitySet::MbxLiteLegacy)
        result += " GL_EXT_discard_framebuffer";
    return result;
}

} // namespace ilemu
