// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Adapt guest GLES contexts, drawing commands and resources to the
// renderer boundary.

#include "kernel/opengles_hle.hpp"

#include "../mach/support.hpp"
#include "guest_drawable_geometry.hpp"
#include "guest_eagl_window.hpp"
#include "opengles_dispatch_hle.hpp"
#include "opengles_numeric.hpp"
#include "graphics/gles_frame_draw.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "foundation/address_space.hpp"
#include "foundation/application_display.hpp"
#include "foundation/application_path.hpp"
#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "foundation/scene_coordinator.hpp"
#include "foundation/userland_hle.hpp"
#include "graphics/display.hpp"
#include "graphics/gles_primitive_assembler.hpp"
#include "graphics/surface_store.hpp"
#include "surface_guest_import.hpp"
#include "graphics/surface_transport_abi.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "surface_transport_hle.hpp"

namespace ilemu {
namespace {

    constexpr std::string_view opengles_image {
        "/OpenGLES.framework/OpenGLES"
    };
    constexpr std::uint32_t gl_point_sprite_oes = 0x8861U;
    constexpr std::uint32_t gl_coord_replace_oes = 0x8862U;
    constexpr std::uint32_t gl_depth_test = 0x0b71U;
    constexpr std::uint32_t gl_constant_color = 0x8001U;
    constexpr std::uint32_t gl_one_minus_constant_color = 0x8002U;
    constexpr std::uint32_t gl_constant_alpha = 0x8003U;
    constexpr std::uint32_t gl_one_minus_constant_alpha = 0x8004U;

    // Conversion is confined to the copy rectangle. Luminance uses the
    // renderer's existing framebuffer-fetch snapshot, so the copy never
    // needs to map GPU-owned pixels to the CPU.
    bool convert_copy_format(GlesRenderer& renderer, DisplayFrame& frame,
        HostRectangle area, std::uint32_t format)
    {
        const auto& surface = frame.host_surface;
        const auto size = surface->descriptor();
        frame.width = size.width;
        frame.height = size.height;
        GlesRasterState state;
        state.render_target_inverted_vertical = true;
        state.viewport_width = size.width;
        state.viewport_height = size.height;
        state.scissor_enabled = true;
        state.scissor_box = { area.x, area.y, static_cast<std::int32_t>(area.width),
            static_cast<std::int32_t>(area.height) };
        std::array<GlesRasterVertex, 3> triangle;
        triangle[0].position = { -1, -1, 0, 1 };
        triangle[1].position = { 3, -1, 0, 1 };
        triangle[2].position = { -1, 3, 0, 1 };
        const auto draw = [&] {
            if (!renderer.draw(frame, surface->key(), triangle, gles_abi::triangles, state))
                return false;
            static_cast<void>(surface->mark_gpu_write(area));
            return true;
        };
        if (format == gles_abi::luminance || format == gles_abi::luminance_alpha) {
            auto& unit = state.texture_units[0];
            unit.enabled = unit.samples_render_target = unit.framebuffer_fetch = true;
            state.filter.operation = GlesFilterProfile::Operation::ColorMatrix;
            state.filter.color_columns[0] = { 1, 1, 1, 0 };
            state.filter.color_columns[3] = { 0, 0, 0, 1 };
            if (!draw())
                return false;
            if (format == gles_abi::luminance_alpha)
                return true;
            state.filter = {};
            unit = {};
        }
        // ALPHA expands to (0,0,0,A). RGB and LUMINANCE have opaque alpha.
        const bool alpha = format == gles_abi::alpha;
        state.color_mask = { alpha, alpha, alpha, !alpha };
        for (auto& vertex : triangle)
            vertex.color = { 0, 0, 0, 1 };
        return draw();
    }

    bool valid_blend_equation(std::uint32_t equation)
    {
        return equation == gles_abi::func_add ||
               equation == gles_abi::func_subtract ||
               equation == gles_abi::func_reverse_subtract;
    }

    bool valid_blend_factor(
        std::uint32_t factor, bool source, bool programmable)
    {
        switch (factor) {
        case gles_abi::zero:
        case gles_abi::one:
        case gles_abi::source_alpha:
        case gles_abi::one_minus_source_alpha:
        case gles_abi::destination_alpha:
        case gles_abi::one_minus_destination_alpha:
            return true;
        case gles_abi::source_color:
        case gles_abi::one_minus_source_color:
            return programmable || !source;
        case gles_abi::destination_color:
        case gles_abi::one_minus_destination_color:
            return programmable || source;
        case gles_abi::source_alpha_saturate:
            return source;
        case gl_constant_color:
        case gl_one_minus_constant_color:
        case gl_constant_alpha:
        case gl_one_minus_constant_alpha:
            return programmable;
        default:
            return false;
        }
    }

    constexpr char quartzcore_update_image[] =
        "__ZN2CA3OGL11GLESContext12update_imageEPNS0_7GLImageEPNS_6Render5ImageEjPKc";

    GlesClientBitmapProfile texture_client_bitmap_profile(
        const UserlandHleCall& call, OpenGlesGuestCapabilitySet capabilities)
    {
        // The special SGX pitch belongs to bitmaps submitted through the
        // driver dispatch table. Public GLES uploads use GL_UNPACK_ALIGNMENT.
        return call.prefix_argument(0)
                   ? open_gles_client_bitmap_profile(capabilities)
                   : GlesClientBitmapProfile::Standard;
    }

    GlesPixelUnpack texture_unpack(UserlandHleCall& call, GlesPixelUnpack unpack,
        std::uint32_t width, std::uint32_t height)
    {
        const auto pixels = call.argument(8);
        if (!pixels || !call.prefix_argument(0) || unpack.row_bytes ||
            unpack.row_length || unpack.skip_rows || unpack.skip_pixels)
            return unpack;

        // The ARM32 QuartzCore ES2 upload omits UNPACK_ROW_LENGTH. Recover
        // the pitch from the Render::Image used by the native GLI caller.
        const auto entry = call.symbol_address(quartzcore_update_image);
        const auto& regs = call.cpu().registers();
        const auto pc = regs[14] & ~1U;
        const auto& memory = call.memory();
        if (!entry || pc < *entry || regs[5] != pixels)
            return unpack;
        const auto offset = pc - *entry;
        const auto level = call.argument(1);
        // Identify the ordinary and mip-level calls within the mapped method.
        // Check the BLX and the next Thumb instruction before using its frame.
        const auto instructions = memory.read32(pc - 2, MemoryPermission::Execute);
        const bool single = offset == 0x190 && instructions == 0x9c0747b0U;
        const bool mip = offset == 0x294 && instructions == 0xb12d47c8U;
        if (!(single && level == 0) && !(mip && level == regs[6] && level < 32))
            return unpack;
        if (regs[13] > UINT32_MAX - 0x38)
            return unpack;
        const auto bitmap = memory.read32(regs[13] + 0x38).value_or(0);
        if (!bitmap || bitmap > UINT32_MAX - (0x4c + 4 * level) ||
            memory.read8(bitmap + 0x49).value_or(0) <= level)
            return unpack;
        const auto base_width = memory.read32(bitmap + 8).value_or(0);
        const auto base_height = memory.read32(bitmap + 12).value_or(0);
        if (!base_width || !base_height ||
            std::max(1U, base_width >> level) != width ||
            std::max(1U, base_height >> level) != height)
            return unpack;

        const auto pixel_size = memory.read32(regs[13] + 0x28).value_or(0);
        if (!pixel_size || pixel_size > 4)
            return unpack;
        std::uint64_t source = memory.read32(bitmap + 0x28).value_or(0);
        for (std::uint32_t i = 0; i <= level; ++i) {
            const auto pitch = memory.read32(bitmap + 0x4c + 4 * i).value_or(0);
            if (!source || source > pixels || pitch > gles_abi::maximum_resource_bytes ||
                pitch / pixel_size < std::max(1U, base_width >> i))
                break;
            if (i == level && source == pixels)
                unpack.row_bytes = pitch;
            source += static_cast<std::uint64_t>(pitch) * std::max(1U, base_height >> i);
        }
        return unpack;
    }

    constexpr std::uint32_t egl_false = 0;
    constexpr std::uint32_t egl_true = 1;
    constexpr std::uint32_t egl_default_display = 1;
    constexpr std::uint32_t egl_success = 0x3000;
    constexpr std::uint32_t egl_bad_attribute = 0x3004;
    constexpr std::uint32_t egl_bad_display = 0x3008;
    constexpr std::uint32_t egl_bad_parameter = 0x300c;
    constexpr std::uint32_t egl_bad_surface = 0x300d;
    constexpr std::uint32_t egl_bad_context = 0x3006;

    constexpr std::uint32_t egl_buffer_size = 0x3020;
    constexpr std::uint32_t egl_alpha_size = 0x3021;
    constexpr std::uint32_t egl_blue_size = 0x3022;
    constexpr std::uint32_t egl_green_size = 0x3023;
    constexpr std::uint32_t egl_red_size = 0x3024;
    constexpr std::uint32_t egl_depth_size = 0x3025;
    constexpr std::uint32_t egl_stencil_size = 0x3026;
    constexpr std::uint32_t egl_config_id = 0x3028;
    constexpr std::uint32_t egl_samples = 0x3031;
    constexpr std::uint32_t egl_sample_buffers = 0x3032;
    constexpr std::uint32_t egl_surface_type = 0x3033;
    constexpr std::uint32_t egl_none = 0x3038;
    constexpr std::uint32_t egl_dont_care = 0xffffffffU;
    constexpr std::uint32_t egl_vendor = 0x3053;
    constexpr std::uint32_t egl_version = 0x3054;
    constexpr std::uint32_t egl_extensions = 0x3055;
    constexpr std::uint32_t egl_height = 0x3056;
    constexpr std::uint32_t egl_width = 0x3057;
    constexpr std::uint32_t egl_renderable_type = 0x3040;
    constexpr std::uint32_t egl_context_client_version = 0x3098;

    constexpr std::uint32_t egl_window_bit = 0x0004;
    constexpr std::uint32_t egl_pbuffer_bit = 0x0001;
    constexpr std::uint32_t egl_pixmap_bit = 0x0002;
    constexpr std::uint32_t egl_opengl_es_bit = 0x0001;
    constexpr std::uint64_t compatibility_surface_namespace = 2ULL << 32U;
    constexpr std::size_t compatibility_surface_ring_size = 4;

    struct EglConfigDescriptor {
        std::uint32_t handle;
        std::uint32_t red;
        std::uint32_t green;
        std::uint32_t blue;
        std::uint32_t alpha;
        std::uint32_t depth;
        std::uint32_t stencil;
    };

    // The device EGL driver exposes the native CoreAnimation color formats plus
    // a depth/stencil variant used by regular GLES applications.
    constexpr std::array egl_configs {
        EglConfigDescriptor { 1, 8, 8, 8, 8, 24, 8 },
        EglConfigDescriptor { 2, 8, 8, 8, 8, 0, 0 },
        EglConfigDescriptor { 3, 5, 6, 5, 0, 0, 0 },
        EglConfigDescriptor { 4, 4, 4, 4, 4, 0, 0 },
    };

    std::optional<ApplicationDisplay> application_display_for_process(
        const std::shared_ptr<KernelSharedState>& shared_state,
        std::uint32_t process_id)
    {
        if (!shared_state)
            return std::nullopt;
        std::lock_guard lock { shared_state->mach_mutex };
        const auto process = shared_state->processes.find(process_id);
        return process == shared_state->processes.end()
                   ? std::nullopt
                   : std::optional<ApplicationDisplay> {
                         process->second.application_display
                     };
    }

    DisplayGeometry display_geometry_for_process(
        const std::shared_ptr<KernelSharedState>& shared_state,
        std::uint32_t process_id, DisplayGeometry output)
    {
        const auto profile =
            application_display_for_process(shared_state, process_id);
        return profile ? application_display_geometry(*profile, output)
                       : output;
    }

    const EglConfigDescriptor* egl_config(std::uint32_t handle)
    {
        const auto found = std::find_if(egl_configs.begin(), egl_configs.end(),
            [handle](const auto& config) { return config.handle == handle; });
        return found == egl_configs.end() ? nullptr : &*found;
    }

    std::optional<std::uint32_t> egl_config_attribute(
        const EglConfigDescriptor& config, std::uint32_t attribute)
    {
        switch (attribute) {
        case egl_buffer_size:
            return config.red + config.green + config.blue + config.alpha;
        case egl_alpha_size:
            return config.alpha;
        case egl_blue_size:
            return config.blue;
        case egl_green_size:
            return config.green;
        case egl_red_size:
            return config.red;
        case egl_depth_size:
            return config.depth;
        case egl_stencil_size:
            return config.stencil;
        case egl_config_id:
            return config.handle;
        case egl_samples:
        case egl_sample_buffers:
            return 0;
        case egl_surface_type:
            return egl_window_bit | egl_pbuffer_bit | egl_pixmap_bit;
        case egl_renderable_type:
            return egl_opengl_es_bit;
        default:
            return std::nullopt;
        }
    }

    constexpr std::uint32_t gl_no_error = gles_abi::no_error;
    constexpr std::uint32_t gl_invalid_value = gles_abi::invalid_value;
    constexpr std::uint32_t gl_vendor = 0x1f00;
    constexpr std::uint32_t gl_renderer = 0x1f01;
    constexpr std::uint32_t gl_shading_language_version = 0x8b8c;
    constexpr std::uint32_t gl_version = 0x1f02;
    constexpr std::uint32_t gl_extensions = 0x1f03;
    constexpr std::uint32_t gl_num_compressed_texture_formats = 0x86a2;
    constexpr std::uint32_t gl_compressed_texture_formats = 0x86a3;
    constexpr std::uint32_t gl_compressed_rgb_pvrtc_2bpp = 0x8c01;
    constexpr std::uint32_t gl_compressed_rgba_pvrtc_2bpp = 0x8c03;
    constexpr std::uint32_t gl_compressed_rgb_pvrtc_4bpp = 0x8c00;
    constexpr std::uint32_t gl_compressed_rgba_pvrtc_4bpp = 0x8c02;
    constexpr std::array compressed_formats { gl_compressed_rgb_pvrtc_4bpp,
        gl_compressed_rgb_pvrtc_2bpp, gl_compressed_rgba_pvrtc_4bpp,
        gl_compressed_rgba_pvrtc_2bpp };

    std::uint32_t generate_texture_mipmaps(
        GlesResourceStore& resources, std::uint32_t name, bool cube)
    try {
        auto* texture = resources.texture(name);
        if (!texture || !texture->levels.contains(0U))
            return gles_abi::invalid_operation;
        const auto& base = texture->levels.at(0U);
        if (!std::has_single_bit(base.width) || !std::has_single_bit(base.height) ||
            std::ranges::find(compressed_formats, base.internal_format) !=
                compressed_formats.end() ||
            (cube && base.width != base.height))
            return gles_abi::invalid_operation;
        const auto faces = cube ? 6U : 1U;
        for (auto face = 0U; face < faces; ++face) {
            const auto it = texture->levels.find(face * gles_abi::cube_face_stride);
            if (it == texture->levels.end() || it->second.width != base.width ||
                it->second.height != base.height ||
                it->second.internal_format != base.internal_format ||
                (it->second.host_surface && it->second.argb_generation !=
                    std::max(it->second.host_surface->cpu_generation(),
                        it->second.host_surface->gpu_generation())) ||
                it->second.pixels().size() !=
                    static_cast<std::size_t>(base.width) * base.height)
                return gles_abi::invalid_operation;
        }
        // Each level averages a 2x2 footprint, or two samples when one
        // dimension has already reached one texel.
        for (auto face = 0U; face < faces; ++face) {
            auto level = face * gles_abi::cube_face_stride;
            auto* source = &texture->levels.at(level);
            while (source->width > 1U || source->height > 1U) {
                const auto w = std::max(1U, source->width / 2U);
                const auto h = std::max(1U, source->height / 2U);
                const auto error = resources.allocate_texture_2d(
                    name, ++level, base.internal_format, w, h);
                if (error != gles_abi::no_error)
                    return error;
                auto& next = texture->levels.at(level);
                auto& output = next.writable_pixels();
                const auto input = source->pixels();
                for (auto y = 0U; y < h; ++y) {
                    const auto top = y * 2U;
                    const auto bottom = std::min(top + 2U, source->height);
                    for (auto x = 0U; x < w; ++x) {
                        const auto left = x * 2U;
                        const auto right = std::min(left + 2U, source->width);
                        const auto count = (right - left) * (bottom - top);
                        std::array<std::uint32_t, 4> sums { };
                        for (auto row = top; row < bottom; ++row) {
                            for (auto col = left; col < right; ++col) {
                                const auto pixel = input[row * source->width + col];
                                for (auto c = 0U; c < 4U; ++c)
                                    sums[c] += (pixel >> (8U * c)) & 255U;
                            }
                        }
                        for (auto c = 0U; c < 4U; ++c)
                            output[y * w + x] |=
                                ((sums[c] + count / 2U) / count) << (8U * c);
                    }
                }
                source = &next;
            }
        }
        return gles_abi::no_error;
    } catch (const std::bad_alloc&) {
        return gles_abi::out_of_memory;
    }

    constexpr std::size_t maximum_unsupported_traces = 64;

    bool is_valid_display(std::uint32_t display)
    {
        return display == egl_default_display;
    }

} // namespace

OpenGlesHle::OpenGlesHle(UserlandHleRegistry& registry,
    std::shared_ptr<DisplayState> display,
    std::shared_ptr<SurfaceStore> surfaces)
    : display_ { std::move(display) }
    , surface_store_ { surfaces ? std::move(surfaces)
                                : std::make_shared<SurfaceStore>() }
    , renderer_owner_ { allocate_gles_renderer_owner() }
    , renderer_ { shared_gles_renderer() }
    , renderer_lifetime_ {
        std::make_shared<GlesRendererOwner>(renderer_, renderer_owner_) }
    , command_encoder_ { renderer_->create_command_encoder() }
{
    pending_targets_.reserve(gles_target_count);
    if (registry.routine_policy() ==
        UserlandHleRegistry::RoutinePolicy::PreferFirmware)
        guest_ = GuestFrontend {};
    const auto gate = [this](UserlandHleCall& call, const UserlandHleRegistry::Handler& handler) {
        if (jit_draws_)
            enter_graphics_call(call, handler);
        else
            enter_graphics_call(call, UserlandHleRegistry::Handler { handler });
    };
    registry.register_call_gate(std::string { opengles_image }, gate);
    registry.register_call_gate("/GLEngine.bundle/GLEngine", gate);
    registry.register_call_gate("/OpenGLES.framework/libGFXShared.dylib", gate);
    // A CoreSurface client can request CPU access without another GL call.
    // Keep those transitions behind the same serial store gate as present.
    for (const auto* abi : { &surface_transport::core_surface_client_buffer,
             &surface_transport::io_surface_client }) {
        registry.register_call_gate(std::string { abi->image_suffix },
            [this, prefix = abi->symbol_prefix](UserlandHleCall& call,
                const UserlandHleRegistry::Handler& handler) {
                const auto symbol = call.symbol();
                const auto op = symbol.starts_with(prefix) ? symbol.substr(prefix.size())
                                                           : std::string_view {};
                if (op == "Lock" || op == "LockPlane" || op == "Unlock" ||
                    op == "UnlockPlane" || op == "GetBaseAddress" ||
                    op == "GetBaseAddressOfPlane" || op == "CreateMachPort" ||
                    op == "Release" || op == "FlushProcessorCaches")
                    await_graphics_call(call, handler);
                else
                    handler(call);
            });
    }
    register_eagl(registry);
    register_egl(registry);
    register_gles(registry);
    register_vertex_arrays(registry);
    register_framebuffers(registry);
    register_programmable_gles(registry);
    register_program_queries(registry);
    dispatch_hle_ = std::make_unique<OpenGlesDispatchHle>(*this, registry);
}

OpenGlesHle::~OpenGlesHle() { release_renderer_resources(); }

void OpenGlesHle::reset()
{
    if (guest_)
        guest_ = GuestFrontend {};
    pending_frame_draws_.clear();
    sync_lease_.reset();
    release_renderer_resources();
    threads_.clear();
    contexts_.clear();
    eagl_contexts_.clear();
    eagl_context_abi_.reset();
    dispatch_hle_->reset();
    surfaces_.clear();
    compatibility_display_surface_ = { };
    compatibility_display_process_id_ = 0;
    compatibility_surfaces_.clear();
    compatibility_surface_index_ = 0;
    next_compatibility_surface_ = 0;
    texture_names_.clear();
    next_texture_name_ = 1;
    resources_.reset();
    programs_.reset();
    pending_targets_.clear();
    index_cache_ = {};
    program_renderer_.reset();
    renderer_owner_ = allocate_gles_renderer_owner();
    renderer_lifetime_ =
        std::make_shared<GlesRendererOwner>(renderer_, renderer_owner_);
    next_context_ = 0x00010001U;
    next_surface_ = 0x00020001U;
    egl_error_ = egl_success;
    frame_count_ = 0;
    unsupported_trace_count_ = 0;
}

void OpenGlesHle::inherit_state(const OpenGlesHle& parent,
    std::uint32_t parent_pid, std::uint32_t child_pid,
    std::size_t parent_processor, AddressSpace& memory)
{
    inherit_guest_frontend(parent, parent_processor, memory);
    pending_frame_draws_.clear();
    sync_lease_.reset();
    release_renderer_resources();
    // Runtime fork preserves only its calling uthread, rebased to child slot
    // zero. Its EGL bindings and unresolved errors follow that identity.
    // Each copied GL context carries its own pending error.
    threads_.clear();
    if (const auto caller = parent.threads_.find(parent_processor);
        caller != parent.threads_.end())
        threads_.emplace(0U, caller->second);
    contexts_ = parent.contexts_;
    // Preserve immutable clear history across fork, with independent
    // renderer storage for subsequent writes in the child.
    using Group = ContextState::Sharegroup;
    std::map<const Group*, std::shared_ptr<Group>> groups;
    for (auto& [context_name, context] : contexts_) {
        static_cast<void>(context_name);
        context.draw_cache = {};
        auto [entry, inserted] = groups.try_emplace(context.sharegroup.get());
        if (!inserted) {
            context.sharegroup = entry->second;
            continue;
        }
        context.sharegroup = std::make_shared<Group>(*context.sharegroup);
        entry->second = context.sharegroup;
        for (auto& [renderbuffer_name, renderbuffer] :
            context.sharegroup->renderbuffers) {
            static_cast<void>(renderbuffer_name);
            if (renderbuffer.depth)
                renderbuffer.depth->identity =
                    std::make_shared<GlesDepthStorage>(*renderbuffer.depth->identity);
            if (renderbuffer.stencil_identity)
                renderbuffer.stencil_identity = renderbuffer.depth
                    ? std::shared_ptr<const void> { renderbuffer.depth->identity }
                    : std::make_shared<ResourceLifetime>();
        }
    }
    eagl_contexts_.clear();
    // Guest object addresses survive fork, while their process namespace
    // changes. Public EAGL calls and the inherited driver handles must resolve
    // the same copied context, including framebuffer and thread-local state.
    for (const auto& [object, context] : parent.eagl_contexts_)
        if (object.first == parent_pid)
            eagl_contexts_.emplace(
                std::pair { child_pid, object.second }, context);
    eagl_context_abi_ = parent.eagl_context_abi_;
    dispatch_hle_->inherit_state(*parent.dispatch_hle_);
    surfaces_ = parent.surfaces_;
    for (auto& [name, surface] : surfaces_) {
        static_cast<void>(name);
        if (surface.depth)
            surface.depth->identity =
                std::make_shared<GlesDepthStorage>(*surface.depth->identity);
    }
    compatibility_display_surface_ = { };
    compatibility_display_process_id_ = 0;
    compatibility_surfaces_.clear();
    compatibility_surface_index_ = 0;
    next_compatibility_surface_ = 0;
    texture_names_ = parent.texture_names_;
    next_texture_name_ = parent.next_texture_name_;
    resources_.inherit_state(parent.resources_);
    programs_ = parent.programs_;
    pending_targets_.clear();
    index_cache_ = {};
    program_renderer_.reset();
    renderer_owner_ = allocate_gles_renderer_owner();
    renderer_lifetime_ =
        std::make_shared<GlesRendererOwner>(renderer_, renderer_owner_);
    default_guest_capabilities_ = parent.default_guest_capabilities_;
    next_context_ = parent.next_context_;
    next_surface_ = parent.next_surface_;
    egl_error_ = parent.egl_error_;
    frame_count_ = parent.frame_count_;
}

void OpenGlesHle::release_renderer_resources()
{
    // Dropping publishers posts bounded worker maintenance. Accepted work keeps
    // its snapshots/backend and the owner record's captured FIFO boundary.
    program_renderer_.reset();
    renderer_lifetime_.reset();
}

void OpenGlesHle::set_display(std::shared_ptr<DisplayState> display)
{
    display_ = std::move(display);
}

void OpenGlesHle::set_guest_capabilities(OpenGlesGuestCapabilitySet profile)
{
    default_guest_capabilities_ = profile;
}

void OpenGlesHle::set_shared_state(
    std::shared_ptr<KernelSharedState> shared_state)
{
    shared_state_ = std::move(shared_state);
}

void OpenGlesHle::set_scene_coordinator(
    std::shared_ptr<SceneCoordinator> scenes)
{
    scene_coordinator_ = std::move(scenes);
}

bool OpenGlesHle::display_write_allowed(UserlandHleCall& call) const
{
    if (!shared_state_)
        return true;
    std::lock_guard lock { shared_state_->mach_mutex };
    const auto process = shared_state_->processes.find(call.process_id());
    if (process == shared_state_->processes.end() ||
        !is_application_path(process->second.executable_path)) {
        return true;
    }
    return active_application_owns_display_locked(*shared_state_,
        call.process_id(),
        scene_coordinator_
            ? std::optional<bool> { scene_coordinator_
                      ->client_scene_presentable(call.process_id()) }
            : std::nullopt);
}

OpenGlesHle::ThreadState& OpenGlesHle::thread(UserlandHleCall& call)
{
    return threads_[call.cpu().processor_id()];
}

std::uint32_t OpenGlesHle::context_handle(UserlandHleCall& call)
{
    if (const auto prefix = call.prefix_argument(0U))
        return dispatch_hle_->context_for_handle(*prefix).value_or(0U);
    return thread(call).context;
}

OpenGlesHle::ContextState* OpenGlesHle::current_context(UserlandHleCall& call)
{
    const auto context = contexts_.find(context_handle(call));
    return context == contexts_.end() ? nullptr : &context->second;
}

OpenGlesHle::ContextState OpenGlesHle::default_context_state(
    std::uint32_t client_api) const
{
    auto state = ContextState { };
    state.client_api = client_api;
    state.guest_capabilities = default_guest_capabilities_;
    const auto geometry =
        display_ ? display_->geometry() : default_display_geometry;
    state.viewport = { 0, 0, static_cast<std::int32_t>(geometry.width),
        static_cast<std::int32_t>(geometry.height) };
    state.scissor_box = state.viewport;
    return state;
}

OpenGlesHle::ContextState* OpenGlesHle::eagl_context(UserlandHleCall& call)
{
    const auto found =
        eagl_contexts_.find({ call.process_id(), call.argument(0) });
    const auto handle =
        found == eagl_contexts_.end()
            ? dispatch_hle_->context_for_object(call, call.argument(0))
            : std::optional { found->second };
    if (!handle)
        return current_context(call);
    const auto context = contexts_.find(*handle);
    return context == contexts_.end() ? nullptr : &context->second;
}

bool OpenGlesHle::destroy_context(std::uint32_t handle)
{
    const auto found = contexts_.find(handle);
    if (found == contexts_.end())
        return false;
    const auto& context = found->second;
    for (const auto image : { context.default_texture_2d, context.default_texture_cube })
        if (image) {
            retire_texture_target(image);
            resources_.erase_texture(image);
        }
    // A retained fill can outlive its observer only if storage survives.
    const bool shared = std::ranges::any_of(contexts_, [&](const auto& entry) {
        return entry.first != handle && entry.second.sharegroup == context.sharegroup;
    });
    if (!shared) {
        for (auto i = pending_targets_.size(); i > 0; --i) {
            const auto& pending = pending_targets_[i - 1];
            if (pending.issuer.identity == context.identity && pending.clear &&
                !pending.resident && pending.binding.framebuffer_texture)
                retire_texture_target(pending.binding.framebuffer_texture);
        }
    }
    if (program_renderer_)
        program_renderer_->retire_issuer(handle);
    contexts_.erase(found);
    return true;
}

std::uint32_t OpenGlesHle::active_texture(
    ContextState& context, std::uint32_t target)
{
    const auto& unit = context.texture_units[context.active_texture_unit];
    if (target == gles_abi::texture_rectangle_apple)
        return unit.bound_texture_rectangle;
    const bool cube = target == gles_abi::texture_cube_map;
    if (const auto image = cube ? context.texture_cube(unit) : context.texture_2d(unit))
        return image;

    // Keep private images out of the guest name table and binding queries.
    auto& image = cube ? context.default_texture_cube : context.default_texture_2d;
    image = resources_.generate_texture();
    ++context.texture_revision;
    resources_.ensure_texture(image);
    return image;
}

std::uint32_t OpenGlesHle::guest_texture_name(std::uint32_t image) const
{
    if (image)
        for (const auto& [name, resource] : texture_names_)
            if (resource == image)
                return name;
    return 0;
}

void OpenGlesHle::set_gl_error(UserlandHleCall& call, std::uint32_t error)
{
    set_gl_error({ call.cpu().processor_id(), current_context(call),
        call.symbol(), &call, {} }, error);
}

void OpenGlesHle::set_gl_error(const StateCall& call, std::uint32_t error)
{
    auto& value = call.context ? call.context->gl_error
                               : threads_[call.processor].gl_error;
    if (value != gles_abi::no_error)
        return;
    if (call.context) {
        if (defer_frame_draw_error(call.context->identity, error))
            return;
        if (program_renderer_ && program_renderer_->has_pending_work()) {
            const auto issuer = call.live ? context_handle(*call.live)
                                          : threads_.at(call.processor).context;
            if (program_renderer_->defer_error(issuer, error))
                return;
        }
    }
    value = error;
}

GlesMatrix* OpenGlesHle::current_matrix(ContextState& context)
{
    if (context.matrix_mode == gles_abi::modelview) {
        return &context.modelview_matrix;
    }
    if (context.matrix_mode == gles_abi::projection) {
        return &context.projection_matrix;
    }
    if (context.matrix_mode == gles_abi::texture_matrix) {
        return &context.texture_units[context.active_texture_unit]
                    .texture_matrix;
    }
    return nullptr;
}

std::vector<GlesMatrix>* OpenGlesHle::current_matrix_stack(
    ContextState& context)
{
    if (context.matrix_mode == gles_abi::modelview) {
        return &context.modelview_stack;
    }
    if (context.matrix_mode == gles_abi::projection) {
        return &context.projection_stack;
    }
    if (context.matrix_mode == gles_abi::texture_matrix) {
        return &context.texture_units[context.active_texture_unit]
                    .texture_stack;
    }
    return nullptr;
}

void OpenGlesHle::multiply_current_matrix(
    const StateCall& call, GlesMatrix matrix)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    auto* current = current_matrix(*context);
    if (current == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    *current = *current * matrix;
}

void OpenGlesHle::set_array_pointer(
    const StateCall& call, std::uint32_t array_name)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const bool normal = array_name == gles_abi::normal_array;
    const auto size = normal ? 3 : static_cast<std::int32_t>(call.argument(0));
    const auto type_index = normal ? 0U : 1U;
    const auto type = call.argument(type_index);
    const auto stride = static_cast<std::int32_t>(call.argument(type_index + 1U));
    const auto valid_common_type = type == gles_abi::float_type ||
                                   type == gles_abi::fixed ||
                                   type == gles_abi::short_type;
    bool valid = stride >= 0;
    const bool color = array_name == gles_abi::color_array;
    if (color) {
        valid = valid && size == 4 &&
                (valid_common_type || type == gles_abi::unsigned_byte);
    } else {
        valid = valid && size >= 2 && size <= 4 &&
                (valid_common_type || type == gles_abi::byte);
    }
    if (!valid) {
        set_gl_error(call,
            stride < 0 ? gles_abi::invalid_value : gles_abi::invalid_enum);
        return;
    }
    const auto pointer = call.argument(type_index + 2U);
    if (context->bound_vertex_array != 0 && context->bound_array_buffer == 0 &&
        pointer != 0) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    auto& arrays = context->vertex_arrays();
    auto* array =
        array_name == gles_abi::vertex_array ? &arrays.vertex_array
        : normal                            ? &arrays.normal_array
        : color                             ? &arrays.color_array
            : &arrays.texture_arrays[context->client_active_texture_unit];
    const auto enabled = array->enabled;
    *array = ContextState::ArrayPointer { static_cast<std::uint32_t>(size),
        type, static_cast<std::uint32_t>(stride), pointer,
        context->bound_array_buffer,
        color || (normal && (type == gles_abi::byte ||
                                type == gles_abi::short_type)),
        enabled };
}

namespace {
    std::uint32_t array_component_size(std::uint32_t type)
    {
        switch (type) {
        case gles_abi::float_type:
        case gles_abi::fixed: return 4;
        case gles_abi::short_type:
        case gles_abi::unsigned_short: return 2;
        case gles_abi::byte:
        case gles_abi::unsigned_byte: return 1;
        default: return 0;
        }
    }

    struct ClientBytes {
        std::array<std::byte, 128> local;
        std::vector<std::byte> large;
        std::span<const std::byte> bytes;

        bool load(AddressSpace& memory, std::uint32_t address, std::size_t size)
        {
            std::span<std::byte> storage = local;
            if (size > local.size()) {
                large.resize(size);
                storage = large;
            }
            if (!memory.copy_out(address, storage.first(size)))
                return false;
            bytes = storage.first(size);
            return true;
        }
    };
}

struct OpenGlesHle::VertexInputs {
    const ProgrammableDrawState* programmable;
    GlesMatrix mvp;
    bool sequential_transform { };
    std::uint32_t first;
    ClientBytes position, color, normal;
    std::array<ClientBytes, gles_abi::texture_unit_count> textures;

    VertexInputs(AddressSpace& memory, const ContextState& context,
        const ProgrammableDrawState* program, const LightingDraw* lighting,
        std::uint32_t minimum, std::uint32_t maximum)
        : programmable { program }
        , mvp { program ? program->vertex_matrix
                        : context.projection_matrix * context.modelview_matrix }
        , first { minimum }
    {
        // The product can overflow even when both transforms of a vertex fit.
        if (!program) {
            const auto& values = mvp.values();
            sequential_transform = !std::all_of(values.begin(), values.end(),
                [](float value) { return std::isfinite(value); });
        }
        const auto& arrays = context.vertex_arrays();
        cache(memory, program ? program->position_array : arrays.vertex_array,
            maximum, position);
        if (!lighting || lighting->color_material)
            cache(memory, program ? program->color_array : arrays.color_array,
                maximum, color);
        if (lighting)
            cache(memory, arrays.normal_array, maximum, normal);
        for (std::size_t unit = 0; unit < textures.size(); ++unit) {
            const auto& array = program ? program->texture_arrays[unit]
                                        : arrays.texture_arrays[unit];
            cache(memory, array, maximum, textures[unit]);
        }
    }

    void cache(AddressSpace& memory, const ContextState::ArrayPointer& array,
        std::uint32_t last, ClientBytes& destination) const
    {
        if (!array.enabled || array.buffer || !array.size || array.size > 4)
            return;
        const auto width = array.size * array_component_size(array.type);
        const std::uint64_t stride = array.stride ? array.stride : width;
        const auto address = array.pointer + first * stride;
        const auto size = (last - first) * stride + width;
        if (!width || size > 4096 || address > UINT32_MAX)
            return;
        // Padding or unreferenced indices may be inaccessible. In that case
        // read_array validates only the vertices the draw actually references.
        try {
            destination.load(memory, static_cast<std::uint32_t>(address), size);
        } catch (const std::bad_alloc&) {
            // The span is published only after a successful bulk read.
            // Leave it empty so this attribute uses scalar reads.
        }
    }
};

bool OpenGlesHle::read_array(UserlandHleCall& call,
    const ContextState::ArrayPointer& array, std::uint32_t index,
    std::span<float> destination, bool normalized,
    std::span<const std::byte> cached, std::uint32_t first_cached) const
{
    const auto component_size = array_component_size(array.type);
    if (!component_size)
        return false;
    if (array.size > destination.size())
        return false;
    const auto stride =
        array.stride == 0 ? array.size * component_size : array.stride;
    const auto base_offset = static_cast<std::uint64_t>(array.pointer) +
                             static_cast<std::uint64_t>(index) * stride;
    const auto* buffer =
        array.buffer == 0 ? nullptr : resources_.buffer(array.buffer);
    if (array.buffer != 0 && (!buffer || buffer->mapped_address != 0))
        return false;
    if (array.size == 0U)
        return true;

    const auto byte_count = array.size * component_size;
    const auto native_float = std::endian::native == std::endian::little &&
                              array.type == gles_abi::float_type;
    std::array<std::byte, 4 * sizeof(std::uint32_t)> client_bytes;
    std::span<const std::byte> source;
    if (buffer) {
        if (base_offset > buffer->bytes.size() ||
            byte_count > buffer->bytes.size() - base_offset)
            return false;
        source = std::span { buffer->bytes }.subspan(
            static_cast<std::size_t>(base_offset), byte_count);
    } else if (!cached.empty()) {
        source = cached.subspan((index - first_cached) * stride, byte_count);
    } else {
        if (base_offset > std::numeric_limits<std::uint32_t>::max())
            return false;
        const auto address = static_cast<std::uint32_t>(base_offset);
        if (native_float) {
            return call.memory().copy_out(address,
                std::as_writable_bytes(destination.first(array.size)));
        }
        const auto bytes = std::span { client_bytes }.first(byte_count);
        if (!call.memory().copy_out(address, bytes))
            return false;
        source = bytes;
    }
    if (native_float) {
        std::memcpy(destination.data(), source.data(), byte_count);
        return true;
    }
    for (std::uint32_t component = 0; component < array.size; ++component) {
        const auto offset = component * component_size;
        std::uint32_t raw { };
#pragma GCC unroll 4
        for (std::uint32_t byte_index = 0; byte_index < component_size;
            ++byte_index) {
            raw |= std::to_integer<std::uint32_t>(source[offset + byte_index])
                   << (byte_index * 8U);
        }
        float value { };
        if (array.type == gles_abi::float_type) {
            value = std::bit_cast<float>(raw);
        } else if (array.type == gles_abi::fixed) {
            value =
                static_cast<float>(static_cast<std::int32_t>(raw)) / 65'536.0F;
        } else if (array.type == gles_abi::short_type) {
            const auto signed_value = static_cast<std::int16_t>(raw);
            value = normalized
                        ? std::max(-1.0F,
                              static_cast<float>(signed_value) / 32'767.0F)
                        : static_cast<float>(signed_value);
        } else if (array.type == gles_abi::unsigned_short) {
            value = normalized ? static_cast<float>(raw) / 65'535.0F
                               : static_cast<float>(raw);
        } else if (array.type == gles_abi::byte) {
            const auto signed_value = static_cast<std::int8_t>(raw);
            value = normalized ? std::max(-1.0F,
                                     static_cast<float>(signed_value) / 127.0F)
                               : static_cast<float>(signed_value);
        } else {
            value = normalized ? static_cast<float>(raw) / 255.0F
                               : static_cast<float>(raw);
        }
        destination[component] = value;
    }
    return true;
}

std::optional<GlesRasterVertex> OpenGlesHle::read_vertex(UserlandHleCall& call,
    const ContextState& context, std::uint32_t index,
    const VertexInputs& inputs, LightingDraw* lighting) const
{
    const auto* programmable = inputs.programmable;
    const auto& arrays = context.vertex_arrays();
    const auto& position_array =
        programmable ? programmable->position_array : arrays.vertex_array;
    const auto& color_array =
        programmable ? programmable->color_array : arrays.color_array;
    if (!position_array.enabled)
        return std::nullopt;
    GlesRasterVertex vertex;
    vertex.color =
        programmable ? programmable->current_color : context.current_color;
    if (!read_array(call, position_array, index, vertex.position,
            position_array.normalized, inputs.position.bytes, inputs.first)) {
        return std::nullopt;
    }
    if ((!lighting || lighting->color_material) && color_array.enabled &&
        !read_array(call, color_array, index, vertex.color,
            color_array.normalized, inputs.color.bytes, inputs.first)) {
        return std::nullopt;
    }
    if (!lighting && !inputs.sequential_transform) {
        vertex.position = inputs.mvp.transform(vertex.position);
    } else {
        vertex.position = context.modelview_matrix.transform(vertex.position);
        if (lighting) {
            auto normal = context.current_normal;
            const auto& array = arrays.normal_array;
            if (array.enabled && !read_array(call, array, index, normal,
                                     array.normalized, inputs.normal.bytes, inputs.first))
                return std::nullopt;
            lighting->shade(vertex, normal);
        }
        vertex.position = context.projection_matrix.transform(vertex.position);
    }
    if (programmable && vertex.position[3] != 0.0F) {
        const auto inverse_w = 1.0F / vertex.position[3];
        for (std::size_t unit_index = 0;
            unit_index < programmable->projected_textures.size();
            ++unit_index) {
            if (!programmable->projected_textures[unit_index])
                continue;
            const auto& transform =
                programmable->projection_transforms[unit_index];
            vertex.projected_texture[unit_index] = {
                vertex.position[0] * inverse_w * transform[0] + transform[2],
                vertex.position[1] * inverse_w * transform[1] + transform[3]
            };
        }
    }
    for (std::size_t unit_index = 0; unit_index < vertex.texture.size();
        ++unit_index) {
        const auto& unit = context.texture_units[unit_index];
        const auto& texture_array =
            programmable ? programmable->texture_arrays[unit_index]
                         : arrays.texture_arrays[unit_index];
        if (texture_array.enabled) {
            std::array<float, 4> texture { };
            if (!read_array(call, texture_array, index, texture,
                    texture_array.normalized, inputs.textures[unit_index].bytes,
                    inputs.first)) {
                return std::nullopt;
            }
            vertex.texture[unit_index] = { texture[0], texture[1] };
        }
        if (programmable) {
            const auto& transform =
                programmable->texture_transforms[unit_index];
            vertex.texture[unit_index][0] =
                vertex.texture[unit_index][0] * transform[0] + transform[2];
            vertex.texture[unit_index][1] =
                vertex.texture[unit_index][1] * transform[1] + transform[3];
            for (const auto& matrix :
                programmable->texture_matrices[unit_index]) {
                if (matrix.order ==
                    GlesProgramInterfaceProfile::MatrixOrder::None) {
                    continue;
                }
                const auto x = vertex.texture[unit_index][0];
                const auto y = vertex.texture[unit_index][1];
                float transformed_x { };
                float transformed_y { };
                float transformed_w { };
                if (matrix.order == GlesProgramInterfaceProfile::MatrixOrder::
                                        VectorTimesMatrix) {
                    transformed_x = x * matrix.values[0] +
                                    y * matrix.values[1] + matrix.values[2];
                    transformed_y = x * matrix.values[3] +
                                    y * matrix.values[4] + matrix.values[5];
                    transformed_w = x * matrix.values[6] +
                                    y * matrix.values[7] + matrix.values[8];
                } else {
                    transformed_x = matrix.values[0] * x +
                                    matrix.values[3] * y + matrix.values[6];
                    transformed_y = matrix.values[1] * x +
                                    matrix.values[4] * y + matrix.values[7];
                    transformed_w = matrix.values[2] * x +
                                    matrix.values[5] * y + matrix.values[8];
                }
                if (transformed_w != 0.0F) {
                    vertex.texture[unit_index] = {
                        transformed_x / transformed_w,
                        transformed_y / transformed_w,
                    };
                }
            }
        } else {
            const auto transformed_texture =
                unit.texture_matrix.transform({ vertex.texture[unit_index][0],
                    vertex.texture[unit_index][1], 0.0F, 1.0F });
            if (transformed_texture[3] == 0.0F)
                continue;
            vertex.texture[unit_index] = { transformed_texture[0] /
                                               transformed_texture[3],
                transformed_texture[1] / transformed_texture[3] };
        }
    }
    return vertex;
}

std::optional<std::uint32_t> OpenGlesHle::core_surface_identifier(
    UserlandHleCall& call, std::uint32_t surface) const
{
    return surface_transport::public_surface_identifier(
        call, *surface_store_, surface);
}

OpenGlesHle::SurfaceState* OpenGlesHle::current_pixmap_surface(
    UserlandHleCall& call)
{
    const auto found = surfaces_.find(thread(call).draw_surface);
    return found != surfaces_.end() &&
                   found->second.backing_identifier.has_value()
               ? &found->second
               : nullptr;
}

bool OpenGlesHle::attach_eagl_window_surface(UserlandHleCall& call,
    ContextState& context, std::uint32_t renderbuffer_name,
    std::uint32_t window, std::uint32_t surface)
try {
    const auto identifier = core_surface_identifier(call, surface);
    const auto backing =
        identifier ? surface_store_->find(*identifier) : std::nullopt;
    auto renderbuffer =
        context.sharegroup->renderbuffers.find(renderbuffer_name);
    if (!backing || renderbuffer == context.sharegroup->renderbuffers.end())
        return false;
    if (renderbuffer->second.width != backing->width ||
        renderbuffer->second.height != backing->height ||
        renderbuffer->second.color_texture == 0U) {
        if (ensure_renderbuffer_storage(context, renderbuffer_name,
                backing->width, backing->height,
                gles_abi::bgra_apple) != gles_abi::no_error) {
            return false;
        }
    }
    auto& state = renderbuffer->second;
    if (resources_.import_surface_texture(call.memory(), state.color_texture,
            *surface_store_, *identifier, false) != gles_abi::no_error) {
        return false;
    }
    state.native_window = window;
    state.pending_drawable_surface = 0U;
    state.drawable_surface_id = *identifier;
    state.display_oriented = true;
    context.guest_capabilities =
        open_gles_framebuffer_capabilities(context.guest_capabilities);
    return true;
} catch (const std::bad_alloc&) {
    return false;
}

std::optional<OpenGlesHle::RenderTargetBinding>
OpenGlesHle::resolve_render_target(UserlandHleCall& call, ContextState& context,
    bool writable, std::optional<std::uint32_t> framebuffer_name, bool read)
{
    const auto name = framebuffer_name.value_or(context.bound_framebuffer);
    if (name != 0U) {
        const auto framebuffer =
            context.framebuffers.find(name);
        const auto* level = framebuffer_level(context, name);
        if (framebuffer == context.framebuffers.end() || level == nullptr ||
            (level->publication_failed && !(writable && call.symbol() == "_glClear" &&
                complete_color_clear(context, call.argument(0), level->width, level->height))))
            return std::nullopt;
        const auto texture = framebuffer->second.color_texture;
        if (level->surface_id) {
            const auto backing = surface_store_->find(*level->surface_id);
            const auto host_surface =
                surface_store_->host_surface(*level->surface_id);
            if (!backing || !host_surface)
                return std::nullopt;
            return RenderTargetBinding { RenderTargetKind::Framebuffer,
                { 0, backing->provenance.publication_sequence },
                level->surface_id, nullptr, texture, std::move(host_surface),
                level->render_target_inverted_vertical };
        }
        auto host_surface =
            resources_.ensure_texture_render_target(texture, 0U, renderer_,
                renderer_lifetime_, renderer_owner_, texture_render_target_namespace,
                writable);
        if (!host_surface)
            return std::nullopt;
        const auto renderbuffer = context.sharegroup->renderbuffers.find(
            framebuffer->second.color_renderbuffer);
        // Texture rows start at the GL lower edge. A drawable's rows are
        // already in panel order, so it uses the display coordinate origin.
        const bool display_oriented =
            renderbuffer != context.sharegroup->renderbuffers.end() &&
            renderbuffer->second.display_oriented;
        // A texture attachment stores independent RGBA channels. Even with
        // zero alpha its RGB may be sampled by a later pass.
        const bool premultiplied = framebuffer->second.color_renderbuffer != 0U;
        return RenderTargetBinding { RenderTargetKind::Framebuffer,
            host_surface->key(), std::nullopt, nullptr, texture,
            std::move(host_surface),
            level->render_target_inverted_vertical && !display_oriented,
            premultiplied };
    }
    const auto draw_surface = read ? thread(call).read_surface : thread(call).draw_surface;
    if (const auto found = surfaces_.find(draw_surface);
        found != surfaces_.end() && found->second.backing_identifier) {
        auto* pixmap = &found->second;
        const auto host_surface =
            surface_store_->host_surface(*pixmap->backing_identifier);
        if (!host_surface)
            return std::nullopt;
        return RenderTargetBinding { RenderTargetKind::Pixmap,
            render_target_key(draw_surface),
            pixmap->backing_identifier, pixmap, 0U, host_surface,
            false, false, nullptr, pixmap->identity };
    }
    auto binding = RenderTargetBinding { RenderTargetKind::Display,
        render_target_key(draw_surface), std::nullopt, nullptr, 0U, nullptr };
    const auto profile =
        application_display_for_process(shared_state_, call.process_id());
    if (profile && profile->kind != ApplicationDisplayMode::Native) {
        const auto surface = surfaces_.find(draw_surface);
        if (surface != surfaces_.end() && !surface->second.backing_identifier) {
            binding.display_surface = &surface->second;
        } else {
            const auto geometry = application_display_geometry(*profile,
                display_ ? display_->geometry() : default_display_geometry);
            if (compatibility_display_process_id_ != call.process_id() ||
                compatibility_display_surface_.width != geometry.width ||
                compatibility_display_surface_.height != geometry.height) {
                compatibility_display_surface_ = { };
                compatibility_display_process_id_ = call.process_id();
                compatibility_display_surface_.width = geometry.width;
                compatibility_display_surface_.height = geometry.height;
                compatibility_display_surface_.pixels.assign(
                    geometry.pixel_count(), 0xff000000U);
            }
            binding.display_surface = &compatibility_display_surface_;
        }
    }
    if (binding.display_surface)
        binding.surface_identity = binding.display_surface->identity;
    return binding;
}

GlesRenderTargetKey OpenGlesHle::render_target_key(std::uint32_t surface) const
{
    const auto found = surfaces_.find(surface);
    if (found != surfaces_.end() && found->second.backing_identifier) {
        const auto backing =
            surface_store_->find(*found->second.backing_identifier);
        if (backing)
            return { 0, backing->provenance.publication_sequence };
    }
    return { renderer_owner_, surface };
}

void OpenGlesHle::flush_surface_frame_async(UserlandHleCall& call,
    std::uint32_t surface,
    std::function<void(UserlandHleCall&, bool)> completed)
{
    if (program_flush_failed_) {
        completed(call, false);
        return;
    }
    auto& state = surfaces_.at(surface);
    constexpr std::size_t limit = 64U * 1024U * 1024U;
    const auto count = std::max<std::uint64_t>(
        static_cast<std::uint64_t>(state.width) * state.height,
        display_ ? display_->geometry().pixel_count() : 0);
    if (!count || count > limit / sizeof(std::uint32_t)) {
        completed(call, false);
        return;
    }
    const auto bytes = static_cast<std::size_t>(count) * sizeof(std::uint32_t);
    std::shared_ptr<SyncLease> lease;
    std::function<bool(DisplayFrame&)> execute;
    HostCompletion ready;
    std::shared_ptr<HostSurface> read_source;
    try {
        auto credit = reserve_gles_host_preparation(bytes);
        if (!credit) {
            lease = program_wait(call);
            call.suspend_for_host(
                [bytes] { return gles_host_preparation_capacity(bytes); },
                [this, lease, surface, completed](UserlandHleCall& resumed) {
                    lease->consume();
                    flush_surface_frame_async(resumed, surface, completed);
                });
            return;
        }
        const auto profile =
            application_display_for_process(shared_state_, call.process_id());
        const auto compatibility =
            profile && profile->kind != ApplicationDisplayMode::Native;
        if (compatibility && state.pixels.size() !=
                static_cast<std::size_t>(state.width) * state.height)
            state.pixels.assign(
                static_cast<std::size_t>(state.width) * state.height, 0xff000000U);
        auto captured = compatibility
            ? DisplayFrame { state.width, state.height, 0, state.pixels }
            : display_ ? display_->capture_frame() : DisplayFrame { };
        if (!captured.width || !captured.height)
            return completed(call, false);
        auto frame = std::make_shared<DisplayFrame>(captured.width, captured.height,
            0, std::move(captured.pixels), std::move(captured.host_surface));
        frame->presentation_lease = std::move(captured.presentation_lease);
        read_source = frame->host_surface;
        auto binding = RenderTargetBinding { };
        binding.kind = RenderTargetKind::Display;
        binding.key = render_target_key(surface);
        binding.display_surface = &state;
        binding.surface_identity = state.identity;
        // Only owned host data/leases cross. Match snapshot()+synchronize,
        // without invoking the display materializer on the core.
        execute = [renderer = renderer_, frame, credit,
                      lifetime = renderer_lifetime_, key = binding.key](
                      DisplayFrame& output) {
            if (frame->host_surface) {
                if (!renderer->read_surface(*frame->host_surface, output))
                    return false;
            } else {
                output = std::move(*frame);
            }
            return renderer->synchronize(output, key);
        };
        ready = [this, binding, owner = renderer_owner_, profile, completed](
                    UserlandHleCall& resumed,
                    const std::shared_ptr<GlesWorkResult>& result) {
            bool succeeded = false;
            try {
                if (result && result->succeeded() && owner == renderer_owner_ &&
                    binding_live(binding)) {
                    succeeded = true;
                    if (display_ && display_write_allowed(resumed)) {
                        auto pixels = std::move(result->frame.pixels);
                        if (profile && profile->kind != ApplicationDisplayMode::Native) {
                            pixels = compose_application_display_pixels(*profile,
                                { result->frame.width, result->frame.height },
                                display_->geometry(), pixels);
                            if (pixels.empty())
                                succeeded = false;
                        }
                        if (succeeded)
                            display_->replace_pixels(
                                std::move(pixels), resumed.process_id());
                    }
                    if (succeeded)
                        binding.display_surface->refreshed_textures.clear();
                }
            } catch (...) {
                succeeded = false;
            }
            completed(resumed, succeeded);
        };
    } catch (const std::bad_alloc&) {
        if (lease) {
            lease->cancelled = true;
            if (lease->ready())
                lease->consume();
        }
        completed(call, false);
        return;
    }
    submit_host_work_async(call, bytes, std::move(execute), std::move(ready),
        { }, std::move(read_source));
}


std::optional<DisplayFrame> OpenGlesHle::render_target(
    UserlandHleCall& call, const RenderTargetBinding& binding)
{
    static_cast<void>(call);
    if (binding.display_surface != nullptr) {
        auto& surface = *binding.display_surface;
        if (surface.width == 0U || surface.height == 0U)
            return std::nullopt;
        const auto expected =
            static_cast<std::size_t>(surface.width) * surface.height;
        if (surface.pixels.size() != expected)
            surface.pixels.assign(expected, 0xff000000U);
        return DisplayFrame { surface.width, surface.height, 0,
            surface.pixels };
    }
    if (binding.kind == RenderTargetKind::Framebuffer ||
        (binding.kind == RenderTargetKind::Pixmap && renderer_->accelerated() &&
            !renderer_->software_fallback_allowed())) {
        if (!binding.host_surface)
            return std::nullopt;
        const auto descriptor = binding.host_surface->descriptor();
        if (renderer_->accelerated()) {
            // Native renderers already own the authoritative image after the
            // first upload. Carry the HostSurface across the renderer boundary
            // so it can compare CPU/GPU generations without copying the full
            // CPU shadow for every draw. Software backends retain the owning
            // pixel frame below.
            return DisplayFrame { descriptor.width, descriptor.height, 0, { },
                binding.host_surface };
        }
        auto mapping = binding.host_surface->map_cpu(false);
        const auto& frame = mapping.frame();
        if (frame.width != descriptor.width ||
            frame.height != descriptor.height ||
            frame.pixels.size() != static_cast<std::size_t>(descriptor.width) *
                                       descriptor.height) {
            return std::nullopt;
        }
        return frame;
    }
    if (const auto* surface = binding.pixmap_surface) {
        if (surface->width == 0 || surface->height == 0 ||
            surface->pixels.size() !=
                static_cast<std::size_t>(surface->width) * surface->height) {
            return std::nullopt;
        }
        return DisplayFrame { surface->width, surface->height, 0,
            surface->pixels };
    }
    return display_ ? std::optional<DisplayFrame> { display_->snapshot() }
                    : std::nullopt;
}

bool OpenGlesHle::commit_render_target(UserlandHleCall& call,
    const RenderTargetBinding& binding, DisplayFrame frame)
{
    if (binding.backing_identifier) {
        const auto backing = surface_store_->find(*binding.backing_identifier);
        if (!backing || frame.width != backing->width ||
            frame.height != backing->height ||
            frame.pixels.size() !=
                static_cast<std::size_t>(backing->width) * backing->height ||
            !surface_store_->write_argb(
                call.memory(), *binding.backing_identifier, frame.pixels)) {
            return false;
        }
    } else if (binding.kind == RenderTargetKind::Framebuffer &&
               !resources_.commit_texture_render_target(
                   binding.framebuffer_texture, 0U, frame.pixels)) {
        return false;
    }
    if (auto* surface = binding.pixmap_surface) {
        if (frame.width != surface->width || frame.height != surface->height ||
            frame.pixels.size() !=
                static_cast<std::size_t>(surface->width) * surface->height) {
            return false;
        }
        surface->pixels = std::move(frame.pixels);
        surface->backing_cpu_generation =
            binding.host_surface ? binding.host_surface->cpu_generation() : 0U;
        surface->dirty = false;
        return true;
    }
    if (binding.kind == RenderTargetKind::Framebuffer)
        return binding.host_surface != nullptr;
    if (binding.display_surface != nullptr) {
        auto& surface = *binding.display_surface;
        if (frame.width != surface.width || frame.height != surface.height ||
            frame.pixels.size() !=
                static_cast<std::size_t>(surface.width) * surface.height) {
            return false;
        }
        surface.pixels = std::move(frame.pixels);
        surface.dirty = false;
        if (!display_ || !display_write_allowed(call))
            return true;
        const auto profile =
            application_display_for_process(shared_state_, call.process_id());
        auto pixels = surface.pixels;
        if (profile && profile->kind != ApplicationDisplayMode::Native) {
            pixels = compose_application_display_pixels(*profile,
                { surface.width, surface.height }, display_->geometry(),
                pixels);
            if (pixels.empty())
                return false;
        }
        display_->replace_pixels(std::move(pixels), call.process_id());
        return true;
    }
    if (!display_)
        return false;
    if (display_write_allowed(call)) {
        display_->replace_pixels(std::move(frame.pixels), call.process_id());
    }
    return true;
}

std::shared_ptr<HostSurface> OpenGlesHle::acquire_compatibility_surface(
    HostSurfaceDescriptor descriptor)
{
    const auto matches = [&descriptor](
                             const std::shared_ptr<HostSurface>& surface) {
        if (!surface)
            return false;
        const auto candidate = surface->descriptor();
        return candidate.width == descriptor.width &&
               candidate.height == descriptor.height &&
               candidate.bytes_per_row == descriptor.bytes_per_row &&
               candidate.pixel_format == descriptor.pixel_format &&
               candidate.kind == descriptor.kind;
    };
    while (compatibility_surfaces_.size() < compatibility_surface_ring_size) {
        auto surface = renderer_->create_surface(
            { renderer_owner_, compatibility_surface_namespace |
                                   next_compatibility_surface_++ },
            descriptor);
        if (!surface)
            return { };
        compatibility_surfaces_.push_back(std::move(surface));
    }
    for (std::size_t attempt = 0; attempt < compatibility_surfaces_.size();
        ++attempt) {
        const auto index =
            compatibility_surface_index_ % compatibility_surfaces_.size();
        compatibility_surface_index_ =
            (index + 1U) % compatibility_surfaces_.size();
        const auto& candidate = compatibility_surfaces_[index];
        if (matches(candidate) && !candidate->presentation_leased())
            return candidate;
    }
    auto surface = renderer_->create_surface(
        { renderer_owner_,
            compatibility_surface_namespace | next_compatibility_surface_++ },
        descriptor);
    if (surface)
        compatibility_surfaces_.push_back(surface);
    return surface;
}

void OpenGlesHle::draw(UserlandHleCall& call, bool indexed,
    const FrameDrawPredecessor* predecessor)
{
    auto* context = current_context(call);
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    auto mode = call.argument(0);
    if (!GlesPrimitiveAssembler::supports(mode)) {
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    const auto first =
        indexed ? 0 : static_cast<std::int32_t>(call.argument(1));
    const auto count =
        static_cast<std::int32_t>(call.argument(indexed ? 1U : 2U));
    if (first < 0 || count < 0) {
        set_gl_error(call, gles_abi::invalid_value);
        return;
    }
    if (count == 0)
        return;
    if (static_cast<std::uint32_t>(count) > gles_abi::maximum_draw_vertices) {
        set_gl_error(call, gles_abi::out_of_memory);
        return;
    }
    const auto enabled = [&](std::uint32_t capability) {
        const auto flag = ContextState::draw_flag(capability);
        return jit_draws_ && flag != 0 ? (context->draw_flags & flag) != 0
                                       : context->enabled_capabilities.contains(capability);
    };
    const auto* program = programs_.program(context->current_program);
    std::optional<GlesProgramDraw> program_draw;
    if (program && program->linked && program->native_execution &&
        (!program_renderer_ ||
            !program_renderer_->contains(context->current_program))) {
        restore_program_for_draw(call, indexed);
        return;
    }
    if (program && program->linked && program->native_execution) {
        program_draw.emplace();
        program_renderer_->acquire_scratch(*program_draw);
        program_draw->program = context->current_program;
        program_draw->vertex_count = static_cast<std::uint32_t>(count);
        constexpr auto units = gles_abi::programmable_texture_unit_count;
        program_draw->samplers = program->samplers;
        auto& cache = context->draw_cache;
        if (cache.sampler_program != context->current_program ||
            cache.samplers != program->sampler_revision ||
            cache.textures != context->texture_revision) {
            cache.bindings.fill(0);
            for (std::size_t unit = 0; unit < units; ++unit) {
                if (program->samplers.test(unit))
                    cache.bindings[unit] = context->texture_2d(context->texture_units[unit]);
                if (program->samplers.test(units + unit))
                    cache.bindings[units + unit] = context->texture_cube(context->texture_units[unit]);
            }
            cache.sampler_program = context->current_program;
            cache.samplers = program->sampler_revision;
            cache.textures = context->texture_revision;
        }
        program_draw->textures = cache.bindings;
        program_draw->state = program;
        const auto fb = context->framebuffers.find(context->bound_framebuffer);
        program_draw->stencil_attachment = fb != context->framebuffers.end() &&
                                           fb->second.stencil_renderbuffer != 0;
        if (program_draw->stencil_attachment) {
            const auto& buffer = context->sharegroup->renderbuffers.at(fb->second.stencil_renderbuffer);
            program_draw->stencil_identity = buffer.stencil_identity;
            program_draw->stencil_clears = buffer.stencil_clears;
        }
        program_draw->depth_function = context->depth_function;
    }
    const auto programmable =
        program_draw ? std::nullopt : programmable_draw_state(*context);
    if (context->current_program != 0U && !programmable && !program_draw) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    if (predecessor && programmable && programmable->framebuffer_fetch) {
        // The draw implicitly samples its destination. Use the normal
        // preparation boundary after the preceding writer has completed.
        const auto completion = predecessor->completion;
        call.suspend_for_host([completion] { return completion->ready(); },
            [this, indexed](UserlandHleCall& resumed) {
                await_graphics_call(resumed, [this, indexed](UserlandHleCall& ready) {
                    draw(ready, indexed);
                });
            }, completion->sequence());
        return;
    }
    std::vector<GlesRasterVertex> transient;
    const bool small = jit_draws_ && !program_draw &&
        static_cast<std::size_t>(count) <= scratch_limit;
    auto& vertices = small ? vertex_scratch_.front() : transient;
    if (small && !vertices.capacity())
        vertices.swap(vertex_scratch_.back());
    vertices.clear();
    const auto index_type = indexed ? call.argument(2) : 0;
    if (indexed && index_type != gles_abi::unsigned_byte &&
        index_type != gles_abi::unsigned_short) {
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    const auto index_size = index_type == gles_abi::unsigned_short ? 2U : 1U;
    const auto index_pointer = indexed ? call.argument(3) : 0;
    const auto element_buffer_name =
        context->vertex_arrays().bound_element_array_buffer;
    const auto* element_buffer = indexed && element_buffer_name != 0
                                     ? resources_.buffer(element_buffer_name)
                                     : nullptr;
    if (element_buffer && element_buffer->mapped_address != 0) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    std::optional<LightingDraw> lighting;
    if (!programmable && !program_draw &&
        context->enabled_capabilities.contains(gles_abi::lighting)) {
        lighting.emplace(*context, mode);
        if (lighting->two_side)
            lighting->back_colors.reserve(static_cast<std::size_t>(count));
    }
    const auto vertex_count = static_cast<std::uint32_t>(count);
    ClientBytes client_indices;
    std::span<const std::byte> indices;
    try {
        const auto size = vertex_count * index_size;
        if (indexed && element_buffer) {
            if (index_pointer > element_buffer->bytes.size() ||
                size > element_buffer->bytes.size() - index_pointer)
                return set_gl_error(call, gles_abi::invalid_operation);
            indices = std::span { element_buffer->bytes }.subspan(
                index_pointer, size);
        } else if (indexed && size > client_indices.local.size() && size <= 65536U) {
            index_scratch_.resize(size);
            if (!call.memory().copy_out(index_pointer, index_scratch_))
                return set_gl_error(call, gles_abi::invalid_operation);
            indices = index_scratch_;
        } else if (indexed) {
            if (!client_indices.load(call.memory(), index_pointer, size))
                return set_gl_error(call, gles_abi::invalid_operation);
            indices = client_indices.bytes;
        }
        if (!program_draw)
            vertices.reserve(vertex_count);
        else if (indexed)
            program_draw->indices.reserve(vertex_count);
    } catch (const std::bad_alloc&) {
        return set_gl_error(call, gles_abi::out_of_memory);
    }
    const auto index_at = [&](std::uint32_t item) {
        if (!indexed)
            return static_cast<std::uint32_t>(first) + item;
        const auto offset = item * index_size;
        auto value = std::to_integer<std::uint32_t>(indices[offset]);
        if (index_size == 2)
            value |= std::to_integer<std::uint32_t>(indices[offset + 1]) << 8U;
        return value;
    };
    if (program_draw) {
        if (indexed) {
            auto& cache = index_cache_;
            const bool cacheable = element_buffer && element_buffer->revision && vertex_count <= 8192;
            if (cacheable && cache.revision == element_buffer->revision &&
                cache.offset == index_pointer && cache.type == index_type &&
                cache.indices.size() == vertex_count) {
                program_draw->indices.assign(cache.indices.begin(), cache.indices.end());
                program_draw->minimum_index = cache.minimum;
                program_draw->maximum_index = cache.maximum;
            } else {
                auto minimum = std::numeric_limits<std::uint16_t>::max();
                std::uint16_t maximum = 0;
                for (std::uint32_t item = 0; item < vertex_count; ++item) {
                    const auto index = static_cast<std::uint16_t>(index_at(item));
                    program_draw->indices.push_back(index);
                    minimum = std::min(minimum, index);
                    maximum = std::max(maximum, index);
                }
                program_draw->minimum_index = minimum;
                program_draw->maximum_index = maximum;
                if (cacheable) {
                    cache.indices.assign(program_draw->indices.begin(), program_draw->indices.end());
                    cache.revision = element_buffer->revision;
                    cache.offset = index_pointer;
                    cache.type = index_type;
                    cache.minimum = minimum;
                    cache.maximum = maximum;
                }
            }
        }
    } else {
        auto minimum = index_at(0);
        auto maximum = minimum;
        if (indexed) {
            for (std::uint32_t item = 1; item < vertex_count; ++item) {
                const auto index = index_at(item);
                minimum = std::min(minimum, index);
                maximum = std::max(maximum, index);
            }
        } else {
            maximum += vertex_count - 1;
        }
        const VertexInputs inputs { call.memory(), *context,
            programmable ? &*programmable : nullptr, lighting ? &*lighting : nullptr,
            minimum, maximum };

        // Store one-based offsets into the reserved output, decoding sparse
        // ranges lazily so unused indices never require a valid vertex.
        std::array<std::uint32_t, 32> decoded { };
        const auto range = maximum - minimum + 1;
        // Two-sided lighting appends a back color for each output vertex,
        // including repeated indices. Do not skip those shade calls.
        const bool reuse = !(lighting && lighting->two_side) &&
            indexed && range < vertex_count && range <= decoded.size();
        for (std::uint32_t item = 0; item < vertex_count; ++item) {
            const auto index = index_at(item);
            if (reuse && decoded[index - minimum]) {
                vertices.push_back(vertices[decoded[index - minimum] - 1]);
                continue;
            }
            const auto vertex = read_vertex(call, *context, index, inputs,
                lighting ? &*lighting : nullptr);
            if (!vertex)
                return set_gl_error(call, gles_abi::invalid_operation);
            vertices.push_back(*vertex);
            if (reuse)
                decoded[index - minimum] = item + 1;
        }
    }
    if (lighting && lighting->two_side)
        lighting->select_faces(vertices, mode);
    if (program_draw && !prepare_program_attributes(
            call, *context, static_cast<std::uint32_t>(first), *program_draw)) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    if ((program_draw ? static_cast<std::size_t>(count) : vertices.size()) <
        GlesPrimitiveAssembler::minimum_vertex_count(mode))
        return;
    auto binding = predecessor ? std::optional { predecessor->binding }
                               : resolve_render_target(call, *context, true);
    if (!binding) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    if (!program_draw) {
        for (std::size_t i = 0; i < gles_abi::texture_unit_count; ++i) {
            const auto& unit = context->texture_units[i];
            if (programmable ? !programmable->sampled_textures[i]
                             : !unit.texture_rectangle_enabled && !unit.texture_2d_enabled)
                continue;
            const auto rectangle = programmable ? programmable->rectangle_textures[i]
                                                : unit.texture_rectangle_enabled;
            const auto* texture = resources_.texture(rectangle ? unit.bound_texture_rectangle
                                                               : context->texture_2d(unit));
            if (texture && texture->levels.contains(0) && texture->levels.at(0).publication_failed)
                return set_gl_error(call, gles_abi::invalid_operation);
        }
    }
    if (program_draw) {
        binding->stencil_attachment = program_draw->stencil_attachment;
        // Apply guest ES2 completeness before choosing resident or captured
        // sampling. A zero name binds the opaque-black incomplete texture.
        for (std::size_t unit = 0; unit < program_draw->textures.size(); ++unit) {
            auto& name = program_draw->textures[unit];
            const auto* texture = name ? resources_.texture(name) : nullptr;
            if (!texture)
                continue;
            if (!texture->sampling_complete(unit >= gles_abi::programmable_texture_unit_count))
                name = 0;
            else if (texture->levels.at(0).publication_failed)
                return set_gl_error(call, gles_abi::invalid_operation);
        }
    }
    if (!pending_targets_.empty()) {
        auto* dependency = program_draw
            ? prepare_resident_samples(*binding, *context, *program_draw)
            : pending_target(binding->key);
        if (!program_draw && !dependency) {
            for (std::size_t i = 0; i < gles_abi::texture_unit_count; ++i) {
                const auto& unit = context->texture_units[i];
                if (programmable ? !programmable->sampled_textures[i]
                                 : !unit.texture_rectangle_enabled && !unit.texture_2d_enabled)
                    continue;
                const auto rectangle = programmable ? programmable->rectangle_textures[i]
                                                    : unit.texture_rectangle_enabled;
                dependency = pending_texture(rectangle ? unit.bound_texture_rectangle
                                                       : context->texture_2d(unit));
                if (dependency)
                    break;
            }
        }
        if (dependency) {
            await_program_flush(call, [this, indexed](UserlandHleCall& resumed) {
                draw(resumed, indexed);
            }, FlushScope::Context, dependency->binding.key);
            return;
        }
    }
    // Display inputs carry owned pixels or a native content lease. Both
    // rendering paths read native input on the worker before drawing.
    const auto capture_display = !binding->host_surface &&
                                 !binding->display_surface && display_;
    auto target = capture_display ? std::optional { display_->capture_frame() }
                                 : render_target(call, *binding);
    if (!target) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    if (program_draw && !pending_targets_.empty()) {
        if (const auto* oldest = eviction_candidate(binding->key, target->width, target->height)) {
            performance_counters().record_gles_sync(PerfGlesSync::ResidentPublishEvict);
            await_program_flush(call, [this, indexed](UserlandHleCall& resumed) {
                draw(resumed, indexed);
            }, FlushScope::Context, oldest->binding.key);
            return;
        }
    }
    auto& cache = context->draw_cache;
    const auto samples = context->framebuffer_samples(context->bound_framebuffer);
    std::optional<GlesRasterState> fixed_state;
    auto& state = program_draw ? cache.state : fixed_state.emplace();
    if (!program_draw || cache.raster != context->raster_revision ||
        cache.width != target->width || cache.height != target->height ||
        cache.samples != samples || cache.state.resource_owner != renderer_owner_ ||
        cache.state.render_target_inverted_vertical != binding->inverted_vertical ||
        cache.state.render_target_premultiplied != binding->premultiplied) {
        if (program_draw) {
            state.polygon_factor = state.polygon_units = 0;
            cache.raster = context->raster_revision;
            cache.width = target->width;
            cache.height = target->height;
            cache.samples = samples;
        }
        const auto viewport = context->raster_box(context->viewport);
        const auto viewport_width =
            viewport[2] > 0
                ? static_cast<std::uint32_t>(viewport[2])
                : target->width;
        const auto viewport_height =
            viewport[3] > 0
                ? static_cast<std::uint32_t>(viewport[3])
                : target->height;
        state.resource_owner = renderer_owner_;
        state.viewport_x = viewport[0];
        state.viewport_y = viewport[1];
        state.viewport_width = viewport_width;
        state.viewport_height = viewport_height;
        state.resources = &resources_;
        if (!programmable && !program_draw && context->client_api == 1U &&
            enabled(gles_abi::alpha_test))
            state.alpha_test = context->alpha_test;
        state.blend_enabled =
            enabled(gles_abi::blend);
        state.cull_enabled =
            enabled(gles_abi::cull_face);
        state.scissor_enabled =
            enabled(gles_abi::scissor_test);
        state.scissor_box = context->raster_box(context->scissor_box);
        state.color_mask = context->color_mask;
        state.blend_alpha = context->blend_alpha;
        if (context->enabled_capabilities.contains(gles_abi::polygon_offset_fill)) {
            state.polygon_factor = context->polygon_factor;
            state.polygon_units = context->polygon_units;
        }
        state.blend_source = context->blend_source;
        state.blend_destination = context->blend_destination;
        state.blend_equation_rgb = context->blend_equation_rgb;
        state.blend_equation_alpha = context->blend_equation_alpha;
        state.cull_mode = context->cull_mode;
        state.front_face = context->front_face;
        state.line_width = context->line_width *
            (samples ? 2.0F : 1.0F);
        state.depth.range_near = context->depth_range_near;
        state.depth.range_far = context->depth_range_far;
        state.render_target_inverted_vertical = binding->inverted_vertical;
        state.render_target_premultiplied = binding->premultiplied;
    }
    if (program_draw) {
        if (!program_renderer_->initialized())
            return set_gl_error(call, gles_abi::invalid_operation);
        // Native shaders use their reflected sampler banks. Do not rebuild
        // the fixed-function texture environments or retain a guest pointer.
        for (const auto name : program_draw->textures) {
            if (!name)
                continue;
            const auto* texture = resources_.texture(name);
            if (!texture)
                continue;
            const auto base = texture->levels.find(0U);
            if (base == texture->levels.end())
                continue;
            const auto& image = base->second;
            const auto source = image.surface_id
                ? surface_store_->texture_source(*image.surface_id).surface : image.host_surface;
            if (!source && !image.surface_id)
                continue;
            const auto writer = source ? source->writer() : nullptr;
            if (writer && !writer->ready()) {
                const auto lease = program_wait(call);
                call.suspend_for_host([writer] { return writer->ready(); },
                    [this, lease, indexed](UserlandHleCall& resumed) {
                        lease->consume();
                        await_graphics_call(resumed, [this, indexed](UserlandHleCall& ready) {
                            draw(ready, indexed);
                        });
                    }, writer->sequence());
                return;
            }
            if (writer && !writer->succeeded())
                return set_gl_error(call, gles_abi::invalid_operation);
            if (image.surface_id) {
                const auto error = resources_.refresh_surface_texture(call.memory(), name, *surface_store_);
                if (error != gles_abi::no_error)
                    return set_gl_error(call, error);
            }
        }
        const auto* depth = current_depth_buffer(call, *context);
        program_draw->depth_test = depth && enabled(gl_depth_test);
        program_draw->depth_write = depth && context->depth_mask;
        state.depth.attachment = depth ? depth->identity : nullptr;
        state.depth.clears = depth ? depth->clears : nullptr;
        execute_program_draw(call, *binding, std::move(*target),
            std::move(*program_draw), mode, state, indexed);
        // Only queued draws and the guest object own attachment lifetimes.
        state.depth.attachment.reset();
        state.depth.clears.reset();
        return;
    }
    if (const auto* depth = current_depth_buffer(call, *context)) {
        state.depth.attachment = depth->identity;
        state.depth.clears = depth->clears;
        state.depth.test = enabled(gl_depth_test);
        state.depth.write = context->depth_mask;
        state.depth.function = context->depth_function;
    }
    if (programmable) {
        state.filter = programmable->filter;
        state.fragment_operation = programmable->fragment_operation;
        state.fragment_operation_texture_unit =
            programmable->fragment_operation_texture_unit;
    }
    auto* pixmap_surface = binding->pixmap_surface;
    for (std::size_t unit_index = 0; unit_index < state.texture_units.size();
        ++unit_index) {
        const auto& unit = context->texture_units[unit_index];
        const bool rectangle_enabled = programmable ? programmable->rectangle_textures[unit_index]
                                                    : unit.texture_rectangle_enabled;
        auto& raster_unit = state.texture_units[unit_index];
        raster_unit.enabled =
            programmable ? programmable->sampled_textures[unit_index]
                           : rectangle_enabled || unit.texture_2d_enabled;
        raster_unit.rectangle = rectangle_enabled;
        raster_unit.projected =
            programmable && programmable->projected_textures[unit_index];
        raster_unit.environment =
            programmable ? programmable->texture_environments[unit_index]
                         : unit.texture_environment;
        raster_unit.texture = rectangle_enabled ? unit.bound_texture_rectangle
                                                : context->texture_2d(unit);
        raster_unit.samples_render_target =
            state.fragment_operation !=
                GlesFragmentOperation::TextureEnvironment &&
            unit_index == state.fragment_operation_texture_unit &&
            binding->framebuffer_texture != 0U &&
            raster_unit.texture == binding->framebuffer_texture;
        if (programmable && programmable->framebuffer_fetch &&
            unit_index == state.fragment_operation_texture_unit) {
            raster_unit.texture = 0U;
            raster_unit.samples_render_target = true;
            raster_unit.framebuffer_fetch = true;
            continue;
        }
        if (!raster_unit.enabled)
            continue;
        bool refresh_shared_image = false;
        if (const auto* texture = resources_.texture(raster_unit.texture)) {
            const auto level = texture->levels.find(0U);
            if (context->client_api == 1U && level != texture->levels.end())
                raster_unit.base_format = level->second.base_format();
            const auto [source, client_written] = level == texture->levels.end()
                ? SurfaceStore::TextureSource { }
                : level->second.surface_id
                    ? surface_store_->texture_source(*level->second.surface_id)
                    : SurfaceStore::TextureSource { level->second.host_surface };
            // A retained pixmap can sample the same texture name for many
            // draws while a separate producer rewrites its CoreSurface.
            // The destination's reload boundary says nothing about that source.
            if (source && level->second.surface_id) {
                const auto& image = level->second;
                refresh_shared_image = client_written ||
                    surface_is_yuv422(source->descriptor().pixel_format) ||
                    source != image.host_surface ||
                    image.host_generation != std::max(source->cpu_generation(),
                        source->gpu_generation());
            }
            const auto writer = source ? source->writer() : nullptr;
            if (writer && !writer->ready()) {
                const auto lease = program_wait(call);
                call.suspend_for_host([writer] { return writer->ready(); },
                    [this, lease, indexed](UserlandHleCall& resumed) {
                        lease->consume();
                        await_graphics_call(resumed,
                            [this, indexed](UserlandHleCall& ready) {
                                draw(ready, indexed);
                            });
                    }, writer->sequence());
                return;
            }
            if (writer && !writer->succeeded()) {
                set_gl_error(call, gles_abi::invalid_operation);
                return;
            }
        }
        if (refresh_shared_image || pixmap_surface == nullptr ||
            !pixmap_surface->refreshed_textures.contains(raster_unit.texture)) {
            const auto refresh_error = resources_.refresh_surface_texture(
                call.memory(), raster_unit.texture, *surface_store_);
            if (refresh_error != gles_abi::no_error) {
                set_gl_error(call, refresh_error);
                return;
            }
            if (pixmap_surface != nullptr)
                pixmap_surface->refreshed_textures.insert(raster_unit.texture);
        }
    }
    const auto native_target = binding->host_surface && renderer_->accelerated() &&
                               !renderer_->software_fallback_allowed();
    if ((!binding->host_surface || native_target) &&
        GlesFrameDraw::can_snapshot(*target)) {
        draw_frame_async(call, *context, *binding, *target, std::move(vertices),
            mode, state, indexed, predecessor ? predecessor->completion : nullptr);
        return;
    }
    const auto target_key = binding->key;
    const auto surface_target = binding->host_surface != nullptr;
    if (!surface_target) {
        renderer_->invalidate(target_key);
    }
    performance_counters().record_draw();
    auto rendered = renderer_->draw(*target, target_key, vertices, mode, state);
    const auto native_rendered =
        rendered && surface_target && renderer_->accelerated() &&
        renderer_->failure_reason() == PerfFallbackReason::None;
    if (native_rendered) {
        static_cast<void>(binding->host_surface->mark_gpu_write());
        if (binding->framebuffer_texture != 0U) {
            resources_.update_texture_render_target_generation(
                binding->framebuffer_texture, 0U);
        }
        return;
    }
    if (rendered && !surface_target) {
        rendered = renderer_->synchronize(*target, target_key);
    }
    if (!rendered ||
        !commit_render_target(call, *binding, std::move(*target))) {
        set_gl_error(call, gles_abi::invalid_operation);
    }
}

void OpenGlesHle::register_eagl(UserlandHleRegistry& registry)
{
    // Drawable queries call the firmware's Objective-C runtime.
    for (const auto symbol : { "_sel_registerName", "_objc_msgSend" })
        registry.register_guest_function("/libobjc.A.dylib", symbol);
    registry.register_guest_function(
        "/libobjc.A.dylib", "_class_createInstance");
    registry.register_guest_function("/libobjc.A.dylib", "_objc_getClass");
    registry.register_guest_data_symbol(
        std::string { opengles_image }, "_kEAGLContextPropertySharegroup");
    registry.register_guest_function(
        "/CoreFoundation.framework/CoreFoundation", "_CFDictionaryGetValue");
    // Resolve the native capability without patching its Objective-C entry.
    registry.register_guest_function(std::string { opengles_image },
        "-[EAGLContext GetMacroContextPrivate]");
    registry.register_guest_function(
        std::string { opengles_image }, "_EAGLGetCurrentMacroContextPrivate");
    registry.register_objc_instance_method(std::string { opengles_image },
        "EAGLContext",
        "initWithAPI:properties:", "-[EAGLContext initWithAPI:properties:]",
        [this](UserlandHleCall& call) {
            const auto object = call.argument(0);
            const auto api = call.argument(2);
            if (object == 0U || (api != 1U && api != 2U)) {
                call.set_return(0U);
                return;
            }
            const auto process_id = call.process_id();
            if (!eagl_context_abi_)
                eagl_context_abi_ = detect_eagl_context_abi(call);
            if (*eagl_context_abi_ == EaglContextAbi::HostManagedPublicAbi) {
                if (eagl_contexts_.contains({ process_id, object })) {
                    call.set_return(object);
                    return;
                }
                const auto initialize = [this, process_id, object, api](
                                            UserlandHleCall& ready,
                                            std::uint32_t group) {
                    auto state = default_context_state(api);
                    if (group != 0U) {
                        const auto found = std::ranges::find_if(
                            contexts_, [group](const auto& entry) {
                                return entry.second.sharegroup->object == group;
                            });
                        if (found == contexts_.end() ||
                            found->second.client_api != api) {
                            ready.set_return(0U);
                            return;
                        }
                        state.sharegroup = found->second.sharegroup;
                    }
                    const auto handle = next_context_++;
                    contexts_.emplace(handle, std::move(state));
                    eagl_contexts_[{ process_id, object }] = handle;
                    ready.set_return(object);
                };
                // The public sharegroup initializer forwards its group in
                // the firmware's context properties dictionary.
                const auto properties = call.argument(3);
                const auto symbol =
                    call.symbol_address("_kEAGLContextPropertySharegroup");
                const auto key =
                    symbol ? call.memory().read32(*symbol) : std::nullopt;
                if (properties && key && *key) {
                    call.cpu().registers()[0] = properties;
                    call.cpu().registers()[1] = *key;
                    if (call.call_guest_function("_CFDictionaryGetValue",
                            [initialize](UserlandHleCall& result) {
                                initialize(result, result.argument(0));
                            }))
                        return;
                }
                initialize(call, 0U);
                return;
            }
            call.resume_original_persistently([this, process_id, api](
                                                  UserlandHleCall& completed) {
                const auto initialized_object = completed.argument(0);
                if (initialized_object == 0U)
                    return;
                const auto key = std::pair { process_id, initialized_object };
                // Firmware can make the new context current before init
                // returns. Reconcile that provisional mapping with the actual
                // GLI handle.
                const auto driver_context = dispatch_hle_->context_for_object(
                    completed, initialized_object);
                auto [entry, inserted] = eagl_contexts_.try_emplace(key);
                if (driver_context) {
                    entry->second = *driver_context;
                } else if (inserted) {
                    entry->second = next_context_++;
                    contexts_.emplace(
                        entry->second, default_context_state(api));
                }
                contexts_.at(entry->second).client_api = api;
            });
        });
    registry.register_objc_instance_method(std::string { opengles_image },
        "EAGLContext", "API", "-[EAGLContext API]",
        [this](UserlandHleCall& call) {
            if (eagl_context_abi_ != EaglContextAbi::HostManagedPublicAbi) {
                call.resume_original_persistently();
                return;
            }
            const auto object =
                eagl_contexts_.find({ call.process_id(), call.argument(0) });
            if (object == eagl_contexts_.end()) {
                call.resume_original_persistently();
                return;
            }
            const auto context = contexts_.find(object->second);
            if (context == contexts_.end()) {
                call.resume_original_persistently();
                return;
            }
            // The host-managed initializer has no firmware _private record.
            // Answer the public query from the context it created.
            call.set_return(context->second.client_api);
        });
    registry.register_objc_instance_method(std::string { opengles_image },
        "EAGLContext", "sharegroup", "-[EAGLContext sharegroup]",
        [this](UserlandHleCall& call) {
            const auto* context = eagl_context(call);
            if (eagl_context_abi_ != EaglContextAbi::HostManagedPublicAbi ||
                !context ||
                !eagl_contexts_.contains(
                    { call.process_id(), call.argument(0) })) {
                call.resume_original_persistently();
                return;
            }
            // The properties dictionary retains Objective-C objects. Allocate
            // a real guest instance while keeping driver storage on the host.
            const auto group = context->sharegroup;
            if (group->object) {
                call.set_return(group->object);
                return;
            }
            call.cpu().registers()[0] = call.intern_string("EAGLSharegroup");
            if (call.call_guest_function(
                    "_objc_getClass", [group](UserlandHleCall& resolved) {
                        if (!resolved.argument(0))
                            return;
                        resolved.cpu().registers()[1] = 0U;
                        if (!resolved.call_guest_function(
                                "_class_createInstance",
                                [group](UserlandHleCall& result) {
                                    group->object = result.argument(0);
                                }))
                            resolved.set_return(0U);
                    }))
                return;
            call.set_return(0U);
        });
    registry.register_objc_instance_method(std::string { opengles_image },
        "EAGLSharegroup", "APIs", "-[EAGLSharegroup APIs]",
        [this](UserlandHleCall& call) {
            const auto object = call.argument(0);
            if (object &&
                eagl_context_abi_ == EaglContextAbi::HostManagedPublicAbi) {
                for (const auto& [handle, context] : contexts_) {
                    if (context.sharegroup->object == object) {
                        call.set_return(context.client_api);
                        return;
                    }
                }
            }
            call.resume_original_persistently();
        });
    registry.register_objc_class_method(std::string { opengles_image },
        "EAGLContext",
        "setCurrentContext:", "+[EAGLContext setCurrentContext:]",
        [this](UserlandHleCall& call) {
            const auto process_id = call.process_id();
            const auto object = call.argument(2);
            if (!eagl_context_abi_)
                eagl_context_abi_ = detect_eagl_context_abi(call);
            if (*eagl_context_abi_ == EaglContextAbi::FirmwareMacroDispatch) {
                call.resume_original_persistently(
                    [this, process_id, object](UserlandHleCall& completed) {
                        if (completed.argument(0) == 0U)
                            return;
                        auto& current = thread(completed);
                        if (object == 0U) {
                            current.context = 0U;
                            sync_guest_frontend(completed.memory());
                            return;
                        }
                        const auto key = std::pair { process_id, object };
                        auto context = eagl_contexts_.find(key);
                        if (context == eagl_contexts_.end()) {
                            const auto driver =
                                dispatch_hle_->context_for_object(
                                    completed, object);
                            const auto handle =
                                driver ? *driver : next_context_++;
                            if (!driver)
                                contexts_.emplace(
                                    handle, default_context_state());
                            context = eagl_contexts_.emplace(key, handle).first;
                        }
                        current.context = context->second;
                        sync_guest_frontend(completed.memory());
                    });
                return;
            }
            auto& current = thread(call);
            const auto key = std::pair { process_id, object };
            const auto hle_context = eagl_contexts_.find(key);
            if (hle_context != eagl_contexts_.end()) {
                current.context = hle_context->second;
                sync_guest_frontend(call.memory());
                call.set_return(1U);
                return;
            }
            if (object == 0U) {
                const auto current_is_eagl = std::any_of(eagl_contexts_.begin(),
                    eagl_contexts_.end(), [&](const auto& entry) {
                        return entry.first.first == process_id &&
                               entry.second == current.context;
                    });
                if (current_is_eagl) {
                    current.context = 0U;
                    sync_guest_frontend(call.memory());
                    call.set_return(1U);
                    return;
                }
            }
            call.resume_original_persistently([this, process_id, object](
                                                  UserlandHleCall& completed) {
                if (completed.argument(0) == 0U)
                    return;
                auto& completed_thread = thread(completed);
                if (object == 0U) {
                    completed_thread.context = 0U;
                    sync_guest_frontend(completed.memory());
                    return;
                }

                // Older engines may reach the public EGL implementation
                // while EAGL switches context. Reuse that firmware-created
                // context when present; only bridge engines whose private
                // current-context path did not establish an HLE context.
                const auto current_is_eagl = std::any_of(eagl_contexts_.begin(),
                    eagl_contexts_.end(), [&](const auto& entry) {
                        return entry.first.first == process_id &&
                               entry.second == completed_thread.context;
                    });
                if (completed_thread.context != 0U && !current_is_eagl)
                    return;

                const auto eagl_key = std::pair { process_id, object };
                auto context = eagl_contexts_.find(eagl_key);
                if (context == eagl_contexts_.end()) {
                    const auto handle = next_context_++;
                    contexts_.emplace(handle, default_context_state());
                    context = eagl_contexts_.emplace(eagl_key, handle).first;
                }
                completed_thread.context = context->second;
                sync_guest_frontend(completed.memory());
            });
        });
    registry.register_objc_class_method(std::string { opengles_image },
        "EAGLContext", "currentContext", "+[EAGLContext currentContext]",
        [this](UserlandHleCall& call) {
            const auto& current_state = thread(call);
            const auto context = std::find_if(eagl_contexts_.begin(),
                eagl_contexts_.end(), [&](const auto& entry) {
                    return entry.first.first == call.process_id() &&
                           entry.second == current_state.context;
                });
            if (context == eagl_contexts_.end()) {
                call.resume_original_persistently();
                return;
            }
            call.set_return(context->first.second);
        });
    const auto register_notification = [this, &registry](std::string selector,
                                           std::string symbol) {
        registry.register_objc_instance_method(std::string { opengles_image },
            "EAGLContext", std::move(selector), std::move(symbol),
            [this](UserlandHleCall& call) {
                const auto context =
                    std::pair { call.process_id(), call.argument(0) };
                if (!eagl_contexts_.contains(context)) {
                    call.resume_original_persistently();
                    return;
                }
                // The host renderer completes synchronously and the
                // IOMobileFramebuffer HLE owns swap ordering, so there is
                // no driver transaction token to forward.
                call.set_return(0U);
            });
    };
    register_notification("swapNotification:forTransaction:onLayer:",
        "-[EAGLContext swapNotification:forTransaction:onLayer:]");
    register_notification("sendNotification:forTransaction:onLayer:",
        "-[EAGLContext sendNotification:forTransaction:onLayer:]");
    registry.register_objc_instance_method(std::string { opengles_image },
        "EAGLContext", "renderbufferStorage:fromDrawable:",
        "-[EAGLContext renderbufferStorage:fromDrawable:]",
        [this](UserlandHleCall& call) {
            if (program_flush_failed_) {
                call.set_return(0U);
                return;
            }
            auto* context = eagl_context(call);
            if (context == nullptr ||
                call.argument(2) != gles_abi::renderbuffer ||
                context->bound_renderbuffer == 0U) {
                call.set_return(0U);
                return;
            }
            const auto geometry =
                display_geometry_for_process(shared_state_, call.process_id(),
                    display_ ? display_->geometry() : default_display_geometry);
            const auto drawable = call.argument(3);
            const auto renderbuffer_name = context->bound_renderbuffer;
            const auto renderbuffer =
                context->sharegroup->renderbuffers.find(renderbuffer_name);
            if (renderbuffer == context->sharegroup->renderbuffers.end()) {
                call.set_return(0U);
                return;
            }
            const auto context_id = context->identity;
            const auto renderbuffer_id = renderbuffer->second.identity;
            const auto previous_window = renderbuffer->second.native_window;
            if (previous_window != 0U) {
                renderbuffer->second.native_window = 0U;
                renderbuffer->second.pending_drawable_surface = 0U;
                renderbuffer->second.drawable_surface_id.reset();
            }
            const auto attach_drawable =
                [this, context_id, renderbuffer_id, renderbuffer_name, geometry,
                    drawable](UserlandHleCall& ready) {
                    if (drawable == 0U) {
                        enter_graphics_call(ready,
                            [this, context_id, renderbuffer_id,
                                renderbuffer_name](UserlandHleCall& detached) {
                                const auto found = std::ranges::find_if(
                                    contexts_, [&](const auto& entry) {
                                        return entry.second.identity ==
                                               context_id;
                                    });
                                if (found != contexts_.end()) {
                                    auto& target_context = found->second;
                                    const auto buffer =
                                        target_context.sharegroup->renderbuffers
                                            .find(renderbuffer_name);
                                    if (buffer != target_context.sharegroup
                                                      ->renderbuffers.end() &&
                                        buffer->second.identity ==
                                            renderbuffer_id) {
                                        refresh_renderbuffer_attachments(
                                            target_context, renderbuffer_name, 0);
                                        if (buffer->second.color_texture !=
                                            0U) {
                                            resources_.erase_texture(
                                                buffer->second.color_texture);
                                            buffer->second.color_texture = 0U;
                                        }
                                        buffer->second.width = 0U;
                                        buffer->second.height = 0U;
                                        buffer->second.depth.reset();
                                        buffer->second.display_oriented = false;
                                        buffer->second.drawable_viewport
                                            .reset();
                                        buffer->second.native_window = 0U;
                                        buffer->second
                                            .pending_drawable_surface = 0U;
                                        buffer->second.drawable_surface_id
                                            .reset();
                                    }
                                }
                                detached.set_return(1U);
                            });
                        return;
                    }
                    GuestDrawableGeometryReader::read(ready, drawable,
                        [this, context = context_id,
                            renderbuffer = renderbuffer_id, renderbuffer_name,
                            geometry](UserlandHleCall& completed,
                            std::optional<GuestDrawableGeometry>
                                drawable_geometry) {
                            const auto pixels = drawable_geometry
                                                    ? drawable_geometry->pixels
                                                    : geometry;
                            std::optional<DisplayViewport> viewport;
                            if (drawable_geometry && display_) {
                                const auto scale =
                                    shared_state_
                                        ? display_scale_factor(
                                              shared_state_->display_geometry,
                                              shared_state_
                                                  ->user_interface_geometry)
                                        : 1U;
                                const auto bounds = drawable_geometry->bounds;
                                viewport = fit_display_viewport(
                                    { bounds.width * scale,
                                        bounds.height * scale },
                                    display_->geometry());
                            }
                            const auto finish =
                                [this, context, renderbuffer, renderbuffer_name,
                                    pixels, viewport](UserlandHleCall& done,
                                    std::uint32_t window,
                                    std::uint32_t surface) {
                                    const auto identifier =
                                        core_surface_identifier(done, surface);
                                    const auto backing =
                                        identifier
                                            ? surface_store_->find(*identifier)
                                            : std::nullopt;
                                    complete_drawable_storage(done, context,
                                        renderbuffer, renderbuffer_name, pixels,
                                        viewport, window, surface,
                                        backing
                                            ? backing->provenance
                                                  .publication_sequence
                                            : 0U);
                                };
                            const auto window = GuestEaglWindow::open(completed,
                                drawable_geometry
                                    ? drawable_geometry->native_window
                                    : 0U);
                            if (!window) {
                                finish(completed, 0U, 0U);
                                return;
                            }
                            window->configure(completed,
                                [finish, address = window->address()](
                                    UserlandHleCall& configured, bool succeeded,
                                    std::uint32_t surface) {
                                    if (!succeeded) {
                                        configured.set_return(0U);
                                        return;
                                    }
                                    finish(configured, address, surface);
                                });
                        });
                };
            if (const auto previous =
                    GuestEaglWindow::open(call, previous_window)) {
                previous->release(call, attach_drawable);
                return;
            }
            attach_drawable(call);
        });
    registry.register_objc_instance_method(std::string { opengles_image },
        "EAGLContext",
        "presentRenderbuffer:", "-[EAGLContext presentRenderbuffer:]",
        [this](UserlandHleCall& call) {
            if (program_flush_failed_) {
                call.set_return(0U);
                return;
            }
            auto* context = eagl_context(call);
            if (context == nullptr ||
                call.argument(2) != gles_abi::renderbuffer ||
                context->bound_renderbuffer == 0U) {
                call.set_return(0U);
                return;
            }
            const auto framebuffer = context->presentation_framebuffer();
            if (!framebuffer) {
                call.set_return(0U);
                return;
            }
            const auto binding = resolve_render_target(call, *context, false, framebuffer);
            const auto& renderbuffer = context->sharegroup->renderbuffers.at(
                context->bound_renderbuffer);
            if (renderbuffer.native_window != 0U) {
                present_eagl_window_async(call, *context, binding);
                return;
            }
            if (!binding) {
                call.set_return(0U);
                return;
            }
            present_display_surface_async(call, context->identity,
                renderbuffer.identity, context->bound_renderbuffer, *binding,
                renderbuffer.drawable_viewport);
        });
    registry.register_objc_instance_method(std::string { opengles_image },
        "EAGLContext", "attachImage:toCoreSurface:invertedRender:",
        "-[EAGLContext attachImage:toCoreSurface:invertedRender:]",
        [this](UserlandHleCall& call) {
            auto* context = eagl_context(call);
            const auto target = call.argument(2);
            const auto inverted_render =
                static_cast<std::uint8_t>(call.argument(4)) != 0U;
            const auto identifier =
                core_surface_identifier(call, call.argument(3));
            if (context == nullptr || !identifier) {
                call.set_return(0U);
                return;
            }
            std::uint32_t texture { };
            if (target == gles_abi::texture_rectangle_apple ||
                target == gles_abi::texture_2d) {
                texture = active_texture(*context, target);
            } else if (target == gles_abi::renderbuffer &&
                       context->bound_framebuffer != 0U) {
                const auto framebuffer =
                    context->framebuffers.find(context->bound_framebuffer);
                if (framebuffer != context->framebuffers.end())
                    texture = framebuffer->second.color_texture;
            }
            if (texture == 0U) {
                call.set_return(0U);
                return;
            }
            // Guest texture row zero is the GL lower edge while host render
            // targets use top-left row order. A normal EAGL render reverses
            // target Y; invertedRender asks the driver for the opposite.
            const auto requires_vertical_flip = !inverted_render;
            const auto error = resources_.import_surface_texture(call.memory(),
                texture, *surface_store_, *identifier, requires_vertical_flip);
            if (error == gles_abi::no_error) {
                context->guest_capabilities =
                    open_gles_framebuffer_capabilities(
                        context->guest_capabilities);
            }
            call.set_return(error == gles_abi::no_error ? 1U : 0U);
        });
}

void OpenGlesHle::make_current(UserlandHleCall& call)
{
    if (!is_valid_display(call.argument(0))) {
        egl_error_ = egl_bad_display;
        call.set_return(egl_false);
        return;
    }
    const auto draw = call.argument(1);
    const auto read = call.argument(2);
    const auto context = call.argument(3);
    if ((context != 0 && !contexts_.contains(context)) ||
        (draw != 0 && !surfaces_.contains(draw)) ||
        (read != 0 && !surfaces_.contains(read))) {
        egl_error_ = context != 0 && !contexts_.contains(context)
                         ? egl_bad_context
                         : egl_bad_surface;
        call.set_return(egl_false);
        return;
    }
    auto& current = thread(call);
    if (current.draw_surface != 0 && current.draw_surface != draw) {
        const auto previous = render_target_key(current.draw_surface);
        if (!program_flush_failed_ && pending_target(previous)) {
            await_program_flush(call,
                [this](UserlandHleCall& resumed) { make_current(resumed); },
                FlushScope::Context, previous);
            return;
        }
        const auto draw_key = render_target_key(draw);
        const auto read_key = render_target_key(read);
        flush_surface_async(call, current.draw_surface,
            [this, draw_key, read_key](UserlandHleCall& resumed, bool succeeded) {
                if (!succeeded || render_target_key(resumed.argument(1)) != draw_key ||
                    render_target_key(resumed.argument(2)) != read_key) {
                    egl_error_ = egl_bad_surface;
                    resumed.set_return(egl_false);
                    return;
                }
                complete_make_current(resumed);
            });
        return;
    }
    complete_make_current(call);
}

void OpenGlesHle::complete_make_current(UserlandHleCall& call)
{
    const auto draw = call.argument(1);
    const auto read = call.argument(2);
    const auto context = call.argument(3);
    auto finish = [this, draw, read, context,
                      draw_key = render_target_key(draw),
                      read_key = render_target_key(read)](
                      UserlandHleCall& resumed, bool succeeded) {
        if (!succeeded || render_target_key(draw) != draw_key ||
            render_target_key(read) != read_key) {
            egl_error_ = egl_bad_surface;
            resumed.set_return(egl_false);
            return;
        }
        auto& current = thread(resumed);
        current.display = context == 0 ? 0 : egl_default_display;
        current.draw_surface = draw;
        current.read_surface = read;
        current.context = context;
        // GLI may populate its dispatch table after this first EGL bind.
        // Its public wrappers must remain available for persistent
        // pass-through.
        if (guest_ && !guest_->attempted && context != 0 &&
            contexts_.at(context).client_api == 1U &&
            !dispatch_hle_->uses_context_first_dispatch() &&
            detect_eagl_context_abi(resumed) ==
                EaglContextAbi::HostManagedPublicAbi &&
            !resumed.symbol_address("_gliCreateContext") &&
            !resumed.symbol_address("_gliCreateContextWithShared"))
            guest_->install(resumed);
        sync_guest_frontend(resumed.memory());
        if (context != 0 && draw != 0 && surfaces_.at(draw).backing_identifier) {
            auto& profile = contexts_.at(context).guest_capabilities;
            profile = open_gles_framebuffer_capabilities(profile);
        }
        egl_error_ = egl_success;
        resumed.set_return(egl_true);
    };
    if (draw != 0 && thread(call).draw_surface != draw)
        reload_surface_async(call, draw, std::move(finish));
    else
        finish(call, true);
}

void OpenGlesHle::destroy_surface_after_flush(
    UserlandHleCall& call, std::uint32_t surface, bool succeeded)
try {
    if (!succeeded) {
        egl_error_ = egl_bad_surface;
        call.set_return(egl_false);
        return;
    }
    auto erase = [this, surface] {
        surfaces_.erase(surface);
        for (auto& [processor, current] : threads_) {
            static_cast<void>(processor);
            if (current.draw_surface == surface)
                current.draw_surface = 0;
            if (current.read_surface == surface)
                current.read_surface = 0;
        }
    };
    auto& state = surfaces_.at(surface);
    if (state.backing_identifier) {
        erase();
        egl_error_ = egl_success;
        call.set_return(egl_true);
        return;
    }
    auto binding = RenderTargetBinding { };
    binding.kind = RenderTargetKind::Display;
    binding.key = render_target_key(surface);
    binding.display_surface = &state;
    binding.surface_identity = state.identity;
    const auto owner = renderer_owner_;
    auto released = std::make_shared<bool>(false);
    submit_host_work_async(call, 0,
        [renderer = renderer_, lifetime = renderer_lifetime_,
            target = binding.key, released](DisplayFrame&) {
            *released = renderer->release(std::span { &target, 1U });
            return *released;
        },
        [this, surface, owner](UserlandHleCall& resumed,
            const std::shared_ptr<GlesWorkResult>& result) {
            // consume() has run the committer in this serial core boundary.
            const auto deleted = result && result->succeeded() &&
                                 owner == renderer_owner_ &&
                                 !surfaces_.contains(surface);
            egl_error_ = deleted ? egl_success : egl_bad_surface;
            resumed.set_return(deleted ? egl_true : egl_false);
        },
        [this, binding, owner, released, erase] {
            if (*released && owner == renderer_owner_ && binding_live(binding))
                erase();
        });
} catch (...) {
    egl_error_ = egl_bad_surface;
    call.set_return(egl_false);
}

void OpenGlesHle::publish_created_surface(
    UserlandHleCall& call, std::optional<SurfaceState> state)
{
    if (!state) {
        egl_error_ = egl_bad_parameter;
        call.set_return(0U);
        return;
    }
    const auto surface = next_surface_++;
    surfaces_.emplace(surface, std::move(*state));
    egl_error_ = egl_success;
    call.set_return(surface);
}

void OpenGlesHle::create_surface(UserlandHleCall& call)
{
    if (!is_valid_display(call.argument(0))) {
        egl_error_ = egl_bad_display;
        call.set_return(0U);
        return;
    }
    const auto* config = egl_config(call.argument(1));
    if (!config) {
        publish_created_surface(call, std::nullopt);
        return;
    }
    if (call.symbol() == "_eglCreatePixmapSurface") {
        const auto identifier = core_surface_identifier(call, call.argument(2));
        if (!identifier) {
            publish_created_surface(call, std::nullopt);
            return;
        }
        create_pixmap_surface(call, *identifier, config->depth != 0);
        return;
    }
    const auto geometry = display_geometry_for_process(shared_state_,
        call.process_id(),
        display_ ? display_->geometry() : default_display_geometry);
    SurfaceState state;
    state.width = geometry.width;
    state.height = geometry.height;
    if (config->depth != 0)
        state.depth.emplace(state.width, state.height);
    publish_created_surface(call, std::move(state));
}

void OpenGlesHle::register_egl(UserlandHleRegistry& registry)
{
    const auto add = [&](std::string symbol,
                         UserlandHleRegistry::Handler handler) {
        registry.register_function(std::string { opengles_image },
            std::move(symbol), std::move(handler));
    };
    add("_eglGetDisplay", [this](UserlandHleCall& call) {
        egl_error_ = egl_success;
        call.set_return(egl_default_display);
    });
    add("_eglInitialize", [this](UserlandHleCall& call) {
        if (!is_valid_display(call.argument(0))) {
            egl_error_ = egl_bad_display;
            call.set_return(egl_false);
            return;
        }
        if (!call.write32(call.argument(1), 1) ||
            !call.write32(call.argument(2), 1)) {
            egl_error_ = egl_bad_parameter;
            call.set_return(egl_false);
            return;
        }
        egl_error_ = egl_success;
        call.set_return(egl_true);
    });
    add("_eglTerminate", [this](UserlandHleCall& call) {
        if (!is_valid_display(call.argument(0))) {
            egl_error_ = egl_bad_display;
            call.set_return(egl_false);
            return;
        }
        egl_error_ = egl_success;
        call.set_return(egl_true);
    });
    add("_eglGetError", [this](UserlandHleCall& call) {
        call.set_return(egl_error_);
        egl_error_ = egl_success;
    });
    const auto enumerate_configs = [this](UserlandHleCall& call) {
        if (!is_valid_display(call.argument(0))) {
            egl_error_ = egl_bad_display;
            call.set_return(egl_false);
            return;
        }
        const auto choose = call.symbol() == "_eglChooseConfig";
        const auto configs = call.argument(choose ? 2U : 1U);
        const auto capacity = call.argument(choose ? 3U : 2U);
        const auto count = call.argument(choose ? 4U : 3U);
        std::vector<const EglConfigDescriptor*> matches;
        matches.reserve(egl_configs.size());
        for (const auto& config : egl_configs) {
            auto matches_config = true;
            if (choose && call.argument(1) != 0) {
                auto cursor = call.argument(1);
                auto terminated = false;
                for (std::size_t index = 0; index < 64; ++index) {
                    const auto attribute = call.memory().read32(cursor);
                    if (!attribute) {
                        egl_error_ = egl_bad_parameter;
                        call.set_return(egl_false);
                        return;
                    }
                    if (*attribute == egl_none) {
                        terminated = true;
                        break;
                    }
                    const auto requested = call.memory().read32(cursor + 4U);
                    if (!requested) {
                        egl_error_ = egl_bad_parameter;
                        call.set_return(egl_false);
                        return;
                    }
                    if (const auto actual =
                            egl_config_attribute(config, *attribute)) {
                        if (*requested == egl_dont_care) {
                            // EGL_DONT_CARE leaves this attribute unfiltered.
                        } else if (*attribute == egl_config_id) {
                            matches_config &= *actual == *requested;
                        } else if (*attribute == egl_surface_type ||
                                   *attribute == egl_renderable_type) {
                            matches_config &=
                                (*actual & *requested) == *requested;
                        } else {
                            matches_config &= *actual >= *requested;
                        }
                    }
                    cursor += 8U;
                }
                if (!terminated) {
                    egl_error_ = egl_bad_attribute;
                    call.set_return(egl_false);
                    return;
                }
            }
            if (matches_config)
                matches.push_back(&config);
        }
        if (!call.write32(count, static_cast<std::uint32_t>(matches.size()))) {
            egl_error_ = egl_bad_parameter;
            call.set_return(egl_false);
            return;
        }
        const auto written = std::min<std::size_t>(capacity, matches.size());
        for (std::size_t index = 0; configs != 0 && index < written; ++index) {
            if (!call.memory().write32(
                    configs + static_cast<std::uint32_t>(index * 4U),
                    matches[index]->handle)) {
                egl_error_ = egl_bad_parameter;
                call.set_return(egl_false);
                return;
            }
        }
        egl_error_ = egl_success;
        call.set_return(egl_true);
    };
    add("_eglGetConfigs", enumerate_configs);
    add("_eglChooseConfig", enumerate_configs);
    add("_eglGetConfigAttrib", [this](UserlandHleCall& call) {
        if (!is_valid_display(call.argument(0))) {
            egl_error_ = egl_bad_display;
            call.set_return(egl_false);
            return;
        }
        const auto* config = egl_config(call.argument(1));
        if (!config) {
            egl_error_ = egl_bad_parameter;
            call.set_return(egl_false);
            return;
        }
        const auto value = egl_config_attribute(*config, call.argument(2));
        if (!value) {
            egl_error_ = egl_bad_attribute;
            call.set_return(egl_false);
            return;
        }
        if (!call.write32(call.argument(3), *value)) {
            egl_error_ = egl_bad_parameter;
            call.set_return(egl_false);
            return;
        }
        egl_error_ = egl_success;
        call.set_return(egl_true);
    });
    add("_eglCreateContext", [this](UserlandHleCall& call) {
        if (!is_valid_display(call.argument(0))) {
            egl_error_ = egl_bad_display;
            call.set_return(0);
            return;
        }
        if (!egl_config(call.argument(1))) {
            egl_error_ = egl_bad_parameter;
            call.set_return(0);
            return;
        }
        std::uint32_t api = 1U;
        auto cursor = call.argument(3);
        for (unsigned i = 0; cursor; ++i) {
            const auto key = call.memory().read32(cursor);
            if (key == egl_none)
                break;
            if (i >= 64 ||
                cursor > std::numeric_limits<std::uint32_t>::max() - 8U ||
                !key) {
                egl_error_ = egl_bad_attribute;
                call.set_return(0);
                return;
            }
            if (*key == egl_context_client_version) {
                api = call.memory().read32(cursor + 4U).value_or(0);
                if (api != 1U && api != 2U) {
                    egl_error_ = egl_bad_attribute;
                    call.set_return(0);
                    return;
                }
            }
            cursor += 8U;
        }
        const auto context = next_context_++;
        contexts_.emplace(context, default_context_state(api));
        egl_error_ = egl_success;
        call.set_return(context);
    });
    add("_eglDestroyContext", [this](UserlandHleCall& call) {
        if (program_flush_failed_) {
            egl_error_ = egl_bad_surface;
            call.set_return(egl_false);
            return;
        }
        if (!is_valid_display(call.argument(0))) {
            egl_error_ = egl_bad_display;
            call.set_return(egl_false);
            return;
        }
        const auto destroyed = call.argument(1);
        if (!destroy_context(destroyed)) {
            egl_error_ = egl_bad_context;
            call.set_return(egl_false);
            return;
        }
        for (auto& [processor, current] : threads_) {
            static_cast<void>(processor);
            if (current.context == destroyed)
                current = { };
        }
        sync_guest_frontend(call.memory());
        egl_error_ = egl_success;
        call.set_return(egl_true);
    });
    const auto create = [this](UserlandHleCall& call) { create_surface(call); };
    add("_eglCreateWindowSurface", create);
    add("_eglCreatePbufferSurface", create);
    add("_eglCreatePixmapSurface", create);
    add("_eglDestroySurface", [this](UserlandHleCall& call) {
        if (program_flush_failed_) {
            egl_error_ = egl_bad_surface;
            call.set_return(egl_false);
            return;
        }
        if (!is_valid_display(call.argument(0))) {
            egl_error_ = egl_bad_display;
            call.set_return(egl_false);
            return;
        }
        const auto surface = call.argument(1);
        if (!surfaces_.contains(surface)) {
            egl_error_ = egl_bad_surface;
            call.set_return(egl_false);
            return;
        }
        flush_surface_async(call, surface,
            [this, surface](UserlandHleCall& resumed, bool succeeded) {
                destroy_surface_after_flush(resumed, surface, succeeded);
            });
    });
    add("_eglMakeCurrent",
        [this](UserlandHleCall& call) { make_current(call); });
    add("_eglGetCurrentContext", [this](UserlandHleCall& call) {
        call.set_return(thread(call).context);
    });
    add("_eglGetCurrentDisplay", [this](UserlandHleCall& call) {
        call.set_return(thread(call).display);
    });
    add("_eglGetCurrentSurface", [this](UserlandHleCall& call) {
        const auto& current = thread(call);
        call.set_return(call.argument(0) == 0x305aU ? current.read_surface
                                                    : current.draw_surface);
    });
    add("_eglSwapBuffers", [this](UserlandHleCall& call) {
        if (program_flush_failed_) {
            egl_error_ = egl_bad_surface;
            call.set_return(egl_false);
            return;
        }
        if (!is_valid_display(call.argument(0)) ||
            !surfaces_.contains(call.argument(1))) {
            egl_error_ = !is_valid_display(call.argument(0)) ? egl_bad_display
                                                             : egl_bad_surface;
            call.set_return(egl_false);
            return;
        }
        const auto surface = call.argument(1);
        flush_surface_async(call, surface,
            [this, surface](UserlandHleCall& resumed, bool succeeded) {
                if (!succeeded) {
                    egl_error_ = egl_bad_surface;
                    resumed.set_return(egl_false);
                    return;
                }
                ++frame_count_;
                if (!surfaces_.at(surface).backing_identifier && display_ &&
                    display_write_allowed(resumed))
                    display_->present(resumed.process_id());
                egl_error_ = egl_success;
                resumed.set_return(egl_true);
            });
    });
    add("_eglSwapInterval", [this](UserlandHleCall& call) {
        if (!is_valid_display(call.argument(0))) {
            egl_error_ = egl_bad_display;
            call.set_return(egl_false);
            return;
        }
        egl_error_ = egl_success;
        call.set_return(egl_true);
    });
    add("_eglQueryString", [this](UserlandHleCall& call) {
        if (!is_valid_display(call.argument(0))) {
            egl_error_ = egl_bad_display;
            call.set_return(0);
            return;
        }
        std::string_view value;
        switch (call.argument(1)) {
        case egl_vendor:
            value = "iLEmu";
            break;
        case egl_version:
            value = "1.1 iLEmu userland HLE";
            break;
        case egl_extensions:
            value = "";
            break;
        default:
            egl_error_ = egl_bad_parameter;
            call.set_return(0);
            return;
        }
        egl_error_ = egl_success;
        call.set_return(call.intern_string(value));
    });
    const auto query_object = [this](UserlandHleCall& call) {
        if (!is_valid_display(call.argument(0))) {
            egl_error_ = egl_bad_display;
            call.set_return(egl_false);
            return;
        }
        std::uint32_t value = 0;
        if (call.symbol() == "_eglQuerySurface") {
            const auto surface = surfaces_.find(call.argument(1));
            if (surface == surfaces_.end()) {
                egl_error_ = egl_bad_surface;
                call.set_return(egl_false);
                return;
            }
            if (call.argument(2) == egl_width) {
                value = surface->second.width;
            }
            if (call.argument(2) == egl_height) {
                value = surface->second.height;
            }
        } else {
            if (!contexts_.contains(call.argument(1))) {
                egl_error_ = egl_bad_context;
                call.set_return(egl_false);
                return;
            }
            if (call.argument(2) == egl_context_client_version)
                value = contexts_.at(call.argument(1)).client_api;
        }
        if (!call.write32(call.argument(3), value)) {
            egl_error_ = egl_bad_parameter;
            call.set_return(egl_false);
            return;
        }
        egl_error_ = egl_success;
        call.set_return(egl_true);
    };
    add("_eglQuerySurface", query_object);
    add("_eglQueryContext", query_object);
    add("_eglGetProcAddress", [](UserlandHleCall& call) {
        const auto name = call.string_argument(0, 256);
        call.set_return(
            name ? call.symbol_address("_" + *name).value_or(0) : 0);
    });
    const auto success = [this](UserlandHleCall& call) {
        egl_error_ = egl_success;
        call.set_return(egl_true);
    };
    add("_eglWaitGL", success);
    add("_eglWaitNative", success);
    add("_eglCopyBuffers", success);
    add("_eglBindTexImage", success);
    add("_eglReleaseTexImage", success);
    add("_eglSurfaceAttrib", success);
    add("_eglSwapNotification", success);
    registry.register_prefix(std::string { opengles_image }, "_egl",
        [this](UserlandHleCall& call) { unsupported(call); });
}

std::uint32_t OpenGlesHle::StateCall::argument(std::size_t index) const
{
    return live ? live->argument(index) : words[index];
}

bool OpenGlesHle::StateCall::null_input(std::size_t index) const
{
    return live && live->argument(index) == 0;
}

std::optional<std::uint32_t> OpenGlesHle::StateCall::input_word(
    std::size_t pointer, std::size_t index) const
{
    // A queued command replaces its pointer argument with inline words.
    if (!live)
        return words[pointer + index];
    return live->memory().read32(
        live->argument(pointer) + static_cast<std::uint32_t>(index * 4U));
}

void OpenGlesHle::alpha_function(const StateCall& call, float reference)
{
    auto* context = call.context;
    const auto function = call.argument(0);
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
    } else if (context->client_api != 1U || function < gles_abi::never ||
               function > gles_abi::always) {
        set_gl_error(call, gles_abi::invalid_enum);
    } else {
        context->alpha_test = { function,
            std::fmin(std::fmax(reference, 0.0F), 1.0F) };
    }
}

void OpenGlesHle::matrix_data(const StateCall& call)
{
    auto* context = call.context;
    auto* current = context == nullptr ? nullptr : current_matrix(*context);

    if (current == nullptr || call.null_input(0)) {
        set_gl_error(call, current == nullptr
                                         ? gles_abi::invalid_operation
                                         : gles_abi::invalid_value);
        return;
    }
    const auto fixed =
        call.symbol == "_glLoadMatrixx" || call.symbol == "_glMultMatrixx";
    std::array<float, 16> values { };
    for (std::size_t index = 0; index < values.size(); ++index) {
        const auto raw = call.input_word(0, index);
        if (!raw) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        values[index] =
            fixed ? static_cast<float>(static_cast<std::int32_t>(*raw)) /
                        65'536.0F
                  : std::bit_cast<float>(*raw);
    }
    const GlesMatrix matrix { values };
    if (call.symbol == "_glLoadMatrixf" || call.symbol == "_glLoadMatrixx") {
        *current = matrix;
    } else {
        *current = *current * matrix;
    }
}

void OpenGlesHle::transform(const StateCall& call)
{
    const auto fixed = call.symbol == "_glTranslatex" ||
                       call.symbol == "_glScalex" ||
                       call.symbol == "_glRotatex";
    const auto value = [&](std::size_t index) {
        const auto raw = call.argument(index);
        return fixed ? static_cast<float>(static_cast<std::int32_t>(raw)) /
                           65'536.0F
                     : std::bit_cast<float>(raw);
    };
    if (call.symbol == "_glTranslatef" || call.symbol == "_glTranslatex") {
        multiply_current_matrix(
            call, GlesMatrix::translation(value(0), value(1), value(2)));
    } else if (call.symbol == "_glScalef" || call.symbol == "_glScalex") {
        multiply_current_matrix(
            call, GlesMatrix::scale(value(0), value(1), value(2)));
    } else {
        multiply_current_matrix(
            call, GlesMatrix::rotation(value(0), value(1), value(2), value(3)));
    }
}

void OpenGlesHle::projection(const StateCall& call)
{
    const auto fixed =
        call.symbol == "_glOrthox" || call.symbol == "_glFrustumx";
    const auto value = [&](std::size_t index) {
        const auto raw = call.argument(index);
        return fixed ? static_cast<float>(static_cast<std::int32_t>(raw)) /
                           65'536.0F
                     : std::bit_cast<float>(raw);
    };
    const auto left = value(0);
    const auto right = value(1);
    const auto bottom = value(2);
    const auto top = value(3);
    const auto near_value = value(4);
    const auto far_value = value(5);
    const auto frustum =
        call.symbol == "_glFrustumf" || call.symbol == "_glFrustumx";
    if (left == right || bottom == top || near_value == far_value ||
        (frustum && (near_value <= 0.0F || far_value <= 0.0F))) {
        set_gl_error(call, gles_abi::invalid_value);
        return;
    }
    multiply_current_matrix(
        call, frustum ? GlesMatrix::frustum(
                            left, right, bottom, top, near_value, far_value)
                      : GlesMatrix::orthographic(
                            left, right, bottom, top, near_value, far_value));
}

void OpenGlesHle::set_texture_parameter(
    const StateCall& call, std::uint32_t value)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const auto target = call.argument(0);
    if (target != gles_abi::texture_cube_map &&
        target != gles_abi::texture_2d &&
        target != gles_abi::texture_rectangle_apple) {
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    const auto binding = active_texture(*context, target);
    if (call.argument(1) == gles_abi::texture_max_anisotropy) {
        const auto anisotropy = std::bit_cast<float>(value);
        if (!std::isfinite(anisotropy) || anisotropy < 1.0F) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
    }
    const auto error =
        resources_.set_texture_parameter(binding, call.argument(1), value);
    if (error != gles_abi::no_error)
        set_gl_error(call, error);
}

bool OpenGlesHle::set_texture_environment(
    const StateCall& call, float parameter)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return false;
    }
    auto& unit = context->texture_units[context->active_texture_unit];
    auto& environment = unit.texture_environment;
    const auto name = call.argument(1);
    if (call.argument(0) == gl_point_sprite_oes && name == gl_coord_replace_oes) {
        if (parameter != 0.0F && parameter != 1.0F) {
            set_gl_error(call, gles_abi::invalid_value);
            return false;
        }
        unit.coordinate_replace = parameter != 0.0F;
        return true;
    }
    if (call.argument(0) == gles_abi::texture_filter_control &&
        name == gles_abi::texture_lod_bias && std::isfinite(parameter)) {
        environment.lod_bias = std::clamp(parameter,
            -gles_abi::texture_lod_bias_limit, gles_abi::texture_lod_bias_limit);
        return true;
    }
    if (call.argument(0) != gles_abi::texture_environment ||
        !std::isfinite(parameter) || parameter < 0.0F ||
        static_cast<double>(parameter) >
            std::numeric_limits<std::uint32_t>::max()) {
        set_gl_error(call, gles_abi::invalid_enum);
        return false;
    }
    const auto value = static_cast<std::uint32_t>(
        std::round(static_cast<double>(parameter)));
    const auto is_one_of = [](std::uint32_t candidate, auto... values) {
        return ((candidate == values) || ...);
    };
    if (name == gles_abi::texture_environment_mode) {
        if (!is_one_of(value, gles_abi::replace, gles_abi::modulate,
                gles_abi::decal, gles_abi::blend, gles_abi::add,
                gles_abi::combine)) {
            set_gl_error(call, gles_abi::invalid_enum);
            return false;
        }
        environment.mode = value;
        return true;
    }
    if (name == gles_abi::combine_rgb) {
        if (!is_one_of(value, gles_abi::replace, gles_abi::modulate,
                gles_abi::add, gles_abi::add_signed, gles_abi::interpolate,
                gles_abi::subtract, gles_abi::dot3_rgb,
                gles_abi::dot3_rgba)) {
            set_gl_error(call, gles_abi::invalid_enum);
            return false;
        }
        environment.combine_rgb = value;
        return true;
    }
    if (name == gles_abi::combine_alpha) {
        if (!is_one_of(value, gles_abi::replace, gles_abi::modulate,
                gles_abi::add, gles_abi::add_signed, gles_abi::interpolate,
                gles_abi::subtract)) {
            set_gl_error(call, gles_abi::invalid_enum);
            return false;
        }
        environment.combine_alpha = value;
        return true;
    }
    const auto source_index =
        name >= gles_abi::source0_rgb && name <= gles_abi::source2_rgb
            ? std::optional<std::size_t> { name - gles_abi::source0_rgb }
            : std::nullopt;
    const auto alpha_source_index =
        name >= gles_abi::source0_alpha && name <= gles_abi::source2_alpha
            ? std::optional<std::size_t> { name - gles_abi::source0_alpha }
            : std::nullopt;
    if (source_index || alpha_source_index) {
        if (!is_one_of(value, gles_abi::texture_source, gles_abi::constant,
                gles_abi::primary_color, gles_abi::previous)) {
            set_gl_error(call, gles_abi::invalid_enum);
            return false;
        }
        if (source_index) {
            environment.rgb_sources[*source_index] = value;
        } else {
            environment.alpha_sources[*alpha_source_index] = value;
        }
        return true;
    }
    const auto operand_index =
        name >= gles_abi::operand0_rgb && name <= gles_abi::operand2_rgb
            ? std::optional<std::size_t> { name - gles_abi::operand0_rgb }
            : std::nullopt;
    const auto alpha_operand_index =
        name >= gles_abi::operand0_alpha && name <= gles_abi::operand2_alpha
            ? std::optional<std::size_t> { name - gles_abi::operand0_alpha }
            : std::nullopt;
    if (operand_index) {
        if (!is_one_of(value, gles_abi::source_color,
                gles_abi::one_minus_source_color, gles_abi::source_alpha,
                gles_abi::one_minus_source_alpha)) {
            set_gl_error(call, gles_abi::invalid_enum);
            return false;
        }
        environment.rgb_operands[*operand_index] = value;
        return true;
    }
    if (alpha_operand_index) {
        if (!is_one_of(value, gles_abi::source_alpha,
                gles_abi::one_minus_source_alpha)) {
            set_gl_error(call, gles_abi::invalid_enum);
            return false;
        }
        environment.alpha_operands[*alpha_operand_index] = value;
        return true;
    }
    if (name == gles_abi::rgb_scale || name == gles_abi::alpha_scale) {
        if (parameter != 1.0F && parameter != 2.0F && parameter != 4.0F) {
            set_gl_error(call, gles_abi::invalid_value);
            return false;
        }
        if (name == gles_abi::rgb_scale) {
            environment.rgb_scale = parameter;
        } else {
            environment.alpha_scale = parameter;
        }
        return true;
    }
    set_gl_error(call, gles_abi::invalid_enum);
    return false;
}

void OpenGlesHle::set_client_array(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    auto& arrays = context->vertex_arrays();
    ContextState::ArrayPointer* array { };
    if (call.argument(0) == gles_abi::vertex_array) {
        array = &arrays.vertex_array;
    } else if (call.argument(0) == gles_abi::normal_array) {
        array = &arrays.normal_array;
    } else if (call.argument(0) == gles_abi::color_array) {
        array = &arrays.color_array;
    } else if (call.argument(0) == gles_abi::texture_coord_array) {
        array = &arrays.texture_arrays[context->client_active_texture_unit];
    } else {
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    array->enabled = call.symbol == "_glEnableClientState";
}

void OpenGlesHle::set_blend_equation(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const auto rgb = call.argument(0);
    const auto alpha = call.symbol.starts_with("_glBlendEquationSeparate")
                           ? call.argument(1)
                           : rgb;
    if (!valid_blend_equation(rgb) || !valid_blend_equation(alpha)) {
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    ++context->raster_revision;
    context->blend_equation_rgb = rgb;
    context->blend_equation_alpha = alpha;
}

void OpenGlesHle::set_load_identity(const StateCall& call)
{
    auto* context = call.context;
    auto* matrix = context == nullptr ? nullptr : current_matrix(*context);
    if (matrix == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
    } else {
        *matrix = GlesMatrix { };
    }
}

void OpenGlesHle::set_push_matrix(const StateCall& call)
{
    auto* context = call.context;
    auto* matrix = context == nullptr ? nullptr : current_matrix(*context);
    auto* stack = context == nullptr ? nullptr : current_matrix_stack(*context);
    if (matrix == nullptr || stack == nullptr ||
        stack->size() >= gles_abi::maximum_matrix_stack_depth) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    stack->push_back(*matrix);
}

void OpenGlesHle::set_pop_matrix(const StateCall& call)
{
    auto* context = call.context;
    auto* matrix = context == nullptr ? nullptr : current_matrix(*context);
    auto* stack = context == nullptr ? nullptr : current_matrix_stack(*context);
    if (matrix == nullptr || stack == nullptr || stack->empty()) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    *matrix = stack->back();
    stack->pop_back();
}

void OpenGlesHle::set_active_texture(const StateCall& call)
{
    auto* context = call.context;
    const auto texture = call.argument(0);
    const auto index = texture >= gles_abi::texture0
                           ? texture - gles_abi::texture0
                           : std::numeric_limits<std::uint32_t>::max();
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
    } else if (index >= (context->client_api >= 2U
                                ? gles_abi::programmable_texture_unit_count
                                : open_gles_guest_capabilities(
                                      context->guest_capabilities)
                                      .texture_units)) {
        set_gl_error(call, gles_abi::invalid_enum);
    } else {
        context->active_texture_unit = index;
    }
}

void OpenGlesHle::set_client_active_texture(const StateCall& call)
{
    auto* context = call.context;
    const auto texture = call.argument(0);
    const auto index = texture >= gles_abi::texture0
                           ? texture - gles_abi::texture0
                           : std::numeric_limits<std::uint32_t>::max();
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
    } else if (index >=
               open_gles_guest_capabilities(context->guest_capabilities)
                   .texture_units) {
        set_gl_error(call, gles_abi::invalid_enum);
    } else {
        context->client_active_texture_unit = index;
    }
}

void OpenGlesHle::set_enable(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    auto& unit = context->texture_units[context->active_texture_unit];
    if (call.argument(0) == gles_abi::texture_2d) {
        unit.texture_2d_enabled = true;
    } else if (call.argument(0) == gles_abi::texture_rectangle_apple) {
        unit.texture_rectangle_enabled = true;
    } else {
        const auto flag = ContextState::draw_flag(call.argument(0));
        if (context->draw_flags & flag)
            return;
        if (context->enabled_capabilities.insert(call.argument(0)).second)
            ++context->raster_revision;
        context->draw_flags |= flag;
    }
}

void OpenGlesHle::set_disable(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    auto& unit = context->texture_units[context->active_texture_unit];
    if (call.argument(0) == gles_abi::texture_2d) {
        unit.texture_2d_enabled = false;
    } else if (call.argument(0) == gles_abi::texture_rectangle_apple) {
        unit.texture_rectangle_enabled = false;
    } else {
        const auto flag = ContextState::draw_flag(call.argument(0));
        if (flag && !(context->draw_flags & flag))
            return;
        if (context->enabled_capabilities.erase(call.argument(0)))
            ++context->raster_revision;
        context->draw_flags &= ~flag;
    }
}

void OpenGlesHle::set_matrix_mode(const StateCall& call)
{
    auto* context = call.context;
    const auto mode = call.argument(0);
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
    } else if (mode != gles_abi::modelview && mode != gles_abi::projection &&
               mode != gles_abi::texture_matrix) {
        set_gl_error(call, gles_abi::invalid_enum);
    } else {
        context->matrix_mode = mode;
    }
}

void OpenGlesHle::set_depth_mask(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
    } else {
        context->depth_mask = call.argument(0) != 0;
    }
}

void OpenGlesHle::set_front_face(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
    } else if (call.argument(0) != gles_abi::clockwise &&
               call.argument(0) != gles_abi::counter_clockwise) {
        set_gl_error(call, gles_abi::invalid_enum);
    } else {
        ++context->raster_revision;
        context->front_face = call.argument(0);
    }
}

void OpenGlesHle::set_cull_face(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
    } else if (call.argument(0) != gles_abi::front &&
               call.argument(0) != gles_abi::back &&
               call.argument(0) != gles_abi::front_and_back) {
        set_gl_error(call, gles_abi::invalid_enum);
    } else {
        ++context->raster_revision;
        context->cull_mode = call.argument(0);
    }
}

void OpenGlesHle::set_bind_texture(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const auto target = call.argument(0);
    if (target != gles_abi::texture_cube_map &&
        target != gles_abi::texture_2d &&
        target != gles_abi::texture_rectangle_apple) {
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    const auto name = call.argument(1);
    auto& unit = context->texture_units[context->active_texture_unit];
    auto& binding = target == gles_abi::texture_cube_map
                        ? unit.bound_texture_cube
                    : target == gles_abi::texture_rectangle_apple
                        ? unit.bound_texture_rectangle
                        : unit.bound_texture_2d;
    if ((!name && !binding) ||
        (target == gles_abi::texture_2d && name && unit.guest_texture_2d == name))
        return;
    std::uint32_t image = 0;
    if (name) {
        auto [it, inserted] = texture_names_.try_emplace(name);
        if (inserted)
            it->second = resources_.generate_texture();
        image = it->second;
        if (!inserted && binding == image && resources_.has_texture(image))
            return;
        resources_.ensure_texture(image);
    }
    binding = image;
    if (target == gles_abi::texture_2d)
        unit.guest_texture_2d = name;
    ++context->texture_revision;
}

void OpenGlesHle::set_blend_func(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const auto source = call.argument(0);
    const auto destination = call.argument(1);
    const auto programmable = context->client_api >= 2U;
    if (!valid_blend_factor(source, true, programmable) ||
        !valid_blend_factor(destination, false, programmable)) {
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    if (call.symbol != "_glBlendFunc") {
        if (!valid_blend_factor(call.argument(2), true, programmable) ||
            !valid_blend_factor(call.argument(3), false, programmable)) {
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        context->blend_alpha =
            std::array { call.argument(2), call.argument(3) };
    } else {
        context->blend_alpha.reset();
    }
    ++context->raster_revision;
    context->blend_source = source;
    context->blend_destination = destination;
}

void OpenGlesHle::set_pixel_storei(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const auto parameter = call.argument(0);
    const auto value = call.argument(1);
    std::uint32_t* destination = nullptr;
    switch (parameter) {
    case gles_abi::unpack_alignment:
        destination = &context->unpack.alignment;
        break;
    case gles_abi::pack_alignment:
        destination = &context->pack_alignment;
        break;
    case gles_abi::unpack_row_length:
        destination = &context->unpack.row_length;
        break;
    case gles_abi::unpack_skip_rows:
        destination = &context->unpack.skip_rows;
        break;
    case gles_abi::unpack_skip_pixels:
        destination = &context->unpack.skip_pixels;
        break;
    case gles_abi::unpack_row_bytes_apple:
        destination = &context->unpack.row_bytes;
        break;
    case gles_abi::unpack_client_storage_apple:
        // Decoding client formats into host ARGB requires conversion, so
        // retain the extension's copy/decode fallback rather than an alias
        // to guest memory. The hint does not alter pixel layout.
        context->unpack_client_storage = value != 0U;
        return;
    default:
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    const auto alignment = parameter == gles_abi::unpack_alignment ||
                           parameter == gles_abi::pack_alignment;
    if ((alignment && value != 1U && value != 2U && value != 4U &&
            value != 8U) ||
        (!alignment && value > static_cast<std::uint32_t>(
                                   std::numeric_limits<std::int32_t>::max()))) {
        set_gl_error(call, gles_abi::invalid_value);
        return;
    }
    *destination = value;
}

void OpenGlesHle::set_bind_buffer(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const auto target = call.argument(0);
    if (target != gles_abi::array_buffer &&
        target != gles_abi::element_array_buffer) {
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    resources_.ensure_buffer(call.argument(1));
    auto& binding = target == gles_abi::array_buffer
                        ? context->bound_array_buffer
                        : context->vertex_arrays().bound_element_array_buffer;
    binding = call.argument(1);
}

void OpenGlesHle::set_alpha_func(const StateCall& call)
{
    alpha_function(call, std::bit_cast<float>(call.argument(1)));
}

void OpenGlesHle::set_tex_parameteri(const StateCall& call)
{
    const auto raw = call.argument(2);
    const auto value = call.argument(1) == gles_abi::texture_max_anisotropy
                           ? std::bit_cast<std::uint32_t>(static_cast<float>(
                                 static_cast<std::int32_t>(raw)))
                           : raw;
    set_texture_parameter(call, value);
}

void OpenGlesHle::set_tex_parameterf(const StateCall& call)
{
    // Keep continuous parameters as float bits in the resource store.
    const auto raw = call.argument(2);
    if (call.argument(1) == gles_abi::texture_max_anisotropy) {
        set_texture_parameter(call, raw);
        return;
    }
    const auto value = std::bit_cast<float>(raw);
    if (!std::isfinite(value) || value < 0.0F ||
        static_cast<double>(value) >
            std::numeric_limits<std::uint32_t>::max()) {
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    set_texture_parameter(call, static_cast<std::uint32_t>(std::round(value)));
}

void OpenGlesHle::set_tex_envi(const StateCall& call)
{
    set_texture_environment(call,
        static_cast<float>(static_cast<std::int32_t>(call.argument(2))));
}

void OpenGlesHle::set_tex_envf(const StateCall& call)
{
    set_texture_environment(call, std::bit_cast<float>(call.argument(2)));
}

void OpenGlesHle::set_normal_pointer(const StateCall& call)
{
    set_array_pointer(call, gles_abi::normal_array);
}

void OpenGlesHle::set_clear_color(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    for (std::size_t index = 0; index < 4; ++index) {
        context->clear_color[index] = call.argument(index);
    }
    const auto channel = [](std::uint32_t bits) {
        const auto value = std::clamp(std::bit_cast<float>(bits), 0.0F, 1.0F);
        return static_cast<std::uint32_t>(std::lround(value * 255.0F));
    };
    const auto red = channel(context->clear_color[0]);
    const auto green = channel(context->clear_color[1]);
    const auto blue = channel(context->clear_color[2]);
    const auto alpha = channel(context->clear_color[3]);
    context->clear_argb = (alpha << 24U) | (red << 16U) | (green << 8U) | blue;
}

void OpenGlesHle::set_viewport(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const auto width = static_cast<std::int32_t>(call.argument(2));
    const auto height = static_cast<std::int32_t>(call.argument(3));
    if (width < 0 || height < 0) {
        set_gl_error(call, gles_abi::invalid_value);
        return;
    }
    ++context->raster_revision;
    context->viewport = { static_cast<std::int32_t>(call.argument(0)),
        static_cast<std::int32_t>(call.argument(1)), width, height };
}

void OpenGlesHle::set_scissor(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const auto width = static_cast<std::int32_t>(call.argument(2));
    const auto height = static_cast<std::int32_t>(call.argument(3));
    if (width < 0 || height < 0) {
        set_gl_error(call, gles_abi::invalid_value);
        return;
    }
    ++context->raster_revision;
    context->scissor_box = { static_cast<std::int32_t>(call.argument(0)),
        static_cast<std::int32_t>(call.argument(1)), width, height };
}

void OpenGlesHle::set_color_mask(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    ++context->raster_revision;
    for (std::size_t component = 0; component < context->color_mask.size();
        ++component) {
        context->color_mask[component] = call.argument(component) != 0;
    }
}

namespace {
    float fixed_float(std::uint32_t raw)
    {
        return static_cast<float>(static_cast<std::int32_t>(raw)) / 65536.0F;
    }

    float fixed_environment_value(std::uint32_t name, std::uint32_t raw)
    {
        if (name == gles_abi::rgb_scale || name == gles_abi::alpha_scale ||
            name == gles_abi::texture_environment_color ||
            name == gles_abi::texture_lod_bias)
            return fixed_float(raw);
        return static_cast<float>(static_cast<std::int32_t>(raw));
    }
}

void OpenGlesHle::set_color4f(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const auto fixed = call.symbol == "_glColor4x";
    for (std::size_t component = 0;
        component < context->current_color.size(); ++component) {
        const auto raw = call.argument(component);
        context->current_color[component] =
            fixed ? fixed_float(raw) : std::bit_cast<float>(raw);
    }
}

void OpenGlesHle::set_color4ub(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    for (std::size_t component = 0; component < context->current_color.size();
        ++component) {
        context->current_color[component] =
            static_cast<float>(call.argument(component) & 0xffU) / 255.0F;
    }
}

void OpenGlesHle::set_vertex_pointer(const StateCall& call)
{
    set_array_pointer(call, gles_abi::vertex_array);
}

void OpenGlesHle::set_color_pointer(const StateCall& call)
{
    set_array_pointer(call, gles_abi::color_array);
}

void OpenGlesHle::set_tex_coord_pointer(const StateCall& call)
{
    set_array_pointer(call, gles_abi::texture_coord_array);
}

void OpenGlesHle::set_tex_envfv(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr || call.null_input(2)) {
        set_gl_error(call, context == nullptr ? gles_abi::invalid_operation
                                              : gles_abi::invalid_value);
        return;
    }
    auto& environment = context->texture_units[context->active_texture_unit]
                            .texture_environment;
    const auto name = call.argument(1);
    const auto decode = [&, fixed = call.symbol == "_glTexEnvxv"](
                            std::uint32_t raw) {
        return fixed ? fixed_environment_value(name, raw)
                     : std::bit_cast<float>(raw);
    };
    if (call.argument(0) == gles_abi::texture_environment &&
        name == gles_abi::texture_environment_color) {
        for (std::size_t component = 0;
            component < environment.color.size(); ++component) {
            const auto raw = call.input_word(2, component);
            if (!raw) {
                set_gl_error(call, gles_abi::invalid_value);
                return;
            }
            const auto value = decode(*raw);
            if (!std::isfinite(value)) {
                set_gl_error(call, gles_abi::invalid_value);
                return;
            }
            environment.color[component] = std::clamp(value, 0.0F, 1.0F);
        }
        return;
    }
    const auto raw = call.input_word(2, 0);
    if (!raw) {
        set_gl_error(call, gles_abi::invalid_value);
        return;
    }
    set_texture_environment(call, decode(*raw));
}

void OpenGlesHle::set_line_width(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const auto raw = call.argument(0);
    const auto width = call.symbol == "_glLineWidthx"
        ? fixed_float(raw)
        : std::bit_cast<float>(raw);
    if (!std::isfinite(width) || width <= 0.0F) {
        set_gl_error(call, gles_abi::invalid_value);
        return;
    }
    ++context->raster_revision;
    context->line_width = width;
}

void OpenGlesHle::set_stencil_mask(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
    } else {
        context->stencil_mask = call.argument(0);
    }
}

void OpenGlesHle::set_alpha_funcx(const StateCall& call)
{
    const auto reference = static_cast<std::int32_t>(call.argument(1));
    alpha_function(call, static_cast<float>(reference) / 65536.0F);
}

void OpenGlesHle::set_tex_parameterx(const StateCall& call)
{
    const auto raw = call.argument(2);
    const auto value =
        call.argument(1) == gles_abi::texture_max_anisotropy
            ? std::bit_cast<std::uint32_t>(
                  static_cast<float>(static_cast<std::int32_t>(raw)) / 65536.0F)
            : raw;
    set_texture_parameter(call, value);
}

void OpenGlesHle::set_tex_envx(const StateCall& call)
{
    set_texture_environment(call,
        fixed_environment_value(call.argument(1), call.argument(2)));
}

void OpenGlesHle::clear(UserlandHleCall& call)
{
    if (program_flush_failed_)
        return;
    auto* context = current_context(call);
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    constexpr auto supported_bits = gles_abi::color_buffer_bit |
                                    gles_abi::depth_buffer_bit |
                                    gles_abi::stencil_buffer_bit;
    const auto mask = call.argument(0);
    if ((mask & ~supported_bits) != 0) {
        set_gl_error(call, gles_abi::invalid_value);
        return;
    }
    if (context->bound_framebuffer != 0 &&
        !current_framebuffer_level(*context)) {
        set_gl_error(call, gles_abi::invalid_framebuffer_operation);
        return;
    }
    const auto color_requested = (mask & gles_abi::color_buffer_bit) != 0;
    const auto binding = color_requested
                             ? resolve_render_target(call, *context, true)
                             : std::nullopt;
    if (color_requested && !binding) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    bool defer = false;
    if (binding && binding->host_surface) {
        const auto size = binding->host_surface->descriptor();
        defer = renderer_->accelerated() && command_encoder_ && !binding->backing_identifier &&
                binding->host_surface->work_succeeded() &&
                gles_target_bytes(size.width, size.height) <= gles_target_budget &&
                complete_combined_clear(*context, mask, size.width, size.height);
        if (defer) {
            if (const auto* oldest = eviction_candidate(binding->key, size.width, size.height)) {
                performance_counters().record_gles_sync(PerfGlesSync::ResidentPublishEvict);
                await_program_flush(call, [this](UserlandHleCall& resumed) {
                    clear(resumed);
                }, FlushScope::Context, oldest->binding.key);
                return;
            }
        }
    }
    try {
        if ((mask & gles_abi::depth_buffer_bit) && context->depth_mask)
            if (auto* depth = current_depth_buffer(call, *context))
                record_depth_clear(*depth, *context);
        const auto fb = context->framebuffers.find(context->bound_framebuffer);
        if ((mask & gles_abi::stencil_buffer_bit) && (context->stencil_mask & 255U) &&
            fb != context->framebuffers.end() && fb->second.stencil_renderbuffer) {
            auto& buffer = context->sharegroup->renderbuffers.at(fb->second.stencil_renderbuffer);
            auto& history = buffer.stencil_clears;
            const auto write_mask = context->stencil_mask & 255U;
            const auto scale = buffer.samples ? 2U : 1U;
            const auto width = buffer.width * scale, height = buffer.height * scale;
            std::optional<std::array<std::int32_t, 4>> box;
            if (clear_box(*context, width, height, box)) {
                const auto generation = history ? history->back().generation + 1 : 1;
                using History = GlesClearHistory<GlesStencilClear>;
                auto next = !history || (!box && write_mask == 255U)
                    ? std::make_shared<History>(width, height)
                    : history.use_count() == 1 ? history : std::make_shared<History>(*history);
                next->append({ generation, context->stencil_clear, write_mask, box });
                history = std::move(next);
            }
        }
    } catch (const std::bad_alloc&) {
        return set_gl_error(call, gles_abi::out_of_memory);
    }
    if (!binding)
        return;
    const auto clear_argb = binding->premultiplied
                                ? premultiply_argb(context->clear_argb)
                                : context->clear_argb;
    const auto all_channels = std::all_of(context->color_mask.begin(),
        context->color_mask.end(), [](bool enabled) { return enabled; });
    const auto scissor_enabled =
        context->enabled_capabilities.contains(gles_abi::scissor_test);
    const auto scissor = context->raster_box(context->scissor_box);
    if (!binding->host_surface) {
        clear_frame_async(call, *binding, clear_argb, context->color_mask,
            scissor_enabled ? std::optional { scissor }
                            : std::nullopt);
        return;
    }
    auto frame = render_target(call, *binding);
    if (!frame) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    if (defer) {
        defer_clear(call, *binding, *context, clear_argb);
        commit_full_clear(*binding);
        return;
    }
    const auto target = binding->key;
    const bool full_color = complete_color_clear(*context, gles_abi::color_buffer_bit,
        frame->width, frame->height);
    if (all_channels && renderer_->accelerated() && command_encoder_) {
        const auto width = static_cast<std::int64_t>(frame->width);
        const auto height = static_cast<std::int64_t>(frame->height);
        std::int64_t left { };
        std::int64_t top { };
        auto right = width;
        auto bottom = height;
        if (scissor_enabled) {
            const auto requested_left =
                static_cast<std::int64_t>(scissor[0]);
            const auto requested_bottom =
                static_cast<std::int64_t>(scissor[1]);
            const auto requested_right =
                requested_left +
                std::max<std::int64_t>(0, scissor[2]);
            const auto requested_top =
                requested_bottom +
                std::max<std::int64_t>(0, scissor[3]);
            left =
                std::clamp(requested_left, std::int64_t { 0 }, width);
            right =
                std::clamp(requested_right, std::int64_t { 0 }, width);
            if (binding->inverted_vertical) {
                top = std::clamp(
                    requested_bottom, std::int64_t { 0 }, height);
                bottom = std::clamp(
                    requested_top, std::int64_t { 0 }, height);
            } else {
                top = height - std::clamp(requested_top,
                                   std::int64_t { 0 }, height);
                bottom = height - std::clamp(requested_bottom,
                                      std::int64_t { 0 }, height);
            }
        }
        if (right <= left || bottom <= top)
            return;
        write_native_async(call, *binding,
            { static_cast<std::int32_t>(left),
                static_cast<std::int32_t>(top),
                static_cast<std::uint32_t>(right - left),
                static_cast<std::uint32_t>(bottom - top) },
            clear_argb);
        return;
    }
    if (binding->backing_identifier) {
        // SurfaceGuestImport waits for the exact writer and merges any
        // client edits with a GPU-newer backing before the masked update.
        const auto lease = program_wait(call);
        const auto writer = binding->host_surface->writer();
        SurfaceGuestImport::read(call, surface_store_, *binding->backing_identifier,
            [this, lease, binding = *binding, writer, clear_argb, full_color, mask = context->color_mask,
                box = scissor_enabled ? std::optional { scissor } : std::nullopt](
                    UserlandHleCall& resumed, std::optional<std::vector<std::uint32_t>> pixels) {
                lease->consume();
                // The import itself may advance the CPU generation while
                // merging guest edits. No new producer may replace its writer.
                const auto current = binding.host_surface->write_stamp();
                if (!pixels || !binding_live(binding) || !native_target_live(binding) ||
                    writer != current.writer || !current.succeeded())
                    return set_gl_error(resumed, gles_abi::invalid_operation);
                const auto size = binding.host_surface->descriptor();
                DisplayFrame merged { size.width, size.height, 0, std::move(*pixels) };
                clear_gles_frame(merged, clear_argb, mask, box, binding.inverted_vertical);
                if (!commit_render_target(resumed, binding, std::move(merged)))
                    set_gl_error(resumed, gles_abi::invalid_operation);
                else if (full_color)
                    commit_full_clear(binding);
            }, lease);
        return;
    }
    {
        // Native frames carry dimensions and a surface, not CPU pixels.
        // Private GPU inputs were captured at the guest wait boundary.
        auto mapping = binding->host_surface->try_map_current_cpu(
            false, PerfCpuMapReason::SoftwareFallback);
        if (!mapping) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        *frame = mapping->frame();
    }
    clear_gles_frame(*frame, clear_argb, context->color_mask,
        scissor_enabled ? std::optional { scissor }
                        : std::nullopt,
        binding->inverted_vertical);
    if (!commit_render_target(call, *binding, std::move(*frame))) {
        set_gl_error(call, gles_abi::invalid_operation);
    } else {
        if (full_color) {
            forget_target(binding->key);
            commit_full_clear(*binding);
        }
        submit_host_work_async(call, 0,
            [renderer = renderer_, lifetime = renderer_lifetime_, target](
                DisplayFrame&) {
                renderer->invalidate(target);
                return true;
            },
            [this](UserlandHleCall& resumed,
                const std::shared_ptr<GlesWorkResult>& result) {
                if (!result || !result->succeeded())
                    set_gl_error(resumed, gles_abi::invalid_operation);
            });
    }
}

void OpenGlesHle::register_gles(UserlandHleRegistry& registry)
{
    registry.register_guest_function(
        "/QuartzCore.framework/QuartzCore", quartzcore_update_image);
    const auto add = [&registry](std::string symbol,
                         UserlandHleRegistry::Handler handler) {
        registry.register_function(std::string { opengles_image },
            std::move(symbol), std::move(handler));
    };
    const auto state = [&registry](std::string symbol,
                           UserlandHleRegistry::Handler handler) {
        registry.register_state_function(std::string { opengles_image },
            std::move(symbol), std::move(handler));
    };
    // These handlers have at most three scalar inputs and never mutate a
    // shared resource. A GLI alias uses the fourth register for its context.
    const auto context_state = [&registry](std::string symbol,
                                   UserlandHleRegistry::Handler handler) {
        registry.register_state_function(std::string { opengles_image },
            std::move(symbol), std::move(handler),
            UserlandHleRegistry::StateAbi::ContextFirst);
    };
    const auto setter = [this](StateSetter apply) {
        return [this, apply](UserlandHleCall& call) {
            (this->*apply)({ call.cpu().processor_id(), current_context(call),
                call.symbol(), &call, {} });
        };
    };
    add("_glGetError", [this](UserlandHleCall& call) {
        collect_program_draw_errors();
        auto* context = current_context(call);
        auto& error = context ? context->gl_error : thread(call).gl_error;
        call.set_return(std::exchange(error, gl_no_error));
    });
    add("_glGetString", [this](UserlandHleCall& call) {
        const auto* context = current_context(call);
        const auto& profile = open_gles_guest_capabilities(
            context ? context->guest_capabilities
                    : OpenGlesGuestCapabilitySet::MbxLiteLegacy);
        std::string_view value;
        switch (call.argument(0)) {
        case gl_vendor:
            value = profile.vendor;
            break;
        case gl_renderer:
            value = profile.renderer;
            break;
        case gl_version:
            value = context && context->client_api >= 2U ? "OpenGL ES 2.0"
                                                         : profile.version;
            break;
        case gl_shading_language_version:
            if (!context || context->client_api < 2) {
                set_gl_error(call, gles_abi::invalid_enum);
                call.set_return(0);
                return;
            }
            value = "OpenGL ES GLSL ES 1.00";
            break;
        case gl_extensions:
            call.set_return(call.intern_string(open_gles_extensions(
                context ? context->guest_capabilities
                        : OpenGlesGuestCapabilitySet::MbxLiteLegacy,
                context ? context->client_api : 1U)));
            return;
        default:
            call.set_return(0);
            return;
        }
        call.set_return(call.intern_string(value));
    });
    context_state("_glActiveTexture", setter(&OpenGlesHle::set_active_texture));
    context_state("_glClientActiveTexture", setter(&OpenGlesHle::set_client_active_texture));
    add("_glColor4f", setter(&OpenGlesHle::set_color4f));
    state("_glColor4ub", setter(&OpenGlesHle::set_color4ub));
    context_state("_glLineWidth", setter(&OpenGlesHle::set_line_width));
    context_state("_glAlphaFunc", setter(&OpenGlesHle::set_alpha_func));
    context_state("_glAlphaFuncx", setter(&OpenGlesHle::set_alpha_funcx));
    add("_glColor4x", setter(&OpenGlesHle::set_color4f));
    context_state("_glLineWidthx", setter(&OpenGlesHle::set_line_width));
    register_lighting(registry);
    const auto set_depth_range = [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (!context) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        const auto endpoint = [&](std::uint32_t raw) {
            const auto value = call.symbol() == "_glDepthRangex"
                ? fixed_float(raw) : std::bit_cast<float>(raw);
            return std::clamp(value, 0.0F, 1.0F);
        };
        ++context->raster_revision;
        context->depth_range_near = endpoint(call.argument(0));
        context->depth_range_far = endpoint(call.argument(1));
    };
    context_state("_glDepthRangef", set_depth_range);
    context_state("_glDepthRangex", set_depth_range);
    const auto client_array = [](const ContextState& context, std::uint32_t name)
        -> const ContextState::ArrayPointer* {
        auto& arrays = context.vertex_arrays();
        switch (name) {
        case gles_abi::vertex_array:
            return &arrays.vertex_array;
        case gles_abi::normal_array:
            return &arrays.normal_array;
        case gles_abi::color_array:
            return &arrays.color_array;
        case gles_abi::texture_coord_array:
            return &arrays.texture_arrays[context.client_active_texture_unit];
        default:
            return nullptr;
        }
    };
    const auto get_integer_state = [this, client_array](
        UserlandHleCall& call, bool as_float) {
        const auto name = call.argument(0);
        const bool enumerated = name == gl_compressed_texture_formats ||
            name == gles_abi::alpha_test_function ||
            name == gles_abi::blend_equation_rgb ||
            name == gles_abi::blend_equation_alpha ||
            name == gles_abi::matrix_mode_query || name == gles_abi::active_texture ||
            name == gles_abi::client_active_texture ||
            name == gles_abi::front_face_query || name == gles_abi::cull_face_mode;
        const bool fixed = call.symbol() == "_glGetFixedv" && !enumerated;
        const auto encode = [as_float, fixed](std::uint32_t value) {
            if (fixed)
                return encode_gles_real(
                    static_cast<float>(static_cast<std::int32_t>(value)), true);
            return as_float ? std::bit_cast<std::uint32_t>(static_cast<float>(value))
                            : value;
        };
        auto* context = current_context(call);
        const auto output = call.argument(1);
        if (context == nullptr || output == 0) {
            set_gl_error(call, context == nullptr ? gles_abi::invalid_operation
                                                  : gles_abi::invalid_value);
            return;
        }
        std::array<std::uint32_t, 4> values { };
        std::size_t count = 1;
        switch (call.argument(0)) {
        case gl_num_compressed_texture_formats:
            values[0] = compressed_formats.size();
            break;
        case gl_compressed_texture_formats:
            values = compressed_formats;
            count = compressed_formats.size();
            break;
        case gles_abi::max_texture_lod_bias:
            values[0] = static_cast<std::uint32_t>(gles_abi::texture_lod_bias_limit);
            break;
        case gles_abi::max_lights:
            values[0] = gles_abi::light_count;
            break;
        case gles_abi::light_model_two_side:
            values[0] = context->light_model_two_side;
            break;
        case gles_abi::pack_alignment:
            values[0] = context->pack_alignment;
            break;
        case gles_abi::unpack_alignment:
            values[0] = context->unpack.alignment;
            break;
        case gles_abi::unpack_row_length:
            values[0] = context->unpack.row_length;
            break;
        case gles_abi::unpack_skip_rows:
            values[0] = context->unpack.skip_rows;
            break;
        case gles_abi::unpack_skip_pixels:
            values[0] = context->unpack.skip_pixels;
            break;
        case gles_abi::unpack_row_bytes_apple:
            values[0] = context->unpack.row_bytes;
            break;
        case gles_abi::unpack_client_storage_apple:
            values[0] = context->unpack_client_storage ? 1U : 0U;
            break;
        case gles_abi::viewport_query:
            count = context->viewport.size();
            for (std::size_t index = 0; index < count; ++index) {
                values[index] =
                    static_cast<std::uint32_t>(context->viewport[index]);
            }
            break;
        case gles_abi::scissor_box:
            count = context->scissor_box.size();
            for (std::size_t index = 0; index < count; ++index) {
                values[index] =
                    static_cast<std::uint32_t>(context->scissor_box[index]);
            }
            break;
        case gles_abi::alpha_test:
        case gles_abi::alpha_test_function:
            if (context->client_api != 1U) {
                set_gl_error(call, gles_abi::invalid_enum);
                return;
            }
            values[0] = call.argument(0) == gles_abi::alpha_test_function
                            ? context->alpha_test.function
                            : context->enabled_capabilities.contains(
                                  gles_abi::alpha_test);
            break;
        case gles_abi::color_write_mask:
            count = context->color_mask.size();
            for (std::size_t index = 0; index < count; ++index) {
                values[index] = context->color_mask[index] ? 1U : 0U;
            }
            break;
        case gles_abi::blend_equation_rgb:
            values[0] = context->blend_equation_rgb;
            break;
        case gles_abi::blend_equation_alpha:
            values[0] = context->blend_equation_alpha;
            break;
        case gles_abi::matrix_mode_query:
            values[0] = context->matrix_mode;
            break;
        case gles_abi::read_framebuffer_binding_apple:
            values[0] = context->read_framebuffer;
            break;
        case gles_abi::max_samples_apple:
            values[0] = 4;
            break;
        case gles_abi::samples:
            values[0] = context->framebuffer_samples(context->bound_framebuffer);
            break;
        case gles_abi::sample_buffers:
            values[0] = context->framebuffer_samples(context->bound_framebuffer) != 0;
            break;
        case gles_abi::framebuffer_binding:
            values[0] = context->bound_framebuffer;
            break;
        case gles_abi::renderbuffer_binding:
            values[0] = context->bound_renderbuffer;
            break;
        case gles_abi::vertex_array_binding_oes:
            values[0] = context->bound_vertex_array;
            break;
        case gles_abi::vertex_array:
        case gles_abi::normal_array:
        case gles_abi::color_array:
        case gles_abi::texture_coord_array:
            values[0] = client_array(*context, name)->enabled;
            break;
        case gles_abi::array_buffer_binding:
            values[0] = context->bound_array_buffer;
            break;
        case gles_abi::element_array_buffer_binding:
            values[0] = context->vertex_arrays().bound_element_array_buffer;
            break;
        case gles_abi::texture_binding_cube_map:
            values[0] = guest_texture_name(
                context->texture_units[context->active_texture_unit]
                    .bound_texture_cube);
            break;
        case gles_abi::texture_binding_2d:
            values[0] = guest_texture_name(
                context->texture_units[context->active_texture_unit]
                    .bound_texture_2d);
            break;
        case gles_abi::texture_binding_rectangle_apple:
            values[0] = guest_texture_name(
                context->texture_units[context->active_texture_unit]
                    .bound_texture_rectangle);
            break;
        case gles_abi::active_texture:
            values[0] = gles_abi::texture0 + static_cast<std::uint32_t>(
                                                 context->active_texture_unit);
            break;
        case gles_abi::client_active_texture:
            values[0] =
                gles_abi::texture0 +
                static_cast<std::uint32_t>(context->client_active_texture_unit);
            break;
        case gles_abi::maximum_texture_units:
            values[0] =
                open_gles_guest_capabilities(context->guest_capabilities)
                    .texture_units;
            break;
        case gles_abi::maximum_texture_image_units:
            values[0] =
                context->client_api >= 2U
                    ? static_cast<std::uint32_t>(
                          gles_abi::programmable_texture_unit_count)
                    : open_gles_guest_capabilities(context->guest_capabilities)
                          .texture_units;
            break;
        case gles_abi::maximum_cube_map_texture_size:
        case gles_abi::maximum_texture_size:
        case gles_abi::maximum_renderbuffer_size:
            // Renderbuffers use the same texture storage as sampled images.
            values[0] =
                open_gles_guest_capabilities(context->guest_capabilities)
                    .maximum_texture_dimension;
            break;
        case gles_abi::maximum_vertex_attributes_query:
        case gles_abi::maximum_vertex_uniform_vectors:
        case gles_abi::maximum_fragment_uniform_vectors:
        case gles_abi::maximum_varying_vectors:
        case gles_abi::maximum_vertex_texture_image_units:
        case gles_abi::maximum_combined_texture_image_units: {
            if (context->client_api < 2U) {
                set_gl_error(call, gles_abi::invalid_enum);
                return;
            }
            with_program_limits(call, [this, encode](UserlandHleCall& resumed,
                                          bool ready) {
                const auto limit =
                    ready ? program_integer_limit(resumed.argument(0))
                          : std::nullopt;
                if (!limit)
                    set_gl_error(resumed, gles_abi::invalid_operation);
                else if (!resumed.memory().write32(
                             resumed.argument(1), encode(*limit)))
                    set_gl_error(resumed, gles_abi::invalid_value);
            });
            return;
        }
        case gles_abi::maximum_viewport_dimensions:
            count = 2;
            values[0] =
                open_gles_guest_capabilities(context->guest_capabilities)
                    .maximum_viewport_dimension;
            values[1] = values[0];
            break;
        case gles_abi::maximum_rectangle_texture_size_apple:
            values[0] =
                open_gles_guest_capabilities(context->guest_capabilities)
                    .maximum_texture_dimension;
            break;
        case gles_abi::maximum_texture_anisotropy:
            values[0] =
                open_gles_guest_capabilities(context->guest_capabilities)
                    .maximum_texture_anisotropy;
            if (values[0] == 0U) {
                set_gl_error(call, gles_abi::invalid_enum);
                return;
            }
            break;
        case gles_abi::front_face_query:
            values[0] = context->front_face;
            break;
        case gles_abi::cull_face_mode:
            values[0] = context->cull_mode;
            break;
        case gles_abi::depth_write_mask:
            values[0] = context->depth_mask ? 1U : 0U;
            break;
        case gles_abi::stencil_write_mask:
            values[0] = context->stencil_mask;
            break;
        default:
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        const bool signed_coordinates = call.argument(0) == gles_abi::viewport_query ||
            call.argument(0) == gles_abi::scissor_box;
        for (std::size_t index = 0; index < count; ++index) {
            const auto value = as_float && signed_coordinates
                ? std::bit_cast<std::uint32_t>(
                      static_cast<float>(static_cast<std::int32_t>(values[index])))
                : encode(values[index]);
            if (!call.memory().write32(
                    output + static_cast<std::uint32_t>(index * 4U), value)) {
                set_gl_error(call, gles_abi::invalid_value);
                return;
            }
        }
    };
    add("_glGetIntegerv", [get_integer_state](UserlandHleCall& call) {
        get_integer_state(call, false);
    });
    const auto get_real_state = [this, get_integer_state](UserlandHleCall& call) {
        auto* context = current_context(call);
        const auto output = call.argument(1);
        if (context == nullptr || output == 0) {
            set_gl_error(call, context == nullptr ? gles_abi::invalid_operation
                                                  : gles_abi::invalid_value);
            return;
        }
        const std::array<float, 16>* values { };
        std::array<float, 16> current { };
        std::size_t count { };
        if (call.argument(0) == gles_abi::depth_range) {
            current[0] = context->depth_range_near;
            current[1] = context->depth_range_far;
            values = &current;
            count = 2U;
        } else if (call.argument(0) == gles_abi::current_normal ||
            call.argument(0) == gles_abi::light_model_ambient) {
            const auto source = call.argument(0) == gles_abi::current_normal
                ? std::span<const float>(context->current_normal)
                : std::span<const float>(context->light_model_ambient);
            std::copy(source.begin(), source.end(), current.begin());
            values = &current;
            count = source.size();
        } else if (call.argument(0) == gles_abi::current_color) {
            std::copy(context->current_color.begin(),
                context->current_color.end(), current.begin());
            values = &current;
            count = context->current_color.size();
        } else if (call.argument(0) == gles_abi::line_width_query) {
            current[0] = context->line_width;
            values = &current;
            count = 1U;
        } else if (call.argument(0) == gles_abi::alpha_test_reference &&
                   context->client_api == 1U) {
            current[0] = context->alpha_test.reference;
            values = &current;
            count = 1U;
        } else if (call.argument(0) == gles_abi::modelview_matrix_query) {
            values = &context->modelview_matrix.values();
            count = values->size();
        } else if (call.argument(0) == gles_abi::projection_matrix_query) {
            values = &context->projection_matrix.values();
            count = values->size();
        } else if (call.argument(0) == gles_abi::texture_matrix_query) {
            values = &context->texture_units[context->active_texture_unit]
                          .texture_matrix.values();
            count = values->size();
        } else {
            get_integer_state(call, call.symbol() == "_glGetFloatv");
            return;
        }
        const bool fixed = call.symbol() == "_glGetFixedv";
        for (std::size_t index = 0; index < count; ++index) {
            if (!call.memory().write32(
                    output + static_cast<std::uint32_t>(index * 4U),
                    encode_gles_real((*values)[index], fixed))) {
                set_gl_error(call, gles_abi::invalid_value);
                return;
            }
        }
    };
    add("_glGetFloatv", get_real_state);
    add("_glGetFixedv", get_real_state);

    context_state("_glMatrixMode", setter(&OpenGlesHle::set_matrix_mode));
    context_state("_glLoadIdentity", setter(&OpenGlesHle::set_load_identity));
    add("_glLoadMatrixf", setter(&OpenGlesHle::matrix_data));
    add("_glLoadMatrixx", setter(&OpenGlesHle::matrix_data));
    add("_glMultMatrixf", setter(&OpenGlesHle::matrix_data));
    add("_glMultMatrixx", setter(&OpenGlesHle::matrix_data));
    context_state("_glTranslatef", setter(&OpenGlesHle::transform));
    context_state("_glTranslatex", setter(&OpenGlesHle::transform));
    context_state("_glScalef", setter(&OpenGlesHle::transform));
    context_state("_glScalex", setter(&OpenGlesHle::transform));
    state("_glRotatef", setter(&OpenGlesHle::transform));
    add("_glRotatex", setter(&OpenGlesHle::transform));
    add("_glOrthof", setter(&OpenGlesHle::projection));
    add("_glOrthox", setter(&OpenGlesHle::projection));
    add("_glFrustumf", setter(&OpenGlesHle::projection));
    add("_glFrustumx", setter(&OpenGlesHle::projection));
    context_state("_glPushMatrix", setter(&OpenGlesHle::set_push_matrix));
    context_state("_glPopMatrix", setter(&OpenGlesHle::set_pop_matrix));
    state("_glClearColor", setter(&OpenGlesHle::set_clear_color));
    add("_glClearColorx", [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        for (std::size_t index = 0; index < 4; ++index) {
            context->clear_color[index] = call.argument(index);
        }
        const auto channel = [](std::uint32_t fixed) {
            const auto signed_value = static_cast<std::int32_t>(fixed);
            return static_cast<std::uint32_t>(
                std::clamp(signed_value, 0, 65'536) * 255 / 65'536);
        };
        const auto red = channel(context->clear_color[0]);
        const auto green = channel(context->clear_color[1]);
        const auto blue = channel(context->clear_color[2]);
        const auto alpha = channel(context->clear_color[3]);
        context->clear_argb =
            (alpha << 24U) | (red << 16U) | (green << 8U) | blue;
    });
    add("_glClear", [this](UserlandHleCall& call) { clear(call); });
    add("_glViewport", setter(&OpenGlesHle::set_viewport));
    add("_glScissor", setter(&OpenGlesHle::set_scissor));
    add("_glColorMask", setter(&OpenGlesHle::set_color_mask));
    context_state("_glDepthMask", setter(&OpenGlesHle::set_depth_mask));
    context_state("_glClearDepthx", [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (!context) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        const auto value = static_cast<std::int32_t>(call.argument(0));
        context->depth_clear =
            static_cast<float>(std::clamp(value, 0, 65'536)) / 65'536.0F;
    });
    context_state("_glStencilMask", setter(&OpenGlesHle::set_stencil_mask));
    context_state("_glFrontFace", setter(&OpenGlesHle::set_front_face));
    context_state("_glCullFace", setter(&OpenGlesHle::set_cull_face));
    context_state("_glEnable", setter(&OpenGlesHle::set_enable));
    context_state("_glDisable", setter(&OpenGlesHle::set_disable));
    add("_glIsEnabled", [this, client_array](UserlandHleCall& call) {
        const auto* context = current_context(call);
        if (context == nullptr) {
            call.set_return(0);
            return;
        }
        if (const auto* array = client_array(*context, call.argument(0))) {
            call.set_return(array->enabled);
            return;
        }
        const auto& unit = context->texture_units[context->active_texture_unit];
        const auto enabled =
            call.argument(0) == gles_abi::texture_2d ? unit.texture_2d_enabled
            : call.argument(0) == gles_abi::texture_rectangle_apple
                ? unit.texture_rectangle_enabled
                : context->enabled_capabilities.contains(call.argument(0));
        call.set_return(enabled ? 1U : 0U);
    });
    const auto generate_names = [this](UserlandHleCall& call) {
        const auto signed_count = static_cast<std::int32_t>(call.argument(0));
        const auto output = call.argument(1);
        if (current_context(call) == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        if (signed_count < 0 || (signed_count != 0 && output == 0)) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        const auto texture_names = call.symbol() == "_glGenTextures";
        const auto count = static_cast<std::uint32_t>(signed_count);
        for (std::uint32_t index = 0; index < count; ++index) {
            std::uint32_t name;
            if (texture_names) {
                while (!next_texture_name_ ||
                       texture_names_.contains(next_texture_name_))
                    ++next_texture_name_;
                name = next_texture_name_++;
                texture_names_.emplace(name, resources_.generate_texture());
            } else {
                name = resources_.generate_buffer();
            }
            if (!call.memory().write32(output + index * 4U, name)) {
                set_gl_error(call, gl_invalid_value);
                break;
            }
        }
    };
    add("_glGenTextures", generate_names);
    add("_glGenBuffers", generate_names);
    add("_glIsTexture", [this](UserlandHleCall& call) {
        const auto found = texture_names_.find(call.argument(0));
        call.set_return(found != texture_names_.end() &&
                        resources_.has_texture(found->second));
    });
    add("_glIsBuffer", [this](UserlandHleCall& call) {
        call.set_return(resources_.has_buffer(call.argument(0)) ? 1U : 0U);
    });

    state("_glBindTexture", setter(&OpenGlesHle::set_bind_texture));
    add("_glBindBuffer", setter(&OpenGlesHle::set_bind_buffer));
    add("_glDeleteTextures",
        [this](UserlandHleCall& call) { delete_names(call); });
    add("_glDeleteBuffers",
        [this](UserlandHleCall& call) { delete_names(call); });
    context_state("_glPixelStorei", setter(&OpenGlesHle::set_pixel_storei));
    const auto texture_image = [this](UserlandHleCall& call,
                                   ContextState& context,
                                   std::int32_t level)
        -> std::optional<std::pair<std::uint32_t, std::uint32_t>> {
        const auto target = call.argument(0);
        const bool cube = target >= gles_abi::cube_positive_x &&
                          target <= gles_abi::cube_negative_z;
        if (cube && (level < 0 || static_cast<std::uint32_t>(level) >=
                                      gles_abi::cube_face_stride)) {
            set_gl_error(call, gles_abi::invalid_value);
            return std::nullopt;
        }
        const auto image_level = static_cast<std::uint32_t>(level) +
                                 (cube ? (target - gles_abi::cube_positive_x) *
                                             gles_abi::cube_face_stride
                                       : 0U);
        if (!cube && target != gles_abi::texture_2d &&
            target != gles_abi::texture_rectangle_apple) {
            set_gl_error(call, gles_abi::invalid_enum);
            return std::nullopt;
        }
        const auto binding = active_texture(
            context, cube ? gles_abi::texture_cube_map : target);
        return std::pair { binding, image_level };
    };
    const auto generate_mipmap = [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        const auto target = call.argument(0);
        const bool cube = target == gles_abi::texture_cube_map;
        if (!context || (!cube && target != gles_abi::texture_2d)) {
            set_gl_error(call,
                context ? gles_abi::invalid_enum : gles_abi::invalid_operation);
            return;
        }
        const auto name = active_texture(*context, target);
        const auto error = generate_texture_mipmaps(resources_, name, cube);
        if (error != gles_abi::no_error)
            set_gl_error(call, error);
    };
    add("_glGenerateMipmap", generate_mipmap);
    add("_glGenerateMipmapOES", generate_mipmap);
    add("_glTexImage2D", [this, texture_image](UserlandHleCall& call) {
        auto* context = current_context(call);
        const auto level = static_cast<std::int32_t>(call.argument(1));
        const auto width = static_cast<std::int32_t>(call.argument(3));
        const auto height = static_cast<std::int32_t>(call.argument(4));
        const auto border = static_cast<std::int32_t>(call.argument(5));
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        const auto image = texture_image(call, *context, level);
        if (!image)
            return;
        const auto [binding, image_level] = *image;
        if (level < 0 || width < 0 || height < 0 || border != 0) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        const auto error = resources_.upload_texture_2d(call.memory(), binding,
            image_level, call.argument(2), static_cast<std::uint32_t>(width),
            static_cast<std::uint32_t>(height), call.argument(6),
            call.argument(7), call.argument(8),
            texture_unpack(call, context->unpack,
                static_cast<std::uint32_t>(width),
                static_cast<std::uint32_t>(height)),
            texture_client_bitmap_profile(call, context->guest_capabilities));
        if (error != gles_abi::no_error)
            return set_gl_error(call, error);
        if (!image_level)
            retire_texture_target(binding);
    });
    add("_glCompressedTexImage2D", [this, texture_image](
                                       UserlandHleCall& call) {
        auto* context = current_context(call);
        const auto level = static_cast<std::int32_t>(call.argument(1));
        const auto width = static_cast<std::int32_t>(call.argument(3));
        const auto height = static_cast<std::int32_t>(call.argument(4));
        const auto border = static_cast<std::int32_t>(call.argument(5));
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        const auto image = texture_image(call, *context, level);
        if (!image)
            return;
        const auto [binding, image_level] = *image;
        const auto format = call.argument(2);
        if (std::ranges::find(compressed_formats, format) ==
            compressed_formats.end()) {
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        if (level < 0 || width <= 0 || height <= 0 || border != 0) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        const auto error =
            resources_.upload_compressed_texture_2d(call.memory(), binding,
                image_level, format, static_cast<std::uint32_t>(width),
                static_cast<std::uint32_t>(height), call.argument(6),
                call.argument(7));
        if (error != gles_abi::no_error)
            return set_gl_error(call, error);
        if (!image_level)
            retire_texture_target(binding);
    });
    // A partial upload to a GPU-owned image must preserve the other texels.
    // Use the same ordered GPU copy as framebuffer-to-texture transfers.
    const auto copy_region = [this](UserlandHleCall& call, std::uint32_t name,
                                 std::uint32_t level, HostRectangle destination,
                                 std::shared_ptr<HostSurface> source,
                                 std::shared_ptr<void> source_owner,
                                 HostRectangle region, HostRotation rotation,
                                 std::optional<std::uint32_t> redefine = {},
                                 std::uint32_t conversion = gles_abi::rgba) {
        auto* texture = resources_.texture(name);
        if (!texture || !source || !source_owner)
            return set_gl_error(call, gles_abi::invalid_operation);
        auto found = texture->levels.find(level);
        GlesResourceStore::TextureLevel storage;
        if (redefine) {
            storage.width = region.width;
            storage.height = region.height;
            storage.internal_format = *redefine;
            storage.set_pixels(std::vector<std::uint32_t>(
                static_cast<std::size_t>(region.width) * region.height));
        } else if (found == texture->levels.end()) {
            return set_gl_error(call, gles_abi::invalid_operation);
        }
        const auto& image = redefine ? storage : found->second;
        if (destination.x < 0 || destination.y < 0 ||
            static_cast<std::uint64_t>(destination.x) + region.width > image.width ||
            static_cast<std::uint64_t>(destination.y) + region.height > image.height)
            return set_gl_error(call, gles_abi::invalid_value);
        const auto old = image.host_surface;
        const bool clone = old && !image.surface_id &&
                           (old == source || image.native_lifetime.use_count() > 1);
        auto target = old;
        std::shared_ptr<void> owner;
        std::shared_ptr<GlesResourceStore::TextureLevel> candidate;
        if (!old || clone) {
            auto allocated = resources_.allocate_texture_target(image, renderer_,
                renderer_lifetime_, renderer_owner_, texture_render_target_namespace,
                clone || redefine.has_value());
            if (!allocated)
                return set_gl_error(call, gles_abi::out_of_memory);
            candidate = std::make_shared<GlesResourceStore::TextureLevel>(std::move(*allocated));
            candidate->render_target_inverted_vertical = true;
            target = candidate->host_surface;
            owner = candidate->native_lifetime;
        } else if (image.surface_id) {
            owner = surface_store_->acquire_transport_lease(*image.surface_id);
        } else {
            owner = image.native_lifetime;
        }
        if (!owner || target == source)
            return set_gl_error(call, gles_abi::invalid_operation);
        const HostRectangle full { 0, 0, image.width, image.height };
        submit_host_work_async(call, 0,
            [renderer = renderer_, source, target, source_owner, owner,
                previous = clone ? old : nullptr, previous_owner = image.native_lifetime,
                full, region, destination, rotation, conversion](DisplayFrame& frame) {
                const auto encoder = renderer->create_command_encoder();
                if (!encoder)
                    return false;
                target->begin_mutation();
                if (previous && !encoder->copy(previous, target, full, full))
                    return false;
                frame.host_surface = target;
                return encoder->copy(source, target, region, destination,
                    HostCompositeMode::Copy, 255, HostFilter::Nearest, rotation) &&
                    (conversion == gles_abi::rgba ||
                        convert_copy_format(*renderer, frame, destination, conversion));
            },
            [this, name, level, target, candidate, owner_id = renderer_owner_](
                UserlandHleCall& resumed, const std::shared_ptr<GlesWorkResult>& result) {
                auto* object = resources_.texture(name);
                if (!result || !result->succeeded() || !object || owner_id != renderer_owner_)
                    return set_gl_error(resumed, gles_abi::invalid_operation);
                if (candidate)
                    object->levels.insert_or_assign(level, std::move(*candidate));
                auto& updated = object->levels.at(level);
                if (updated.host_surface != target)
                    return set_gl_error(resumed, gles_abi::invalid_operation);
                resources_.update_texture_render_target_generation(name, level);
            }, {}, source, target);
    };
    const auto copy_texture = [this, texture_image, copy_region](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (!context || program_flush_failed_)
            return set_gl_error(call, gles_abi::invalid_operation);
        const bool sub = call.symbol() == "_glCopyTexSubImage2D";
        const auto level = static_cast<std::int32_t>(call.argument(1));
        const auto image = texture_image(call, *context, level);
        if (!image)
            return;
        const auto x = static_cast<std::int32_t>(call.argument(sub ? 4 : 3));
        const auto y = static_cast<std::int32_t>(call.argument(sub ? 5 : 4));
        const auto width = call.argument(sub ? 6 : 5);
        const auto height = call.argument(sub ? 7 : 6);
        const auto maximum = open_gles_guest_capabilities(
            context->guest_capabilities).maximum_texture_dimension;
        const bool cube = call.argument(0) >= gles_abi::cube_positive_x &&
                          call.argument(0) <= gles_abi::cube_negative_z;
        if (level < 0 || static_cast<unsigned>(level) >= static_cast<unsigned>(std::bit_width(maximum)) ||
            (!sub && (call.argument(7) || (cube && width != height) ||
                (level > 0 && ((width && !std::has_single_bit(width)) ||
                              (height && !std::has_single_bit(height)))))) ||
            (call.argument(0) == gles_abi::texture_rectangle_apple && level) ||
            width > (maximum >> level) || height > (maximum >> level) ||
            static_cast<std::uint64_t>(width) * height > gles_abi::maximum_resource_bytes / 4U)
            return set_gl_error(call, gles_abi::invalid_value);
        const auto [name, index] = *image;
        const auto* object = resources_.texture(name);
        if (!object || (sub && !object->levels.contains(index)))
            return set_gl_error(call, gles_abi::invalid_operation);
        const auto* old = sub ? &object->levels.at(index) : nullptr;
        if (old && old->publication_failed)
            return set_gl_error(call, gles_abi::invalid_operation);
        auto format = old ? old->internal_format : call.argument(2);
        if (old && format == gles_abi::bgra_apple)
            format = gles_abi::rgba;
        if (format != gles_abi::rgba && format != gles_abi::rgb &&
            format != gles_abi::alpha && format != gles_abi::luminance &&
            format != gles_abi::luminance_alpha)
            return set_gl_error(call, sub ? gles_abi::invalid_operation : gles_abi::invalid_enum);
        const HostRectangle destination {
            sub ? static_cast<std::int32_t>(call.argument(2)) : 0,
            sub ? static_cast<std::int32_t>(call.argument(3)) : 0, width, height };
        if (old && (destination.x < 0 || destination.y < 0 ||
                static_cast<std::uint64_t>(destination.x) + width > old->width ||
                static_cast<std::uint64_t>(destination.y) + height > old->height))
            return set_gl_error(call, gles_abi::invalid_value);
        const auto input = resolve_read_target(call, *context);
        if (!input)
            return;
        const auto* source = framebuffer_level(*context, context->read_framebuffer);
        const auto source_format = source ? source->base_format() : gles_abi::rgba;
        const bool alpha = format == gles_abi::rgba || format == gles_abi::alpha ||
                           format == gles_abi::luminance_alpha;
        if ((alpha && source_format != gles_abi::rgba) ||
            (source_format != gles_abi::rgba && source_format != gles_abi::rgb))
            return set_gl_error(call, gles_abi::invalid_operation);
        if (!width || !height) {
            if (!sub) {
                const auto error = resources_.upload_texture_2d(call.memory(), name, index,
                    format, width, height, format, gles_abi::unsigned_byte, 0, {}, {});
                if (error)
                    set_gl_error(call, error);
            }
            return;
        }
        if (x < 0 || y < 0)
            return set_gl_error(call, gles_abi::invalid_value);
        const auto redefine = sub ? std::nullopt : std::optional { format };
        if (input->host_surface && renderer_->accelerated()) {
            const auto size = input->host_surface->descriptor();
            if (static_cast<std::uint64_t>(x) + width > size.width ||
                static_cast<std::uint64_t>(y) + height > size.height)
                return set_gl_error(call, gles_abi::invalid_value);
            const auto flip = !input->inverted_vertical;
            const auto top = flip ? static_cast<std::int32_t>(size.height - height) - y : y;
            return copy_region(call, name, index, destination,
                input->host_surface, retain_native_target(*input), { x, top, width, height },
                flip ? HostRotation::FlipVertical : HostRotation::Identity, redefine, format);
        }
        // Display snapshots and conversions use the same GL row origin and
        // capture boundary as ReadPixels. Expand guest base formats to RGBA
        // before the upload so no host texture swizzle extension is required.
        capture_read_frame(call, *input,
            [this, copy_region, name, index, destination, format, redefine,
                left = static_cast<std::uint32_t>(x), bottom = static_cast<std::uint32_t>(y)](
                    UserlandHleCall& resumed, const DisplayFrame& frame, bool inverted) {
                const auto w = destination.width, h = destination.height;
                if (left > frame.width || w > frame.width - left ||
                    bottom > frame.height || h > frame.height - bottom ||
                    frame.pixels.size() != static_cast<std::size_t>(frame.width) * frame.height)
                    return set_gl_error(resumed, gles_abi::invalid_value);
                std::vector<std::uint32_t> pixels(static_cast<std::size_t>(w) * h);
                for (auto row = 0U; row < h; ++row) {
                    const auto sy = inverted ? bottom + row : frame.height - 1 - bottom - row;
                    for (auto column = 0U; column < w; ++column) {
                        const auto pixel = frame.pixels[static_cast<std::size_t>(sy) *
                            frame.width + left + column];
                        const auto luminance = ((pixel >> 16) & 255U) * 0x010101U;
                        const auto a = pixel & 0xff000000U;
                        pixels[static_cast<std::size_t>(row) * w + column] =
                            format == gles_abi::rgb ? pixel | 0xff000000U :
                            format == gles_abi::alpha ? a :
                            format == gles_abi::luminance ? luminance | 0xff000000U :
                            format == gles_abi::luminance_alpha ? luminance | a : pixel;
                    }
                }
                GlesResourceStore::TextureLevel patch { w, h, format, std::move(pixels), {}, 0 };
                const auto upload = resources_.allocate_texture_target(patch, renderer_,
                    renderer_lifetime_, renderer_owner_, texture_render_target_namespace, false);
                if (!upload)
                    return set_gl_error(resumed, gles_abi::out_of_memory);
                copy_region(resumed, name, index, destination, upload->host_surface,
                    upload->native_lifetime, { 0, 0, w, h }, HostRotation::Identity, redefine);
            });
    };
    add("_glCopyTexSubImage2D", copy_texture);
    add("_glCopyTexImage2D", copy_texture);
    add("_glTexSubImage2D", [this, texture_image, copy_region](UserlandHleCall& call) {
        auto* context = current_context(call);
        const auto level = static_cast<std::int32_t>(call.argument(1));
        const auto x = static_cast<std::int32_t>(call.argument(2));
        const auto y = static_cast<std::int32_t>(call.argument(3));
        const auto width = static_cast<std::int32_t>(call.argument(4));
        const auto height = static_cast<std::int32_t>(call.argument(5));
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        const auto image = texture_image(call, *context, level);
        if (!image)
            return;
        const auto [binding, image_level] = *image;
        if (level < 0 || x < 0 || y < 0 || width < 0 || height < 0) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        auto* texture = resources_.texture(binding);
        if (texture && texture->levels.contains(image_level) &&
            texture->levels.at(image_level).publication_failed)
            return set_gl_error(call, gles_abi::invalid_operation);
        if (texture && width && height && texture->levels.contains(image_level)) {
            const auto& destination = texture->levels.at(image_level);
            const auto& surface = destination.host_surface;
            if (surface && destination.argb_generation !=
                    std::max(surface->cpu_generation(), surface->gpu_generation())) {
                const auto w = static_cast<std::uint32_t>(width);
                const auto h = static_cast<std::uint32_t>(height);
                if (!call.argument(8) || static_cast<std::uint64_t>(x) + w > destination.width ||
                    static_cast<std::uint64_t>(y) + h > destination.height)
                    return set_gl_error(call, gles_abi::invalid_value);
                GlesResourceStore staging;
                staging.ensure_texture(1);
                const auto error = staging.upload_texture_2d(call.memory(), 1, 0,
                    destination.internal_format, w, h, call.argument(6), call.argument(7),
                    call.argument(8), texture_unpack(call, context->unpack, w, h),
                    texture_client_bitmap_profile(call, context->guest_capabilities));
                if (error != gles_abi::no_error)
                    return set_gl_error(call, error);
                const auto patch = resources_.allocate_texture_target(
                    staging.texture(1)->levels.at(0), renderer_, renderer_lifetime_,
                    renderer_owner_, texture_render_target_namespace, false);
                if (!patch)
                    return set_gl_error(call, gles_abi::out_of_memory);
                return copy_region(call, binding, image_level, { x, y, w, h },
                    patch->host_surface, patch->native_lifetime, { 0, 0, w, h },
                    HostRotation::Identity);
            }
        }
        const auto error = resources_.update_texture_2d(call.memory(), binding,
            image_level, static_cast<std::uint32_t>(x),
            static_cast<std::uint32_t>(y), static_cast<std::uint32_t>(width),
            static_cast<std::uint32_t>(height), call.argument(6),
            call.argument(7), call.argument(8),
            texture_unpack(call, context->unpack,
                static_cast<std::uint32_t>(width),
                static_cast<std::uint32_t>(height)),
            texture_client_bitmap_profile(call, context->guest_capabilities));
        if (error != gles_abi::no_error)
            set_gl_error(call, error);
    });
    state("_glTexParameteri", setter(&OpenGlesHle::set_tex_parameteri));
    add("_glTexParameterf", setter(&OpenGlesHle::set_tex_parameterf));
    add("_glTexParameterx", setter(&OpenGlesHle::set_tex_parameterx));
    add("_glTexEnvi", setter(&OpenGlesHle::set_tex_envi));
    add("_glTexEnvf", setter(&OpenGlesHle::set_tex_envf));
    add("_glTexEnvx", setter(&OpenGlesHle::set_tex_envx));
    add("_glTexEnvfv", setter(&OpenGlesHle::set_tex_envfv));
    add("_glTexEnvxv", setter(&OpenGlesHle::set_tex_envfv));
    const auto parameter_vector = [this](StateSetter apply) {
        return [this, apply](UserlandHleCall& call) {
            const auto raw = call.memory().read32(call.argument(2));
            if (!raw)
                return set_gl_error(call, gles_abi::invalid_value);
            const std::array words { call.argument(0), call.argument(1), *raw };
            (this->*apply)({ call.cpu().processor_id(), current_context(call),
                call.symbol(), nullptr, words });
        };
    };
    add("_glTexParameteriv", parameter_vector(&OpenGlesHle::set_tex_parameteri));
    add("_glTexParameterfv", parameter_vector(&OpenGlesHle::set_tex_parameterf));
    const auto get_texture_environment = [this](UserlandHleCall& call) {
        const auto* context = current_context(call);
        const auto output = call.argument(2);
        if (context == nullptr || output == 0) {
            set_gl_error(call, context == nullptr ? gles_abi::invalid_operation
                                                  : gles_abi::invalid_value);
            return;
        }
        const auto& unit = context->texture_units[context->active_texture_unit];
        const auto& environment = unit.texture_environment;
        const auto target = call.argument(0);
        const auto name = call.argument(1);
        const auto scalar = [&]() -> std::optional<float> {
            if (target == gl_point_sprite_oes && name == gl_coord_replace_oes)
                return unit.coordinate_replace ? 1.0F : 0.0F;
            if (target == gles_abi::texture_filter_control &&
                name == gles_abi::texture_lod_bias)
                return environment.lod_bias;
            if (target != gles_abi::texture_environment)
                return std::nullopt;
            switch (name) {
            case gles_abi::texture_environment_mode:
                return static_cast<float>(environment.mode);
            case gles_abi::combine_rgb:
                return static_cast<float>(environment.combine_rgb);
            case gles_abi::combine_alpha:
                return static_cast<float>(environment.combine_alpha);
            case gles_abi::rgb_scale:
                return environment.rgb_scale;
            case gles_abi::alpha_scale:
                return environment.alpha_scale;
            default:
                break;
            }
            if (name >= gles_abi::source0_rgb && name <= gles_abi::source2_rgb)
                return static_cast<float>(
                    environment.rgb_sources[name - gles_abi::source0_rgb]);
            if (name >= gles_abi::source0_alpha &&
                name <= gles_abi::source2_alpha)
                return static_cast<float>(
                    environment.alpha_sources[name - gles_abi::source0_alpha]);
            if (name >= gles_abi::operand0_rgb &&
                name <= gles_abi::operand2_rgb)
                return static_cast<float>(
                    environment.rgb_operands[name - gles_abi::operand0_rgb]);
            if (name >= gles_abi::operand0_alpha &&
                name <= gles_abi::operand2_alpha)
                return static_cast<float>(environment
                        .alpha_operands[name - gles_abi::operand0_alpha]);
            return std::nullopt;
        };
        const bool color = target == gles_abi::texture_environment &&
                           name == gles_abi::texture_environment_color;
        const auto value = color ? std::optional<float> { } : scalar();
        if (!color && !value) {
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        const std::span<const float> values =
            color ? std::span<const float> { environment.color }
                  : std::span<const float> { &*value, 1U };
        if (output > std::numeric_limits<std::uint32_t>::max() -
                         (values.size_bytes() - 1U)) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        const bool fixed = call.symbol() == "_glGetTexEnvxv";
        const bool integer = call.symbol() == "_glGetTexEnviv" ||
            (fixed && !color && name != gles_abi::texture_lod_bias &&
                name != gles_abi::rgb_scale && name != gles_abi::alpha_scale);
        const double scale =
            color ? std::numeric_limits<std::int32_t>::max() : 1.0;
        for (std::size_t index = 0; index < values.size(); ++index) {
            const auto raw = integer
                                 ? static_cast<std::uint32_t>(
                                       std::lround(values[index] * scale))
                                 : encode_gles_real(values[index], fixed);
            if (!call.memory().write32(
                    output + static_cast<std::uint32_t>(index * 4U), raw)) {
                set_gl_error(call, gles_abi::invalid_value);
                return;
            }
        }
    };
    add("_glGetTexEnviv", get_texture_environment);
    add("_glGetTexEnvfv", get_texture_environment);
    add("_glGetTexEnvxv", get_texture_environment);
    add("_glTexImageCoreSurfaceAPPLE", [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        const auto target = call.argument(0);
        if (target != gles_abi::texture_2d &&
            target != gles_abi::texture_rectangle_apple) {
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        const auto identifier = core_surface_identifier(call, call.argument(1));
        if (!identifier) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        const auto binding = active_texture(*context, target);
        const auto error = resources_.import_surface_texture(
            call.memory(), binding, *surface_store_, *identifier, false);
        if (error != gles_abi::no_error)
            set_gl_error(call, error);
    });
    add("_glFinishTextureAPPLE", [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        const auto target = call.argument(0);
        if (target != gles_abi::texture_2d &&
            target != gles_abi::texture_rectangle_apple) {
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        const auto binding = active_texture(*context, target);
        const auto error = resources_.refresh_surface_texture(
            call.memory(), binding, *surface_store_);
        if (error != gles_abi::no_error)
            set_gl_error(call, error);
    });
    const auto buffer_binding =
        [this](UserlandHleCall& call) -> std::optional<std::uint32_t> {
        const auto* context = current_context(call);
        if (!context) {
            set_gl_error(call, gles_abi::invalid_operation);
            return std::nullopt;
        }
        switch (call.argument(0)) {
        case gles_abi::array_buffer:
            return context->bound_array_buffer;
        case gles_abi::element_array_buffer:
            return context->vertex_arrays().bound_element_array_buffer;
        default:
            set_gl_error(call, gles_abi::invalid_enum);
            return std::nullopt;
        }
    };
    add("_glBufferData", [this, buffer_binding](UserlandHleCall& call) {
        const auto binding = buffer_binding(call);
        if (!binding)
            return;
        const auto size = static_cast<std::int32_t>(call.argument(1));
        if (size < 0) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        if (call.argument(3) != gles_abi::static_draw &&
            call.argument(3) != gles_abi::dynamic_draw &&
            call.argument(3) != gles_abi::stream_draw) {
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        const auto error = resources_.upload_buffer(call.memory(), *binding,
            static_cast<std::uint32_t>(size), call.argument(2),
            call.argument(3));
        if (error != gles_abi::no_error)
            set_gl_error(call, error);
    });
    add("_glBufferSubData", [this, buffer_binding](UserlandHleCall& call) {
        const auto binding = buffer_binding(call);
        if (!binding)
            return;
        const auto offset = static_cast<std::int32_t>(call.argument(1));
        const auto size = static_cast<std::int32_t>(call.argument(2));
        if (offset < 0 || size < 0) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        const auto error = resources_.update_buffer(call.memory(), *binding,
            static_cast<std::uint32_t>(offset),
            static_cast<std::uint32_t>(size), call.argument(3));
        if (error != gles_abi::no_error)
            set_gl_error(call, error);
    });
    add("_glMapBufferOES", [this, buffer_binding](UserlandHleCall& call) {
        const auto binding = buffer_binding(call);
        call.set_return(0);
        if (!binding)
            return;
        if (call.argument(1) != gles_abi::write_only_oes) {
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        const auto* buffer = resources_.buffer(*binding);
        if (!buffer || buffer->mapped_address != 0) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        if (buffer->bytes.empty()) {
            set_gl_error(call, gles_abi::out_of_memory);
            return;
        }
        constexpr auto page_mask = AddressSpace::page_size - 1U;
        const auto size =
            (static_cast<std::uint32_t>(buffer->bytes.size()) + page_mask) &
            ~page_mask;
        auto& memory = call.memory();
        const AddressSpace::ExclusiveAccess access { memory };
        const auto address = mach_support::find_free_guest_region(
            memory, mach_support::default_dynamic_base, size);
        if (!address ||
            !resources_.map_buffer(memory, *binding, *address, size)) {
            set_gl_error(call, gles_abi::out_of_memory);
            return;
        }
        call.set_return(*address);
    });
    add("_glUnmapBufferOES", [this, buffer_binding](UserlandHleCall& call) {
        const auto binding = buffer_binding(call);
        call.set_return(0);
        if (!binding)
            return;
        const auto* buffer = resources_.buffer(*binding);
        if (!buffer || buffer->mapped_address == 0) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        call.set_return(
            resources_.unmap_buffer(call.memory(), *binding) ? 1U : 0U);
    });
    add("_glGetBufferPointervOES", [this, buffer_binding](UserlandHleCall& call) {
        const auto binding = buffer_binding(call);
        if (!binding)
            return;
        if (call.argument(1) != gles_abi::buffer_map_pointer_oes) {
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        const auto* buffer = resources_.buffer(*binding);
        if (!buffer) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        const auto output = call.argument(2);
        if (!output || !call.write32(output, buffer->mapped_address))
            set_gl_error(call, gles_abi::invalid_value);
    });
    add("_glGetBufferParameteriv", [this, buffer_binding](UserlandHleCall& call) {
        const auto binding = buffer_binding(call);
        if (!binding)
            return;
        const auto* buffer = resources_.buffer(*binding);
        if (buffer == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        if (call.argument(2) == 0) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        std::uint32_t value { };
        switch (call.argument(1)) {
        case gles_abi::buffer_size:
            value = static_cast<std::uint32_t>(buffer->bytes.size());
            break;
        case gles_abi::buffer_usage:
            value = buffer->usage;
            break;
        case gles_abi::buffer_access_oes:
            value = gles_abi::write_only_oes;
            break;
        case gles_abi::buffer_mapped_oes:
            value = buffer->mapped_address != 0 ? 1U : 0U;
            break;
        default:
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        if (!call.write32(call.argument(2), value))
            set_gl_error(call, gles_abi::invalid_value);
    });
    state("_glVertexPointer", setter(&OpenGlesHle::set_vertex_pointer));
    add("_glNormalPointer", setter(&OpenGlesHle::set_normal_pointer));
    state("_glColorPointer", setter(&OpenGlesHle::set_color_pointer));
    state("_glTexCoordPointer", setter(&OpenGlesHle::set_tex_coord_pointer));
    state("_glEnableClientState", setter(&OpenGlesHle::set_client_array));
    state("_glDisableClientState", setter(&OpenGlesHle::set_client_array));
    context_state("_glClearStencil", [this](UserlandHleCall& call) {
        if (auto* context = current_context(call))
            context->stencil_clear = call.argument(0);
        else
            set_gl_error(call, gles_abi::invalid_operation);
    });
    context_state("_glPolygonOffset", [this](UserlandHleCall& call) {
        if (auto* context = current_context(call)) {
            ++context->raster_revision;
            context->polygon_factor = std::bit_cast<float>(call.argument(0));
            context->polygon_units = std::bit_cast<float>(call.argument(1));
        } else {
            set_gl_error(call, gles_abi::invalid_operation);
        }
    });
    state("_glBlendFuncSeparate", setter(&OpenGlesHle::set_blend_func));
    state("_glBlendFuncSeparateOES", setter(&OpenGlesHle::set_blend_func));
    context_state("_glBlendFunc", setter(&OpenGlesHle::set_blend_func));
    context_state("_glBlendEquation", setter(&OpenGlesHle::set_blend_equation));
    context_state("_glBlendEquationOES", setter(&OpenGlesHle::set_blend_equation));
    context_state("_glBlendEquationSeparate", setter(&OpenGlesHle::set_blend_equation));
    context_state("_glBlendEquationSeparateOES", setter(&OpenGlesHle::set_blend_equation));
    add("_glDrawArrays", [this](UserlandHleCall& call) { draw(call, false); });
    add("_glDrawElements", [this](UserlandHleCall& call) { draw(call, true); });
    add("_glReadPixels", [this](UserlandHleCall& call) { read_pixels(call); });
    add("_glFlush",
        [this](UserlandHleCall& call) { finish_async(call, false); });
    add("_glFinish",
        [this](UserlandHleCall& call) { finish_async(call, true); });
    registry.register_prefix(std::string { opengles_image }, "_gl",
        [this](UserlandHleCall& call) { unsupported(call); });
}

void OpenGlesHle::unsupported(UserlandHleCall& call)
{
    // Most GLES 1.1 state setters are safe to defer until the renderer consumes
    // them. The public prefix hook is still essential: it prevents any call
    // from falling through into the PowerVR command-stream implementation.
    if (unsupported_trace_count_ < maximum_unsupported_traces) {
        call.output().write(
            "[opengles] deferred symbol=" + std::string { call.symbol() } +
            " pid=" + std::to_string(call.process_id()) + "\n");
        ++unsupported_trace_count_;
    }
    call.set_return(0);
}

} // namespace ilemu
