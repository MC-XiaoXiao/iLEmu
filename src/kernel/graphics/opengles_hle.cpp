// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Adapt guest GLES contexts, drawing commands and resources to the
// renderer boundary.

#include "../../host/graphics/vulkan_program_transfer.hpp"
#include "graphics/frame_work_counters.hpp"
#include "kernel/opengles_hle.hpp"

#include "../mach/support.hpp"
#include "guest_drawable_geometry.hpp"
#include "guest_eagl_window.hpp"
#include "opengles_dispatch_hle.hpp"
#include "opengles_numeric.hpp"
#include "graphics/gles_frame_draw.hpp"

#include "graphics/gles_vertex_format.hpp"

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
        std::uint32_t width, std::uint32_t height, std::uint32_t pixels)
    {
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
    constexpr std::uint64_t texture_render_target_namespace = 1ULL << 63U;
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
            return egl_opengl_es_bit | 0x0004U | 0x0040U; // ES 1, 2 and 3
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

    std::uint32_t generate_texture_mipmaps(
        GlesResourceStore& resources, std::uint32_t name, bool cube,
        std::optional<std::uint32_t> uploaded_level = std::nullopt)
    try {
        auto* texture = resources.texture(name);
        if (!texture)
            return gles_abi::invalid_operation;
        const auto first = uploaded_level.value_or(0U);
        if (uploaded_level && !texture->generate_mipmap)
            return gles_abi::no_error;
        if (!texture->levels.contains(first))
            return gles_abi::invalid_operation;
        const auto& base = texture->levels.at(first);
        if (uploaded_level && (!base.width || !base.height))
            return gles_abi::no_error;
        if (!uploaded_level && (!std::has_single_bit(base.width) ||
                !std::has_single_bit(base.height) ||
                std::ranges::find(gles_abi::compressed_formats, base.internal_format) !=
                    gles_abi::compressed_formats.end() ||
                (cube && base.width != base.height)))
            return gles_abi::invalid_operation;
        const auto faces = cube ? 6U : 1U;
        for (auto face = 0U; face < faces; ++face) {
            const auto it = texture->levels.find(first + face * gles_abi::cube_face_stride);
            if (it == texture->levels.end() || it->second.width != base.width ||
                it->second.height != base.height ||
                it->second.internal_format != base.internal_format ||
                it->second.pixels().size() !=
                    static_cast<std::size_t>(base.width) * base.height)
                return gles_abi::invalid_operation;
        }
        // Average 2x2 footprints, including the last texel when an odd
        // dimension would otherwise leave an unpaired row or column.
        for (auto face = 0U; face < faces; ++face) {
            auto level = first + face * gles_abi::cube_face_stride;
            auto* source = &texture->levels.at(level);
            while (source->width > 1U || source->height > 1U) {
                if (texture->immutable_format &&
                    level % gles_abi::cube_face_stride + 1 >=
                        texture->immutable_levels)
                    break;
                const auto w = std::max(1U, source->width / 2U);
                const auto h = std::max(1U, source->height / 2U);
                const auto error = resources.allocate_texture_2d(
                    name, ++level, base.internal_format, w, h);
                if (error != gles_abi::no_error)
                    return error;
                auto& next = texture->levels.at(level);
                next.pixel_type = base.pixel_type;
                auto& output = next.writable_pixels();
                const auto input = source->pixels();
                for (auto y = 0U; y < h; ++y) {
                    const auto top = y * 2U;
                    const auto bottom = y + 1 == h ? source->height : top + 2U;
                    for (auto x = 0U; x < w; ++x) {
                        const auto left = x * 2U;
                        const auto right = x + 1 == w ? source->width : left + 2U;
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
    const auto surface_gate = [this](UserlandHleCall& call, const Handler& handler) {
        const auto name = call.symbol();
        if ((guest_frontend_active() || !pending_program_targets_.empty()) &&
            (name.ends_with("CreateMachPort") || name.ends_with("Lock") ||
                name.ends_with("LockPlane") || name.ends_with("GetBaseAddress") ||
                name.ends_with("GetBaseAddressOfPlane") || name.ends_with("FlushProcessorCaches"))) {
            // Unreplayed GLI draws can create a target absent from the host
            // table. Only bypass an idle producer with no pending dependency.
            const auto queued = [&] {
                if (!guest_)
                    return false;
                if (!guest_->records.empty() || !guest_->waiting.expired())
                    return true;
                std::array<std::uint32_t, 2> cursor;
                return guest_->mapping.valid() &&
                    (!call.memory().copy_out(guest_->data + 12, std::as_writable_bytes(std::span { cursor })) ||
                        cursor[0] || cursor[1] != guest_->host_read_offset);
            };
            // A mandatory gate will snapshot the cursor itself. Avoid a
            // separate VM handoff before that snapshot.
            if (sync_lease_ || !pending_frame_draws_.empty() ||
                name.ends_with("FlushProcessorCaches") || queued() ||
                (!pending_program_targets_.empty() && boundary_target(call))) {
                enter_graphics_call(call, handler);
                return;
            }
        }
        handler(call);
        // Only offer previously learned GL setters after the transaction.
        if (!guest_ || name != "_IOSurfaceClientWrapClientImage" ||
            call.has_pending_completion() || guest_frontend_active() ||
            !dispatch_hle_->uses_context_first_dispatch())
            return;
        call.resume_register_calls(opengles_image, [this](std::uint32_t handle) {
            const auto id = dispatch_hle_->context_for_handle(handle);
            if (!id)
                return false;
            const auto context = contexts_.find(*id);
            return context != contexts_.end() && can_batch_state(context->second);
        });
    };
    registry.register_call_gate("/IOSurface.framework/IOSurface", surface_gate);
    registry.register_call_gate("/CoreSurface.framework/CoreSurface", surface_gate);
    registry.register_call_gate("/IOMobileFramebuffer.framework/IOMobileFramebuffer",
        [this](UserlandHleCall& call, const Handler& handler) {
            if (call.symbol() == "_IOMobileFramebufferSwapEnd" &&
                (guest_frontend_active() || !pending_program_targets_.empty()))
                enter_graphics_call(call, handler);
            else
                handler(call);
        });
    register_eagl(registry);
    register_egl(registry);
    register_gles(registry);
    register_es1_extra(registry);
    register_queries(registry);
    register_vertex_arrays(
        registry, { "_glGenVertexArraysOES", "_glBindVertexArrayOES",
                      "_glDeleteVertexArraysOES", "_glIsVertexArrayOES" });
    register_framebuffers(registry);
    register_programmable_gles(registry);
    register_program_queries(registry);
    register_ext_sso_debug(registry);
    register_es2_extra(registry);
    register_es3_core(registry);
    register_es3_textures_uniforms(registry);
    register_es3_sync_tf_queries(registry);
    dispatch_hle_ = std::make_unique<OpenGlesDispatchHle>(*this, registry);
}

OpenGlesHle::~OpenGlesHle() { release_renderer_resources(); }

void OpenGlesHle::reset()
{
    if (guest_)
        guest_ = GuestFrontend {};
    guest_skip_logged_ = false;
    retired_guest_programs_.clear();
    pending_frame_draws_.clear();
    sync_lease_.reset();
    release_renderer_resources();
    threads_.clear();
    contexts_.clear();
    next_sync_ = 1;
    gpu_ = { };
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
    pending_program_targets_.clear();
    program_renderer_error_.clear();
    program_flush_failed_ = false;
    program_limits_.reset();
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
    guest_skip_logged_ = false;
    retired_guest_programs_.clear();
    pending_frame_draws_.clear();
    sync_lease_.reset();
    release_renderer_resources();
    // Runtime fork preserves only its calling uthread, rebased to child slot
    // zero. Graphics TLS follows that same identity, including EGL bindings
    // and pending GL errors; other parent uthreads do not exist in the child.
    threads_.clear();
    if (const auto caller = parent.threads_.find(parent_processor);
        caller != parent.threads_.end())
        threads_.emplace(0U, caller->second);
    contexts_ = parent.contexts_;
    // Fork preparation drained the parent. Copy only scalar fence boundaries,
    // never a worker observer or target owned by the parent renderer.
    next_sync_ = parent.next_sync_;
    gpu_ = { };
    gpu_.finished = gpu_.submitted = parent.gpu_.submitted;
    // Preserve immutable clear history across fork, with independent
    // renderer storage for subsequent writes in the child.
    const auto fork_stencil = [](StencilBufferState& stencil) {
        stencil.identity = std::make_shared<ResourceLifetime>();
        stencil.storage = std::make_shared<GlesAttachmentPixels<std::uint8_t>>(
            *stencil.storage);
    };
    const auto fork_depth = [&](DepthBufferState& depth) {
        depth.identity = std::make_shared<ResourceLifetime>();
        depth.storage =
            std::make_shared<GlesAttachmentPixels<float>>(*depth.storage);
        fork_stencil(depth.stencil);
    };
    using Group = ContextState::Sharegroup;
    std::map<const Group*, std::shared_ptr<Group>> groups;
    for (auto& [context_name, context] : contexts_) {
        static_cast<void>(context_name);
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
            fork_stencil(renderbuffer.stencil);
            if (renderbuffer.depth)
                fork_depth(*renderbuffer.depth);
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
            fork_depth(*surface.depth);
    }
    compatibility_display_surface_ = { };
    compatibility_display_process_id_ = 0;
    compatibility_surfaces_.clear();
    compatibility_surface_index_ = 0;
    next_compatibility_surface_ = 0;
    texture_names_ = parent.texture_names_;
    next_texture_name_ = parent.next_texture_name_;
    resources_.inherit_state(parent.resources_, memory);
    programs_ = parent.programs_;
    pending_program_targets_.clear();
    program_renderer_error_.clear();
    program_flush_failed_ = false;
    program_limits_.reset();
    program_renderer_.reset();
    renderer_owner_ = allocate_gles_renderer_owner();
    renderer_lifetime_ =
        std::make_shared<GlesRendererOwner>(renderer_, renderer_owner_);
    default_guest_capabilities_ = parent.default_guest_capabilities_;
    next_context_ = parent.next_context_;
    next_surface_ = parent.next_surface_;
    egl_error_ = parent.egl_error_;
    frame_count_ = parent.frame_count_;
    unsupported_trace_count_ = 0;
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
    return threads_[draw_issuer(call)];
}

OpenGlesHle::ContextState* OpenGlesHle::current_context(UserlandHleCall& call)
{
    // replay_guest_records validates the owner, TLS dispatch handle and
    // context before entering this synchronous command, including on resume.
    // No command in the ring can destroy a context or redirect its handle.
    if (guest_draw_)
        return guest_context();
    const auto prefixed = call.prefix_argument(0U);
    const auto handle = prefixed ? dispatch_hle_->context_for_handle(*prefixed)
                                 : std::optional { thread(call).context };
    if (!handle)
        return nullptr;
    const auto context = contexts_.find(*handle);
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

bool OpenGlesHle::destroy_context(UserlandHleCall& call, std::uint32_t handle)
{
    const auto found = contexts_.find(handle);
    if (found == contexts_.end())
        return false;
    const auto& context = found->second;
    for (const auto image : { context.default_texture_2d, context.default_texture_cube,
             context.default_texture_rectangle, context.default_texture_3d,
             context.default_texture_array })
        if (image)
            resources_.erase_texture(image);
    std::vector<std::uint32_t> retired;
    change_program_binding(found->second.current_program, 0, retired);
    for (auto& [id, pipeline] : found->second.program_pipelines) {
        static_cast<void>(id);
        if (!pipeline)
            continue;
        change_program_binding(pipeline->vertex_program, 0, retired);
        change_program_binding(pipeline->fragment_program, 0, retired);
        change_program_binding(pipeline->active_program, 0, retired);
    }
    contexts_.erase(found);
    erase_host_programs(call, std::move(retired));
    return true;
}

std::uint32_t OpenGlesHle::active_texture(
    ContextState& context, std::uint32_t target)
{
    const auto& unit = context.texture_units[context.active_texture_unit];
    const auto bound = target == gles_abi::texture_cube_map ? unit.bound_texture_cube
        : target == gles_abi::texture_rectangle_apple ? unit.bound_texture_rectangle
        : target == gles_abi::texture_3d ? unit.bound_texture_3d
        : target == gles_abi::texture_2d_array ? unit.bound_texture_array
        : unit.bound_texture_2d;
    if (bound)
        return bound;

    // Keep private images out of the guest name table and binding queries.
    auto& image = target == gles_abi::texture_cube_map ? context.default_texture_cube
        : target == gles_abi::texture_rectangle_apple ? context.default_texture_rectangle
        : target == gles_abi::texture_3d ? context.default_texture_3d
        : target == gles_abi::texture_2d_array ? context.default_texture_array
        : context.default_texture_2d;
    if (image)
        return image;
    image = resources_.generate_texture();
    resources_.ensure_texture(image);
    resources_.texture(image)->target = target;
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
    set_gl_error(draw_issuer(call), error);
}

void OpenGlesHle::set_gl_error(std::size_t processor, std::uint32_t error)
{
    auto& value = threads_[processor].gl_error;
    if (value == gles_abi::no_error)
        value = error;
}

GlesMatrix* OpenGlesHle::current_matrix(ContextState& context)
{
    if (context.matrix_mode == gles_abi::matrix_palette_oes)
        return &context.palette_matrices[context.current_palette_matrix];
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
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    auto* current = current_matrix(*context);
    if (current == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    *current = *current * matrix;
}

void OpenGlesHle::set_array_pointer(
    const StateCall& call, std::uint32_t array_name)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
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
        set_gl_error(call.processor,
            stride < 0 ? gles_abi::invalid_value : gles_abi::invalid_enum);
        return;
    }
    const auto pointer = call.argument(type_index + 2U);
    if (context->bound_vertex_array != 0 && context->bound_array_buffer == 0 &&
        pointer != 0) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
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
    struct ClientBytes {
        std::array<std::byte, 128> local;
        std::vector<std::byte> large;
        std::span<const std::byte> bytes;
        const GlesResourceStore::Buffer* buffer {};
        std::uint32_t width {};
        const std::byte* floats {};
        std::uint32_t step {};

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
    // One bounded read for a small interleaved client mesh. Each client
    // array keeps its own view and the original stride for vertex decoding.
    std::array<std::byte, 512> interleaved;
    unsigned sampled {};
    std::array<bool, gles_abi::texture_unit_count> identity {};
    ClientBytes position, color, normal;
    std::array<ClientBytes, gles_abi::texture_unit_count> textures;

    VertexInputs(AddressSpace& memory, const GlesResourceStore& resources, const ContextState& context,
        const ProgrammableDrawState* program, const LightingDraw* lighting,
        std::uint32_t minimum, std::uint32_t maximum, bool captured)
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
        const auto resolve = [&](ClientBytes& input, const ContextState::ArrayPointer& array) {
            if (!array.enabled)
                return;
            input.width = gles_vertex_width(array.type, array.size);
            if (array.buffer)
                input.buffer = resources.buffer(array.buffer);
        };
        resolve(position, program ? program->position_array : arrays.vertex_array);
        resolve(color, program ? program->color_array : arrays.color_array);
        if (lighting)
            resolve(normal, arrays.normal_array);
        const GlesMatrix unit_matrix;
        for (std::size_t j = 0; j < textures.size(); ++j) {
            const auto& unit = context.texture_units[j];
            if (program ? !program->sampled_textures[j] :
                !(unit.texture_2d_enabled || unit.texture_rectangle_enabled))
                continue;
            sampled |= 1U << j;
            identity[j] = !program && unit.texture_matrix.values() == unit_matrix.values();
            resolve(textures[j], program ? program->texture_arrays[j] : arrays.texture_arrays[j]);
        }
        if (captured)
            return;
        if (program && cache_interleaved(memory, *program, maximum))
            return;
        cache(memory, program ? program->position_array : arrays.vertex_array,
            maximum, position);
        if (!lighting || lighting->color_material)
            cache(memory, program ? program->color_array : arrays.color_array,
                maximum, color);
        if (lighting)
            cache(memory, arrays.normal_array, maximum, normal);
        for (std::size_t unit = 0; unit < textures.size(); ++unit) {
            if (!(sampled & (1U << unit)))
                continue;
            const auto& array = program ? program->texture_arrays[unit]
                                        : arrays.texture_arrays[unit];
            cache(memory, array, maximum, textures[unit]);
        }
        if (program || std::endian::native != std::endian::little)
            return;
        // Bulk client reads already validated the entire interval. Certify
        // VBO intervals once too, leaving sparse/out-of-range draws scalar.
        const auto floats = [&](ClientBytes& input, const auto& array) {
            if (!array.enabled || array.type != gles_abi::float_type)
                return;
            input.step = array.stride ? array.stride : input.width;
            if (!input.bytes.empty())
                input.floats = input.bytes.data();
            else if (input.buffer && !input.buffer->mapped_address &&
                array.pointer + std::uint64_t { maximum } * input.step + input.width <= input.buffer->bytes.size())
                input.floats = input.buffer->bytes.data() + array.pointer + std::size_t { first } * input.step;
        };
        if (arrays.vertex_array.size >= 2 && arrays.vertex_array.size <= 4)
            floats(position, arrays.vertex_array);
        for (std::size_t j = 0; j < textures.size(); ++j)
            if ((sampled & (1U << j)) && arrays.texture_arrays[j].size == 2)
                floats(textures[j], arrays.texture_arrays[j]);
    }

    bool cache_interleaved(AddressSpace& memory,
        const ProgrammableDrawState& program, std::uint32_t last)
    {
        const auto& base = program.position_array;
        if (!base.enabled || !base.stride || base.buffer || first == last)
            return false;
        const auto span = static_cast<std::uint64_t>(last - first) * base.stride;
        const auto address = base.pointer + static_cast<std::uint64_t>(first) * base.stride;
        if (span >= interleaved.size() || address > UINT32_MAX)
            return false;

        // Restrict the union to overlapping ranges beginning with position.
        // An inaccessible padding byte or sparse index retains the original
        // per-attribute and ultimately per-vertex validation path.
        std::uint32_t end = 0;
        const auto include = [&](const ContextState::ArrayPointer& array) {
            if (!array.enabled)
                return true;
            if (array.buffer || array.stride != base.stride || array.pointer < base.pointer ||
                !array.size || array.size > 4)
                return false;
            const auto offset = array.pointer - base.pointer;
            const auto width = gles_vertex_width(array.type, array.size);
            if (!width || offset >= base.stride || width > base.stride - offset)
                return false;
            end = std::max(end, offset + width);
            return true;
        };
        if (!include(base) || !include(program.color_array) ||
            !std::ranges::all_of(program.texture_arrays, include) ||
            span + end > interleaved.size() || address + span + end > (1ULL << 32))
            return false;
        const auto bytes = std::span { interleaved }.first(span + end);
        try {
            if (!memory.copy_out(static_cast<std::uint32_t>(address), bytes))
                return false;
        } catch (const std::bad_alloc&) {
            return false;
        }
        position.bytes = bytes;
        if (program.color_array.enabled)
            color.bytes = bytes.subspan(program.color_array.pointer - base.pointer);
        for (std::size_t i = 0; i < textures.size(); ++i) {
            const auto& array = program.texture_arrays[i];
            if (array.enabled)
                textures[i].bytes = bytes.subspan(array.pointer - base.pointer);
        }
        return true;
    }

    void cache(AddressSpace& memory, const ContextState::ArrayPointer& array,
        std::uint32_t last, ClientBytes& destination) const
    {
        if (!array.enabled || array.buffer || !array.size || array.size > 4)
            return;
        const auto width = destination.width;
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

static bool decode_array_element(UserlandHleCall& call, const auto& array,
    std::uint32_t index, std::span<float> destination, bool normalized,
    std::span<const std::byte> cached, std::uint32_t first_cached,
    const GlesResourceStore::Buffer* buffer, std::uint32_t byte_count, const auto* guest_draw)
{
    if (!byte_count)
        return false;
    if (array.size > destination.size())
        return false;
    const auto stride = array.stride == 0 ? byte_count : array.stride;
    const auto base_offset = static_cast<std::uint64_t>(array.pointer) +
                             static_cast<std::uint64_t>(index) * stride;
    if (array.buffer != 0 && (!buffer || buffer->mapped_address != 0))
        return false;
    if (array.size == 0U)
        return true;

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
    } else if (guest_draw) {
        source = guest_draw->vertex(array, index, byte_count);
        if (source.size() != byte_count)
            return false;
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
    return decode_gles_vertex(
        source, destination.first(array.size), array.type, normalized);
}

bool OpenGlesHle::read_array(UserlandHleCall& call,
    const ContextState::ArrayPointer& array, std::uint32_t index,
    std::span<float> destination, bool normalized,
    std::span<const std::byte> cached, std::uint32_t first_cached) const
{
    return decode_array_element(call, array, index, destination, normalized, cached,
        first_cached, array.buffer ? resources_.buffer(array.buffer) : nullptr,
        gles_vertex_width(array.type, array.size), guest_draw_);
}

std::optional<GlesRasterVertex> OpenGlesHle::read_vertex(UserlandHleCall& call,
    const ContextState& context, std::uint32_t index,
    const VertexInputs& inputs, LightingDraw* lighting, Es1Draw& draw_state) const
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
    if (inputs.position.floats)
        std::memcpy(vertex.position.data(), inputs.position.floats +
            std::size_t { index - inputs.first } * inputs.position.step, inputs.position.width);
    else if (!decode_array_element(call, position_array, index, vertex.position,
            position_array.normalized, inputs.position.bytes, inputs.first,
            inputs.position.buffer, inputs.position.width, guest_draw_)) {
        return std::nullopt;
    }
    if ((!lighting || lighting->color_material) && color_array.enabled &&
        !decode_array_element(call, color_array, index, vertex.color,
            color_array.normalized, inputs.color.bytes, inputs.first,
            inputs.color.buffer, inputs.color.width, guest_draw_)) {
        return std::nullopt;
    }
    if (!lighting && !inputs.sequential_transform && !draw_state.fog &&
        !draw_state.palette && !draw_state.plane_count && !draw_state.points) {
        vertex.position = inputs.mvp.transform(vertex.position);
    } else {
        auto normal = context.current_normal;
        const auto& array = arrays.normal_array;
        if (lighting && array.enabled && !decode_array_element(call, array, index, normal,
                array.normalized, inputs.normal.bytes, inputs.first,
            inputs.normal.buffer, inputs.normal.width, guest_draw_))
            return std::nullopt;
        if (!transform_es1_vertex(call, context, index, vertex, normal,
                lighting, draw_state))
            return std::nullopt;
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
    for (auto mask = inputs.sampled; mask; mask &= mask - 1) {
        const auto unit_index = static_cast<std::size_t>(std::countr_zero(mask));
        const auto& unit = context.texture_units[unit_index];
        const auto& texture_array =
            programmable ? programmable->texture_arrays[unit_index]
                         : arrays.texture_arrays[unit_index];
        Vec4 texture { 0, 0, 0, 1 };
        const auto& input = inputs.textures[unit_index];
        if (input.floats) {
            std::memcpy(texture.data(), input.floats +
                std::size_t { index - inputs.first } * input.step, 2 * sizeof(float));
        } else if (texture_array.enabled) {
            if (!decode_array_element(call, texture_array, index, texture,
                    texture_array.normalized, inputs.textures[unit_index].bytes, inputs.first,
            inputs.textures[unit_index].buffer, inputs.textures[unit_index].width, guest_draw_)) {
                return std::nullopt;
            }
        } else if (!programmable) {
            texture = unit.current_texcoord;
        }
        vertex.texture[unit_index] = { texture[0], texture[1] };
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
        } else if (!inputs.identity[unit_index] || (texture[3] != 1.0F && texture[3] != 0.0F)) {
            const auto transformed_texture = inputs.identity[unit_index] ? texture :
                unit.texture_matrix.transform(texture);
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
    bool writable, std::optional<std::uint32_t> framebuffer_name,
    std::uint32_t color_index)
{
    const auto name = framebuffer_name.value_or(context.bound_framebuffer);
    if (name != 0U) {
        const auto framebuffer =
            context.framebuffers.find(name);
        const auto* level = framebuffer_level(context, name, color_index);
        if (framebuffer == context.framebuffers.end() || level == nullptr)
            return std::nullopt;
        const auto& color = framebuffer->second.color_attachments[color_index];
        const auto texture = color.texture;
        if (level->surface_id) {
            auto local = surface_store_->layer_source(*level->surface_id);
            if (!local || !local->surface ||
                local->provenance.publication_sequence != local->surface->key().surface)
                return std::nullopt;
            auto host_surface = std::move(local->surface);
            return RenderTargetBinding { RenderTargetKind::Framebuffer,
                host_surface->key(),
                level->surface_id, nullptr, texture, std::move(host_surface),
                level->render_target_inverted_vertical, false, nullptr, {}, color.image_level() };
        }
        auto host_surface = resources_.ensure_texture_render_target(texture,
            color.image_level(), renderer_, renderer_lifetime_, renderer_owner_,
            texture_render_target_namespace, writable);
        if (!host_surface)
            return std::nullopt;
        // Texture rows start at the GL lower edge. A drawable's rows are
        // already in panel order, so it uses the display coordinate origin.
        const bool display_oriented = color.renderbuffer && [&] {
            const auto& objects = context.sharegroup->renderbuffers;
            const auto renderbuffer = objects.find(color.renderbuffer);
            return renderbuffer != objects.end() && renderbuffer->second.display_oriented;
        }();
        // A texture attachment stores independent RGBA channels. Even with
        // zero alpha its RGB may be sampled by a later pass.
        const bool premultiplied = color.renderbuffer != 0U;
        return RenderTargetBinding { RenderTargetKind::Framebuffer,
            host_surface->key(), std::nullopt, nullptr, texture,
            std::move(host_surface),
            !display_oriented,
            premultiplied, nullptr, { }, color.image_level() };
    }
    if (auto* pixmap = current_pixmap_surface(call)) {
        const auto host_surface =
            surface_store_->host_surface(*pixmap->backing_identifier);
        if (!host_surface)
            return std::nullopt;
        return RenderTargetBinding { RenderTargetKind::Pixmap,
            render_target_key(thread(call).draw_surface),
            pixmap->backing_identifier, pixmap, 0U, host_surface,
            false, false, nullptr, pixmap->identity };
    }
    const auto draw_surface = thread(call).draw_surface;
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
                   binding.framebuffer_texture, binding.framebuffer_level,
                   frame.pixels)) {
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

namespace {
    // Decode the original guest primitive stream before clipping, point
    // expansion or asynchronous admission changes the renderer's vertex count.
    struct DrawArguments {
        explicit DrawArguments(std::span<const std::uint32_t> words, bool indexed)
            : mode { words[0] }, ranged { false }
            , count { static_cast<std::int32_t>(words[indexed ? 1 : 2]) }, instances { 1 }
        {
        }
        explicit DrawArguments(UserlandHleCall& call, bool indexed, bool texture)
            : mode { texture ? gles_abi::triangles : call.argument(0) }
            , ranged { call.symbol() == "_glDrawRangeElements" }
            , count { texture ? 6 : static_cast<std::int32_t>(
                  call.argument(ranged ? 3U : indexed ? 1U : 2U)) }
            , instances { call.symbol().find("Instanced") != std::string_view::npos
                      ? static_cast<std::int32_t>(call.argument(indexed ? 4U : 3U))
                      : 1 }
        {
        }
        std::uint32_t mode;
        bool ranged;
        std::int32_t count, instances;
    };
}

void OpenGlesHle::record_submitted_draw(
    UserlandHleCall& call, GlesRenderTargetKey key)
{
    gpu_.submit(key);
    auto* context = current_context(call);
    if (!context || context->active_queries.empty())
        return;
    const DrawArguments args { call, !call.symbol().starts_with("_glDrawArrays"),
        is_draw_texture(call.symbol()) };
    record_draw_queries(*context, args.mode, static_cast<std::uint32_t>(args.count),
        static_cast<std::uint32_t>(args.instances));
}

void OpenGlesHle::draw(UserlandHleCall& call, bool indexed,
    const FrameDrawPredecessor* predecessor)
{
    auto* context = current_context(call);
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const auto replay = guest_draw_ ? guest_draw_->arguments : std::span<const std::uint32_t> {};
    const bool draw_tex = replay.empty() && is_draw_texture(call.symbol());
    DrawTexCoords coords;
    if (draw_tex && !read_draw_texture(call, coords))
        return;
    auto [mode, ranged, count, instances] = replay.empty()
        ? DrawArguments { call, indexed, draw_tex } : DrawArguments { replay, indexed };
    if (mode != gles_abi::points && !GlesPrimitiveAssembler::supports(mode)) {
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    const auto first =
        indexed || draw_tex ? 0 : static_cast<std::int32_t>(replay.empty() ? call.argument(1) : replay[1]);
    if (first < 0 || count < 0 || instances < 0 ||
        (ranged && call.argument(2) < call.argument(1))) {
        set_gl_error(call, gles_abi::invalid_value);
        return;
    }
    if (context->feedback().capturing() &&
        (indexed || mode != context->feedback().mode))
        return set_gl_error(call, gles_abi::invalid_operation);
    if (count == 0 || instances == 0)
        return;
    if (static_cast<std::uint32_t>(count) > gles_abi::maximum_draw_vertices) {
        set_gl_error(call, gles_abi::out_of_memory);
        return;
    }
    const auto enabled = [&](std::uint32_t capability) {
        const auto flag = ContextState::draw_flag(capability);
        return flag != 0 ? (context->draw_flags & flag) != 0
                         : context->enabled_capabilities.contains(capability);
    };
    const auto* program =
        draw_tex ? nullptr : programs_.program(context->current_program);
    std::optional<GlesProgramDraw> program_draw;
    const bool native_program = program && program->linked && program->native_execution;
    const bool fixed_candidate = native_program && instances == 1 &&
        (!program->interface_profile.requires_glsl_execution ||
            program->interface_profile.opaque_texture_copy ||
            program->interface_profile.fragment_operation ==
                GlesFragmentOperation::ColorDodgeThenInverseLuminance);
    // Most CA layers continue an already resident pass. Don't classify
    // their matrices, samplers and vertex arrays for a fixed draw first.
    const ContextState::FramebufferState* pass_framebuffer = nullptr;
    // The synchronous GLI gate passes only a validated single-level
    // resident attachment. Native frame predecessors carry a completion.
    const bool replay_pass = guest_draw_ && predecessor && !predecessor->completion;
    const bool continuation = fixed_candidate && context->bound_framebuffer &&
        !pending_program_targets_.empty() && (replay_pass || [&] {
            const auto fb = context->framebuffers.find(context->bound_framebuffer);
            if (fb == context->framebuffers.end())
                return false;
            pass_framebuffer = &fb->second;
            if (!fb->second.draw_buffers[0])
                return false;
            const auto& color = fb->second.color_attachments[0];
            const auto* texture = std::as_const(resources_).texture(color.texture);
            if (!texture || texture->levels.size() != 1)
                return false;
            const auto& [level, image] = *texture->levels.begin();
            if (level != color.image_level() || !image.host_surface)
                return false;
            const auto it = pending_program_targets_.find(image.host_surface->key());
            return it != pending_program_targets_.end() &&
                it->second.binding.framebuffer_texture == color.texture &&
                it->second.binding.framebuffer_level == level;
        }());
    // A new private pass can also require the program FIFO. Decide that
    // before inspecting matrices and vertex arrays for a fixed draw.
    const bool classify = fixed_candidate && !continuation &&
        !prefer_program_draw(call, *context, *program);
    const bool opaque_copy = classify && can_copy_opaque_texture(*context, *program);
    const bool composite = classify && can_composite_texture(*context, *program);
    const bool simple_raster = classify && !opaque_copy && !composite &&
        can_rasterize_simple_program(*context, *program);
    const bool execute_glsl = native_program && !opaque_copy && !composite && !simple_raster;
    if (execute_glsl &&
        (!program_renderer_ ||
            !program_renderer_->contains(context->current_program))) {
        restore_program_for_draw(call, indexed);
        return;
    }
    if (execute_glsl) {
        program_draw.emplace();
        program_renderer_->reuse_mesh(*program_draw);
        program_draw->program = context->current_program;
        program_draw->instance_count = static_cast<std::uint32_t>(instances);
        program_draw->vertex_count = static_cast<std::uint32_t>(count);
        constexpr auto units = gles_abi::programmable_texture_unit_count;
        const auto& sampled = program->sampled_units();
        std::size_t texture_count = 0;
        // A sampler2D cannot observe an unrelated cube/3D/array binding
        // on its unit. Avoid capturing those images and their writer fences.
        for (std::size_t unit = 0; unit < units; ++unit) {
            if (!sampled[unit])
                continue;
            const auto& bindings = context->texture_units[unit];
            program_draw->textures[unit] = program->rectangle_units[unit]
                ? (bindings.bound_texture_rectangle ? bindings.bound_texture_rectangle
                                                    : context->default_texture_rectangle)
                : context->texture_2d(bindings);
            if (program_draw->textures[unit])
                texture_count = std::max(texture_count, unit + 1);
            if (program->extra_texture_banks[unit]) {
                program_draw->textures[units + unit] =
                    context->texture_cube(bindings);
                program_draw->textures[2 * units + unit] =
                    bindings.bound_texture_3d ? bindings.bound_texture_3d
                                              : context->default_texture_3d;
                program_draw->textures[3 * units + unit] =
                    bindings.bound_texture_array ? bindings.bound_texture_array
                                                 : context->default_texture_array;
                for (auto bank = 3U; bank; --bank) {
                    const auto slot = bank * units + unit;
                    if (program_draw->textures[slot]) {
                        texture_count = std::max(texture_count, slot + 1);
                        break;
                    }
                }
            }
            if (const auto sampler = context->bound_samplers[unit])
                if (const auto* bound = resources_.sampler(sampler))
                    program_draw->samplers[unit] = *bound;
        }
        program_draw->frozen_texture_count = static_cast<std::uint8_t>(texture_count);
        if (!program->uniform_blocks.empty())
            program_draw->uniform_buffers.reserve(program->uniform_blocks.size());
        for (const auto& block : program->uniform_blocks) {
            if (block.binding >= context->uniform_buffers.size() ||
                block.data_size > gles_abi::uniform_block_bytes)
                return set_gl_error(call, gles_abi::invalid_operation);
            const auto& range = context->uniform_buffers[block.binding];
            const auto* buffer = resources_.buffer(range.buffer);
            if (!buffer || buffer->mapped_address ||
                range.offset > buffer->bytes.size() ||
                (range.size && range.size < block.data_size) ||
                std::max(range.size, block.data_size) >
                    buffer->bytes.size() - range.offset)
                return set_gl_error(call, gles_abi::invalid_operation);
            const auto bytes = std::span { buffer->bytes }.subspan(
                range.offset, block.data_size);
            program_draw->uniform_buffers.push_back(
                { block.name, block.binding, { bytes.begin(), bytes.end() } });
        }
        program_draw->state = program;
        program_draw->depth_test =
            enabled(gl_depth_test);
        program_draw->depth_write = context->depth_mask;
        program_draw->depth_function = context->depth_function;
        program_draw->depth_clear = context->depth_clear;
        program_draw->depth_generation = context->depth_generation;
    }
    const auto programmable =
        program_draw || draw_tex ? std::nullopt : programmable_draw_state(*context);
    if (!draw_tex && context->current_program != 0U && !programmable &&
        !program_draw) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    // A native framebuffer fetch reads the destination on the worker. The
    // admitted predecessor orders that read just like blending. Explicit
    // texture aliases still go through the normal preparation boundary.
    std::vector<GlesRasterVertex> transient;
    const bool small = !program_draw &&
        static_cast<std::size_t>(count) <= scratch_limit;
    auto& vertices = small ? vertex_scratch_.front() : transient;
    if (small && !vertices.capacity())
        vertices.swap(vertex_scratch_.back());
    vertices.clear();
    if (small && vertices.capacity() >= static_cast<std::size_t>(count))
        ++frame_work.vertex_reuses;
    const auto index_type = !indexed ? 0U : replay.empty() ? call.argument(ranged ? 4U : 2U) : replay[2];
    if (indexed && index_type != gles_abi::unsigned_byte &&
        index_type != gles_abi::unsigned_short &&
        index_type != gles_abi::unsigned_int) {
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    const auto index_size = index_type == gles_abi::unsigned_int     ? 4U
                            : index_type == gles_abi::unsigned_short ? 2U
                                                                     : 1U;
    const auto element_buffer_name =
        context->vertex_arrays().bound_element_array_buffer;
    // The context-first ABI puts the element pointer itself on the stack.
    // Include that load in the same short transaction as client indices
    // and vertices, including GL_UNSIGNED_INT meshes.
    std::optional<AddressSpace::ExclusiveAccess> mesh_access;
    if (indexed && !guest_draw_ && !element_buffer_name && program_draw &&
        count <= 512 && instances == 1 && !call.memory().owns_exclusive_access() &&
        (call.prefix_argument(0) || ranged ||
            std::ranges::any_of(context->vertex_arrays().generic_arrays, [](const auto& entry) {
                return entry.second.enabled && !entry.second.buffer;
            })))
        mesh_access.emplace(call.memory());
    const auto index_pointer = !indexed ? 0U : replay.empty() ? call.argument(ranged ? 5U : 3U) : replay[3];
    const auto record_elements = [&] {
        if (!indexed)
            return;
        ++frame_work.elements;
        if (!element_buffer_name)
            ++frame_work.client_indices;
        if (frame_work_active.load(std::memory_order_relaxed) &&
            std::ranges::any_of(context->vertex_arrays().generic_arrays,
                [](const auto& item) { return item.second.enabled && !item.second.buffer; }))
            ++frame_work.client_attributes;
    };
    const auto* element_buffer = indexed && element_buffer_name != 0
                                     ? resources_.buffer(element_buffer_name)
                                     : nullptr;
    if (element_buffer && element_buffer->mapped_address != 0) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    std::optional<Es1Draw> es1;
    if (!program_draw)
        es1.emplace(*context, mode, !draw_tex && !programmable);
    std::optional<LightingDraw> lighting;
    if (!draw_tex && !programmable && !program_draw &&
        context->enabled_capabilities.contains(gles_abi::lighting)) {
        lighting.emplace(*context, mode);
        if (lighting->two_side)
            lighting->back_colors.reserve(static_cast<std::size_t>(count));
    }
    const auto vertex_count = static_cast<std::uint32_t>(count);
    // The fixed path counts reusable vertex capacity above. GLSL packets
    // recycle their attribute descriptors and element vectors separately.
    if (program_draw && !program->attributes.empty() &&
        program_draw->attributes.capacity() >= program->attributes.size() &&
        (!indexed || (index_size == 4 ? program_draw->indices_u32.capacity()
                                      : program_draw->indices.capacity()) >= vertex_count))
        ++frame_work.vertex_reuses;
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
        } else if (indexed && guest_draw_) {
            indices = guest_draw_->indices;
            if (indices.size() != size)
                return set_gl_error(call, gles_abi::invalid_operation);
        } else if (indexed) {
            if (program_draw && index_size != 1 && std::endian::native == std::endian::little) {
                // Read client indices directly into their final FIFO storage.
                const auto read = [&](auto& elements) {
                    elements.resize(vertex_count);
                    return call.memory().copy_out(index_pointer,
                        std::as_writable_bytes(std::span { elements }));
                };
                if (!(index_size == 2 ? read(program_draw->indices) : read(program_draw->indices_u32)))
                    return set_gl_error(call, gles_abi::invalid_operation);
            } else {
                if (!client_indices.load(call.memory(), index_pointer, size))
                    return set_gl_error(call, gles_abi::invalid_operation);
                indices = client_indices.bytes;
            }
            if (guest_ && guest_->owner_processor == call.cpu().processor_id() &&
                (!dispatch_hle_->uses_context_first_dispatch() ||
                    call.prefix_argument(0) == guest_->owner_context)) {
                const auto index_page = index_pointer >> 12;
                auto& pages = guest_->index_pages;
                if (std::ranges::find(pages, index_page) == pages.end()) {
                    std::rotate(pages.rbegin(), pages.rbegin() + 1, pages.rend());
                    pages.front() = index_page;
                }
            }
        }
        if (es1 && es1->points)
            es1->sizes.reserve(vertex_count);
        if (!program_draw)
            vertices.reserve(vertex_count);
        else if (indexed && index_size == 4)
            program_draw->indices_u32.reserve(vertex_count);
        else if (indexed)
            program_draw->indices.reserve(vertex_count);
    } catch (const std::bad_alloc&) {
        return set_gl_error(call, gles_abi::out_of_memory);
    }
    const auto index_at = [&](std::uint32_t item) {
        if (!indexed)
            return static_cast<std::uint32_t>(first) + item;
        const auto offset = item * index_size;
        if constexpr (std::endian::native == std::endian::little) {
            std::uint32_t value = 0;
            std::memcpy(&value, indices.data() + offset, index_size);
            return value;
        }
        auto value = std::to_integer<std::uint32_t>(indices[offset]);
        for (auto byte = 1U; byte < index_size; ++byte)
            value |= std::to_integer<std::uint32_t>(indices[offset + byte])
                     << (8U * byte);
        return value;
    };
    if (program_draw && !indices.empty()) {
        if (std::endian::native == std::endian::little && index_size == 2) {
            program_draw->indices.resize(vertex_count);
            std::memcpy(program_draw->indices.data(), indices.data(), indices.size());
        } else if (std::endian::native == std::endian::little && index_size == 4) {
            program_draw->indices_u32.resize(vertex_count);
            std::memcpy(program_draw->indices_u32.data(), indices.data(), indices.size());
        } else if (index_size == 1) {
            program_draw->indices.resize(vertex_count);
            std::transform(indices.begin(), indices.end(), program_draw->indices.begin(),
                [](std::byte value) { return std::to_integer<std::uint16_t>(value); });
        } else if (index_size == 4) {
            for (std::uint32_t item = 0; item < vertex_count; ++item)
                program_draw->indices_u32.push_back(index_at(item));
        } else {
            for (std::uint32_t item = 0; item < vertex_count; ++item)
                program_draw->indices.push_back(
                    static_cast<std::uint16_t>(index_at(item)));
        }
    } else if (!program_draw && !draw_tex) {
        auto minimum = index_at(0);
        auto maximum = minimum;
        if (indexed && guest_draw_ && guest_draw_->indexed_vertices && !guest_draw_->indices.empty()) {
            minimum = guest_draw_->first;
            maximum = minimum + guest_draw_->indexed_vertices - 1;
        } else if (indexed) {
            for (std::uint32_t item = 1; item < vertex_count; ++item) {
                const auto index = index_at(item);
                minimum = std::min(minimum, index);
                maximum = std::max(maximum, index);
            }
        } else {
            maximum += vertex_count - 1;
        }
        const VertexInputs inputs { call.memory(), resources_, *context,
            programmable ? &*programmable : nullptr, lighting ? &*lighting : nullptr,
            minimum, maximum, guest_draw_ != nullptr };

        // Store one-based offsets into the reserved output, decoding sparse
        // ranges lazily so unused indices never require a valid vertex.
        auto& decoded = decoded_scratch_;
        const auto range = static_cast<std::uint64_t>(maximum) - minimum + 1;
        // Two-sided lighting appends a back color for each output vertex,
        // including repeated indices. Do not skip those shade calls.
        const bool reuse = !es1->points && !(lighting && lighting->two_side) &&
            indexed && range < vertex_count && range <= 4096;
        if (reuse)
            decoded.assign(range, 0U);
        for (std::uint32_t item = 0; item < vertex_count; ++item) {
            const auto index = index_at(item);
            if (reuse && decoded[index - minimum]) {
                vertices.push_back(vertices[decoded[index - minimum] - 1]);
                continue;
            }
            const auto vertex = read_vertex(call, *context, index, inputs,
                lighting ? &*lighting : nullptr, *es1);
            if (!vertex)
                return set_gl_error(call, gles_abi::invalid_operation);
            vertices.push_back(*vertex);
            if (reuse)
                decoded[index - minimum] = item + 1;
        }
    }
    try {
        if (lighting && lighting->two_side)
            lighting->select_faces(vertices, mode, es1->plane_count != 0);
        if (es1 && es1->plane_count && !es1->points)
            es1->clip(vertices, mode, context->projection_matrix);
    } catch (const std::bad_alloc&) {
        return set_gl_error(call, gles_abi::out_of_memory);
    }
    if (program_draw && !prepare_program_attributes(
            call, *context, static_cast<std::uint32_t>(first), *program_draw)) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    mesh_access.reset();
    const auto submitted = program_draw || draw_tex ? vertex_count : vertices.size();
    if (submitted < GlesPrimitiveAssembler::minimum_vertex_count(mode))
        return;
    if (enabled(gles_abi::rasterizer_discard)) {
        record_draw_queries(*context, mode, vertex_count,
            static_cast<std::uint32_t>(instances));
        return;
    }
    // No callback can change the binding between classification and here.
    // A suspended draw returns and resolves the attachment again on retry.
    const auto& framebuffer = pass_framebuffer ? *pass_framebuffer
        : context->framebuffer_state(context->bound_framebuffer);
    std::uint32_t primary = 0;
    if (program_draw && context->bound_framebuffer && !replay_pass) {
        // The deferred target follows the first live output, including FBOs
        // with no image at COLOR_ATTACHMENT0.
        for (auto i = 0U; i < framebuffer.draw_buffers.size(); ++i) {
            if (framebuffer.draw_buffers[i] &&
                framebuffer.color_attachments[i].texture) {
                primary = i;
                break;
            }
        }
        program_draw->primary_slot = primary;
    }
    const auto output_count = replay_pass ? 1U : framebuffer.draw_buffers.size();
    const auto resolved = predecessor ? std::nullopt :
        resolve_render_target(call, *context, true, context->bound_framebuffer, primary);
    const auto* binding = predecessor ? &predecessor->binding : resolved ? &*resolved : nullptr;
    if (!binding) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const auto retry_draw = [this, indexed](UserlandHleCall& resumed) { draw(resumed, indexed); };
    const auto rectangle_unit = [&](std::size_t i) {
        return program_draw ? program->rectangle_units[i]
            : programmable ? programmable->rectangle_textures[i]
                           : !draw_tex && context->texture_units[i].texture_rectangle_enabled;
    };
    const auto texture_name = [&](std::size_t i) {
        const auto& unit = context->texture_units[i];
        return rectangle_unit(i)
            ? (unit.bound_texture_rectangle ? unit.bound_texture_rectangle
                                            : context->default_texture_rectangle)
            : context->texture_2d(unit);
    };
    const auto enabled_unit = [&](std::size_t i) {
        return program_draw ? program_draw->textures[i] != 0U
            : programmable ? programmable->sampled_textures[i]
                           : rectangle_unit(i) || context->texture_units[i].texture_2d_enabled;
    };
    if (!pending_program_targets_.empty()) {
        ProgramFlushRetry batch {};
        auto reason = PublishSource::Other;
        if (program_draw) {
            if (const auto flush = program_draw_flush(*binding, *program_draw, &reason)) {
                batch.collect(pending_program_targets_, *flush, [&] {
                    program_draw->resident_sample_targets.fill({});
                    return program_draw_flush(*binding, *program_draw);
                });
            }
            // Secondary outputs are published immediately. Include their
            // previous resident contents in the same dependency as the inputs.
            for (auto i = primary + 1U; i < output_count; ++i) {
                const auto& color = framebuffer.color_attachments[i];
                if (!framebuffer.draw_buffers[i] || !color.texture)
                    continue;
                const auto* image = framebuffer_level(*context, context->bound_framebuffer, i);
                if (!image || !image->host_surface)
                    continue;
                const auto key = image->host_surface->key();
                if (pending_program_targets_.contains(key) &&
                    std::ranges::find(batch.keys, key) == batch.keys.end()) {
                    if (batch.keys.empty())
                        reason = PublishSource::Mrt;
                    batch.keys.push_back(key);
                }
            }
        } else {
            for (const auto& [key, resident] : pending_program_targets_) {
                if (key == binding->key) {
                    reason = PublishSource::NonProgramDestination;
                    batch.keys.push_back(key);
                    continue;
                }
                for (std::size_t i = 0; i < gles_abi::texture_unit_count; ++i) {
                    if (!enabled_unit(i) || (programmable && programmable->framebuffer_fetch &&
                            i == programmable->fragment_operation_texture_unit))
                        continue;
                    if (samples_target(resident.binding, texture_name(i))) {
                        if (batch.keys.empty())
                            reason = PublishSource::NonProgramSource;
                        batch.keys.push_back(key);
                        break;
                    }
                }
            }
        }
        if (!batch.keys.empty()) {
            const auto first_key = batch.keys.front();
            batch.resume = retry_draw;
            return await_program_flush(call, std::move(batch), first_key, reason);
        }
    }
    // Display inputs carry owned pixels or a native content lease. Both
    // rendering paths read native input on the worker before drawing.
    const auto capture_display = !binding->host_surface &&
                                 !binding->display_surface && display_;
    std::optional<DisplayFrame> target;
    if (program_draw && replay_pass && binding->host_surface && !renderer_->accelerated()) {
        // replay_target validated a live, single-output resident pass.
        // Software targets need only dimensions here. Preserve native
        // surface handoff for camera scanout and accelerated renderers.
        const auto size = binding->host_surface->descriptor();
        target.emplace(size.width, size.height, 0, std::vector<std::uint32_t> {});
    } else {
        target = capture_display ? std::optional { display_->capture_frame() }
                                 : render_target(call, *binding);
    }
    if (!target) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    // A primary texture attachment has no multisample renderbuffer.
    // Avoid resolving the same FBO for viewport, scissor and line width.
    const auto& color0 = framebuffer.color_attachments[0];
    const bool multisample = (!color0.texture || color0.renderbuffer) &&
        context->framebuffer_samples(context->bound_framebuffer);
    const auto viewport = multisample ? context->raster_box(context->viewport) : context->viewport;
    const auto viewport_width =
        viewport[2] > 0
            ? static_cast<std::uint32_t>(viewport[2])
            : target->width;
    const auto viewport_height =
        viewport[3] > 0
            ? static_cast<std::uint32_t>(viewport[3])
            : target->height;
    GlesRasterState state;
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
    state.scissor_box = multisample ? context->raster_box(context->scissor_box) : context->scissor_box;
    state.color_mask = context->color_mask;
    if (!framebuffer.draw_buffers[primary])
        state.color_mask.fill(false);
    state.blend_alpha = context->blend_alpha;
    if (context->enabled_capabilities.contains(gles_abi::polygon_offset_fill)) {
        state.polygon_factor = context->polygon_factor;
        state.polygon_units = context->polygon_units;
    }
    state.blend_color = context->blend_color;
    state.stencil_test = enabled(0x0b90U);
    state.stencil_writemask_front = context->stencil_mask;
    state.stencil_writemask_back = context->stencil_writemask_back;
    state.stencil_func_front = context->stencil_func_front;
    state.stencil_func_back = context->stencil_func_back;
    state.stencil_ref_front = context->stencil_ref_front;
    state.stencil_ref_back = context->stencil_ref_back;
    state.stencil_value_mask_front = context->stencil_value_mask_front;
    state.stencil_value_mask_back = context->stencil_value_mask_back;
    state.stencil_fail_front = context->stencil_fail_front;
    state.stencil_zfail_front = context->stencil_zfail_front;
    state.stencil_zpass_front = context->stencil_zpass_front;
    state.stencil_fail_back = context->stencil_fail_back;
    state.stencil_zfail_back = context->stencil_zfail_back;
    state.stencil_zpass_back = context->stencil_zpass_back;
    if (const auto* stencil = !context->bound_framebuffer || framebuffer.stencil_renderbuffer
            ? current_stencil_buffer(call, *context) : nullptr) {
        state.stencil_identity = stencil->identity;
        state.stencil_storage = stencil->storage;
        state.stencil_clears = stencil->clears;
        state.stencil_generation = stencil->generation;
        state.stencil_clear = stencil->clear;
        state.stencil_clear_mask = stencil->mask;
        state.stencil_clear_scissor = stencil->scissor;
    }
    if (program_draw) {
        static_cast<GlesFragmentState&>(*program_draw) = state;
        program_draw->stencil_attachment = bool(state.stencil_identity);
    }
    state.blend_source = context->blend_source;
    state.blend_destination = context->blend_destination;
    state.blend_equation_rgb = context->blend_equation_rgb;
    state.blend_equation_alpha = context->blend_equation_alpha;
    state.cull_mode = context->cull_mode;
    state.front_face = context->front_face;
    state.line_width = context->line_width * (multisample ? 2.0F : 1.0F);
    state.depth.range_near = context->depth_range_near;
    state.depth.range_far = context->depth_range_far;
    state.render_target_inverted_vertical = binding->inverted_vertical;
    state.render_target_premultiplied = binding->premultiplied;
    if (const auto* depth = !context->bound_framebuffer || framebuffer.depth_renderbuffer
            ? current_depth_buffer(call, *context) : nullptr) {
        state.depth.attachment = depth->identity;
        state.depth.storage = depth->storage;
        state.depth.clears = depth->clears;
        state.depth.test = enabled(gl_depth_test);
        state.depth.write = context->depth_mask;
        state.depth.function = context->depth_function;
    }
    if (draw_tex) {
        draw_texture_quad(*context, coords, *target, state, vertices);
        if (vertices.empty())
            return;
    } else if (!program_draw && mode == gles_abi::points) {
        try {
            es1->expand_points(*context, vertices, state);
        } catch (const std::bad_alloc&) {
            return set_gl_error(call, gles_abi::out_of_memory);
        }
        if (vertices.empty())
            return;
        mode = gles_abi::triangles;
    }
    if (programmable) {
        state.filter = programmable->filter;
        state.fragment_operation = programmable->fragment_operation;
        state.fragment_operation_texture_unit =
            programmable->fragment_operation_texture_unit;
    }
    auto* pixmap_surface = binding->pixmap_surface;
    std::array<std::uint32_t, gles_abi::texture_unit_count> refreshed { };
    const auto raster_units = program_draw
        ? std::min(state.texture_units.size(), program_draw->texture_bindings().size())
        : state.texture_units.size();
    for (std::size_t unit_index = 0; unit_index < raster_units; ++unit_index) {
        // The program already resolved sampler targets. Inactive units and
        // resident inputs need neither an ES1 environment nor a writer lookup.
        if (program_draw && (!program_draw->textures[unit_index] ||
                program_draw->resident_sample_targets[unit_index] != TargetKey{}))
            continue;
        const auto& unit = context->texture_units[unit_index];
        const auto rectangle_enabled = rectangle_unit(unit_index);
        auto& raster_unit = state.texture_units[unit_index];
        raster_unit.enabled = enabled_unit(unit_index);
        if (opaque_copy)
            raster_unit.base_format = gles_abi::rgb;
        raster_unit.rectangle = rectangle_enabled;
        raster_unit.projected =
            programmable && programmable->projected_textures[unit_index];
        raster_unit.environment =
            programmable ? programmable->texture_environments[unit_index]
                         : unit.texture_environment;
        raster_unit.texture = program_draw ? program_draw->textures[unit_index] : texture_name(unit_index);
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
        // Matching program bindings always require refresh below. Do it
        // once after the writer check, without first scanning every shared
        // page for a pixmap cache hit that the program cannot use.
        bool refresh = !pixmap_surface ||
            (program_draw && program_draw->textures[unit_index] == raster_unit.texture) ||
            !pixmap_surface->refreshed_textures.contains(raster_unit.texture);
        if (const auto* texture = std::as_const(resources_).texture(raster_unit.texture)) {
            const auto level = texture->levels.find(0U);
            std::shared_ptr<HostSurface> source;
            if (level != texture->levels.end()) {
                const auto& image = level->second;
                if (context->client_api == 1U)
                    raster_unit.base_format = image.base_format();
                if (!image.surface_id) {
                    source = image.host_surface;
                } else if (refresh) {
                    // Validate the writer before the generation. Only owned
                    // BGRA images can also reuse a CPU generation. Client
                    // pages and video still require the full refresh below.
                    const auto& cached = image.host_surface;
                    if (program_draw && cached && cached->work_succeeded()) {
                        const auto versions = cached->generations();
                        const auto current = versions.gpu_newer() ? versions.gpu : versions.cpu;
                        if (image.host_generation == current) {
                            const auto local = surface_store_->layer_source(*image.surface_id);
                            if (local && local->surface == cached && local->width == image.width &&
                                local->height == image.height && (versions.gpu_newer() ||
                                    (!local->provenance.client_memory && !surface_is_yuv422(local->pixel_format) &&
                                        image.internal_format == gles_abi::bgra_apple))) {
                                refreshed[unit_index] = raster_unit.texture;
                                continue;
                            }
                        }
                    }
                    source = surface_store_->host_surface(*image.surface_id);
                } else {
                    // A different producer can change this source independently
                    // of the destination's reload boundary.
                    auto shared = surface_store_->texture_source(*image.surface_id);
                    source = std::move(shared.surface);
                    // NV12 planes can change in guest memory without a host target.
                    refresh = !source || shared.client_written ||
                        surface_is_yuv422(source->descriptor().pixel_format) ||
                        source != image.host_surface ||
                        image.host_generation != source->pixel_generation();
                }
            }
            refresh = refresh && level != texture->levels.end() && level->second.surface_id;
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
                    }, writer->ticket());
                return;
            }
            if (writer && !writer->succeeded()) {
                set_gl_error(call, gles_abi::invalid_operation);
                return;
            }
        }
        // The second pass only needs bindings we did not inspect here.
        refreshed[unit_index] = raster_unit.texture;
        if (refresh) {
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
    if (program_draw) {
        // The executable was checked before preparing the draw. Every
        // suspending path above returns and revalidates it on retry.
        if (!program_renderer_->initialized()) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        // Refresh remaining program bindings, including units for which
        // the raster path selected a different texture target.
        const auto bindings = program_draw->texture_bindings();
        for (std::size_t unit = 0; unit < bindings.size(); ++unit) {
            const auto texture = bindings[unit];
            if (unit < program_draw->resident_sample_targets.size() &&
                program_draw->resident_sample_targets[unit] != TargetKey{})
                continue;
            if (!texture || (unit < refreshed.size() && refreshed[unit] == texture))
                continue;
            const auto error = resources_.refresh_surface_texture(
                call.memory(), texture, *surface_store_);
            if (error != gles_abi::no_error)
                return set_gl_error(call, error);
        }
        for (auto i = primary + 1U; i < output_count; ++i) {
            if (!framebuffer.draw_buffers[i] ||
                !framebuffer.color_attachments[i].texture)
                continue;
            const auto output = resolve_render_target(
                call, *context, true, context->bound_framebuffer, i);
            if (!output || !output->host_surface || output->key == binding->key)
                return set_gl_error(call, gles_abi::invalid_operation);
            if (pending_program_targets_.contains(output->key))
                return await_program_flush(call, retry_draw, output->key, PublishSource::Mrt);
            auto lifetime = retain_native_target(*output);
            if (!lifetime)
                return set_gl_error(call, gles_abi::invalid_operation);
            program_draw->color_outputs.push_back(
                { i, output->inverted_vertical, output->host_surface,
                    std::move(lifetime), std::make_shared<DisplayFrame>() });
        }
        record_elements();
        execute_program_draw(call, *binding, std::move(*target), std::move(*program_draw),
            mode, state, indexed);
        return;
    }
    record_elements();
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
        record_submitted_draw(call, target_key);
        const auto damage = raster_damage(state, target->width, target->height);
        if (damage.width && damage.height)
            static_cast<void>(binding->host_surface->mark_gpu_write(damage));
        if (binding->framebuffer_texture != 0U) {
            resources_.update_texture_render_target_generation(
                binding->framebuffer_texture, binding->framebuffer_level);
        }
        return;
    }
    if (rendered && !surface_target) {
        rendered = renderer_->synchronize(*target, target_key);
    }
    if (!rendered ||
        !commit_render_target(call, *binding, std::move(*target))) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    record_submitted_draw(call, target_key);
}

void OpenGlesHle::bind_guest_frontend(
    UserlandHleCall& call, std::uint32_t context, std::span<const std::uint8_t> code)
{
    // Public EAGL may export GLI factories without using context-first dispatch.
    if (guest_ && !guest_->attempted && context != 0) {
        // Eligibility can change across contexts. Only install consumes the attempt.
        std::string_view reason;
        const auto api = contexts_.at(context).client_api;
        // ES3 requires the ARM producer. On hosts without its image, leave
        // the installation attempt available for a later ES1/ES2 context.
        if (api != 1U && api != 2U && !(api == 3U && !code.empty()))
            reason = "client_api";
        else if (detect_eagl_context_abi(call) != EaglContextAbi::HostManagedPublicAbi)
            reason = "eagl_abi";
        else if ((call.symbol_address("_gliCreateContext") ||
                     call.symbol_address("_gliCreateContextWithShared")) &&
                 !call.symbol_address("_glDrawArrays") && !call.symbol_address("_glDrawElements"))
            reason = "await_public_entries";
        else {
            guest_->extended = jit_draws_;
            reason = guest_->install(call, code);
        }
        if (!reason.empty() && !guest_skip_logged_) {
            guest_skip_logged_ = true;
            call.output().write("[native-a32] GLES guest skipped pid=" +
                std::to_string(call.process_id()) + " reason=" + std::string(reason) + "\n");
        }
    }
    sync_guest_frontend(call.memory());
}

EaglContextAbi OpenGlesHle::eagl_context_abi(UserlandHleCall& call)
{
    if (!eagl_context_abi_)
        eagl_context_abi_ = detect_eagl_context_abi(call);
    return *eagl_context_abi_;
}

void OpenGlesHle::register_eagl(UserlandHleRegistry& registry)
{
    registry.register_function(opengles_image, "_EAGLGetVersion",
        [](UserlandHleCall& call) {
            if (call.argument(0))
                static_cast<void>(call.write32(call.argument(0), 1U));
            if (call.argument(1))
                static_cast<void>(call.write32(call.argument(1), 0U));
        });
    registry.register_function(opengles_image,
        "_EAGLMemoryNotificationRecycling",
        [](UserlandHleCall& call) { call.set_return(0U); });
    for (const auto* selector : { "isMultiThreaded", "setMultiThreaded:" }) {
        registry.register_objc_instance_method(std::string { opengles_image },
            "EAGLContext", selector, std::string { "-[EAGLContext " } + selector + "]",
            [this](UserlandHleCall& call) {
                if (eagl_context_abi(call) == EaglContextAbi::FirmwareMacroDispatch)
                    call.resume_original_persistently();
                else
                    call.set_return(0U);
            });
    }
    // Drawable queries call the firmware's Objective-C runtime.
    for (const auto symbol : { "_sel_registerName", "_objc_msgSend" })
        registry.register_guest_function("/libobjc.A.dylib", symbol);
    registry.register_guest_function(
        "/libobjc.A.dylib", "_class_createInstance");
    registry.register_guest_function("/libobjc.A.dylib", "_objc_getClass");
    registry.register_guest_data_symbol(
        opengles_image, "_kEAGLContextPropertySharegroup");
    registry.register_guest_function(
        "/CoreFoundation.framework/CoreFoundation", "_CFDictionaryGetValue");
    // Resolve the native capability without patching its Objective-C entry.
    registry.register_guest_function(opengles_image,
        "-[EAGLContext GetMacroContextPrivate]");
    registry.register_guest_function(
        opengles_image, "_EAGLGetCurrentMacroContextPrivate");
    registry.register_objc_instance_method(std::string { opengles_image },
        "EAGLContext",
        "initWithAPI:properties:", "-[EAGLContext initWithAPI:properties:]",
        [this](UserlandHleCall& call) {
            const auto object = call.argument(0);
            const auto api = call.argument(2);
            if (object == 0U || (api != 1U && api != 2U && api != 3U)) {
                call.set_return(0U);
                return;
            }
            const auto process_id = call.process_id();
            if (eagl_context_abi(call) == EaglContextAbi::HostManagedPublicAbi) {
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
            if (eagl_context_abi(call) == EaglContextAbi::FirmwareMacroDispatch) {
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
                bind_guest_frontend(call, current.context);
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
                bind_guest_frontend(completed, completed_thread.context);
            });
        });
    registry.register_objc_class_method(std::string { opengles_image },
        "EAGLContext", "currentContext", "+[EAGLContext currentContext]",
        [this](UserlandHleCall& call) {
            if (eagl_context_abi(call) == EaglContextAbi::FirmwareMacroDispatch) {
                call.resume_original_persistently();
                return;
            }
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
                if (eagl_context_abi(call) == EaglContextAbi::FirmwareMacroDispatch) {
                    call.resume_original_persistently();
                    return;
                }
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
                                        for (auto& [framebuffer_name,
                                                 framebuffer] :
                                            target_context.framebuffers) {
                                            static_cast<void>(framebuffer_name);
                                            for (auto& color :
                                                framebuffer.color_attachments)
                                                if (color.renderbuffer ==
                                                    renderbuffer_name)
                                                    color.texture = 0U;
                                        }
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
    // Timed presentation currently submits immediately, like the untimed API.
    const auto present = [this](UserlandHleCall& call) {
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
        auto framebuffer = context->framebuffers.end();
        for (auto candidate = context->framebuffers.begin();
            candidate != context->framebuffers.end(); ++candidate) {
            if (candidate->second.color_attachments[0].renderbuffer ==
                context->bound_renderbuffer) {
                framebuffer = candidate;
                break;
            }
        }
        if (framebuffer == context->framebuffers.end() &&
            context->bound_framebuffer != 0U)
            framebuffer =
                context->framebuffers.find(context->bound_framebuffer);
        if (framebuffer == context->framebuffers.end()) {
            call.set_return(0U);
            return;
        }
        const auto saved_framebuffer = context->bound_framebuffer;
        context->bound_framebuffer = framebuffer->first;
        const auto binding = resolve_render_target(call, *context);
        context->bound_framebuffer = saved_framebuffer;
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
    };
    registry.register_objc_instance_method(std::string { opengles_image },
        "EAGLContext", "presentRenderbuffer:",
        "-[EAGLContext presentRenderbuffer:]", present);
    registry.register_objc_instance_method(std::string { opengles_image },
        "EAGLContext", "presentRenderbuffer:atTime:",
        "-[EAGLContext presentRenderbuffer:atTime:]", present);
    registry.register_objc_instance_method(std::string { opengles_image },
        "EAGLContext", "attachImage:toCoreSurface:invertedRender:",
        "-[EAGLContext attachImage:toCoreSurface:invertedRender:]",
        [this](UserlandHleCall& call) {
            if (eagl_context_abi(call) == EaglContextAbi::FirmwareMacroDispatch) {
                call.resume_original_persistently();
                return;
            }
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
                    texture = framebuffer->second.color_attachments[0].texture;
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
        const auto previous = surfaces_.find(current.draw_surface);
        if (!program_flush_failed_ && pending_program_targets_.contains(render_target_key(current.draw_surface)) &&
            previous != surfaces_.end() &&
            !previous->second.backing_identifier) {
            await_program_flush(call,
                [this](UserlandHleCall& resumed) { make_current(resumed); },
                render_target_key(current.draw_surface));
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
        bind_guest_frontend(resumed, context);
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
    const auto add = [&](std::string_view symbol,
                         UserlandHleRegistry::Handler handler) {
        registry.register_function(opengles_image, symbol, std::move(handler));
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
                if (api != 1U && api != 2U && api != 3U) {
                    egl_error_ = egl_bad_attribute;
                    call.set_return(0);
                    return;
                }
            }
            cursor += 8U;
        }
        auto state = default_context_state(api);
        if (const auto shared = call.argument(2)) {
            const auto found = contexts_.find(shared);
            if (found == contexts_.end()) {
                egl_error_ = egl_bad_context;
                call.set_return(0);
                return;
            }
            state.sharegroup = found->second.sharegroup;
        }
        const auto context = next_context_++;
        contexts_.emplace(context, std::move(state));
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
        if (!destroy_context(call, destroyed)) {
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
    registry.register_prefix(opengles_image, "_egl",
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
    if (!live->uniform_payload().empty())
        return live->uniform_payload()[index];
    return live->memory().read32(
        live->argument(pointer) + static_cast<std::uint32_t>(index * 4U));
}

void OpenGlesHle::alpha_function(const StateCall& call, float reference)
{
    auto* context = call.context;
    const auto function = call.argument(0);
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
    } else if (context->client_api != 1U || function < gles_abi::never ||
               function > gles_abi::always) {
        set_gl_error(call.processor, gles_abi::invalid_enum);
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
        set_gl_error(call.processor, current == nullptr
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
            set_gl_error(call.processor, gles_abi::invalid_value);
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
        set_gl_error(call.processor, gles_abi::invalid_value);
        return;
    }
    multiply_current_matrix(
        call, frustum ? GlesMatrix::frustum(
                            left, right, bottom, top, near_value, far_value)
                      : GlesMatrix::orthographic(
                            left, right, bottom, top, near_value, far_value));
}

bool OpenGlesHle::set_texture_environment(
    const StateCall& call, float parameter)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return false;
    }
    auto& unit = context->texture_units[context->active_texture_unit];
    auto& environment = unit.texture_environment;
    const auto name = call.argument(1);
    if (call.argument(0) == gl_point_sprite_oes && name == gl_coord_replace_oes) {
        if (parameter != 0.0F && parameter != 1.0F) {
            set_gl_error(call.processor, gles_abi::invalid_value);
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
        set_gl_error(call.processor, gles_abi::invalid_enum);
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
            set_gl_error(call.processor, gles_abi::invalid_enum);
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
            set_gl_error(call.processor, gles_abi::invalid_enum);
            return false;
        }
        environment.combine_rgb = value;
        return true;
    }
    if (name == gles_abi::combine_alpha) {
        if (!is_one_of(value, gles_abi::replace, gles_abi::modulate,
                gles_abi::add, gles_abi::add_signed, gles_abi::interpolate,
                gles_abi::subtract)) {
            set_gl_error(call.processor, gles_abi::invalid_enum);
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
            set_gl_error(call.processor, gles_abi::invalid_enum);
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
            set_gl_error(call.processor, gles_abi::invalid_enum);
            return false;
        }
        environment.rgb_operands[*operand_index] = value;
        return true;
    }
    if (alpha_operand_index) {
        if (!is_one_of(value, gles_abi::source_alpha,
                gles_abi::one_minus_source_alpha)) {
            set_gl_error(call.processor, gles_abi::invalid_enum);
            return false;
        }
        environment.alpha_operands[*alpha_operand_index] = value;
        return true;
    }
    if (name == gles_abi::rgb_scale || name == gles_abi::alpha_scale) {
        if (parameter != 1.0F && parameter != 2.0F && parameter != 4.0F) {
            set_gl_error(call.processor, gles_abi::invalid_value);
            return false;
        }
        if (name == gles_abi::rgb_scale) {
            environment.rgb_scale = parameter;
        } else {
            environment.alpha_scale = parameter;
        }
        return true;
    }
    set_gl_error(call.processor, gles_abi::invalid_enum);
    return false;
}

void OpenGlesHle::set_client_array(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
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
    } else if (call.argument(0) == gles_abi::point_size_array_oes) {
        array = &arrays.point_size_array;
    } else if (call.argument(0) == gles_abi::matrix_index_array_oes) {
        array = &arrays.matrix_index_array;
    } else if (call.argument(0) == gles_abi::weight_array_oes) {
        array = &arrays.weight_array;
    } else if (call.argument(0) == gles_abi::texture_coord_array) {
        array = &arrays.texture_arrays[context->client_active_texture_unit];
    } else {
        set_gl_error(call.processor, gles_abi::invalid_enum);
        return;
    }
    array->enabled = call.symbol == "_glEnableClientState";
}

void OpenGlesHle::set_blend_equation(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    const auto rgb = call.argument(0);
    const auto alpha = (call.live ? call.symbol.starts_with("_glBlendEquationSeparate") : call.words.size() == 2)
                           ? call.argument(1)
                           : rgb;
    if (!valid_blend_equation(rgb) || !valid_blend_equation(alpha)) {
        set_gl_error(call.processor, gles_abi::invalid_enum);
        return;
    }
    context->blend_equation_rgb = rgb;
    context->blend_equation_alpha = alpha;
}

void OpenGlesHle::set_load_identity(const StateCall& call)
{
    auto* context = call.context;
    auto* matrix = context == nullptr ? nullptr : current_matrix(*context);
    if (matrix == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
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
        set_gl_error(call.processor, gles_abi::invalid_operation);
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
        set_gl_error(call.processor, gles_abi::invalid_operation);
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
        set_gl_error(call.processor, gles_abi::invalid_operation);
    } else if (index >= (context->client_api >= 2U
                                ? gles_abi::programmable_texture_unit_count
                                : open_gles_guest_capabilities(
                                      context->guest_capabilities)
                                      .texture_units)) {
        set_gl_error(call.processor, gles_abi::invalid_enum);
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
        set_gl_error(call.processor, gles_abi::invalid_operation);
    } else if (index >=
               open_gles_guest_capabilities(context->guest_capabilities)
                   .texture_units) {
        set_gl_error(call.processor, gles_abi::invalid_enum);
    } else {
        context->client_active_texture_unit = index;
    }
}

void OpenGlesHle::set_enable(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    const auto capability = call.argument(0);
    auto& unit = context->texture_units[context->active_texture_unit];
    if (capability == gles_abi::texture_2d) {
        unit.texture_2d_enabled = true;
    } else if (capability == gles_abi::texture_rectangle_apple) {
        unit.texture_rectangle_enabled = true;
    } else {
        const auto flag = ContextState::draw_flag(capability);
        if (context->draw_flags & flag)
            return;
        if (capability == gles_abi::dither)
            context->dither = true;
        context->enabled_capabilities.insert(capability);
        context->draw_flags |= flag;
    }
}

void OpenGlesHle::set_disable(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    const auto capability = call.argument(0);
    auto& unit = context->texture_units[context->active_texture_unit];
    if (capability == gles_abi::texture_2d) {
        unit.texture_2d_enabled = false;
    } else if (capability == gles_abi::texture_rectangle_apple) {
        unit.texture_rectangle_enabled = false;
    } else {
        const auto flag = ContextState::draw_flag(capability);
        if (flag && !(context->draw_flags & flag))
            return;
        if (capability == gles_abi::dither)
            context->dither = false;
        context->enabled_capabilities.erase(capability);
        context->draw_flags &= ~flag;
    }
}

void OpenGlesHle::set_matrix_mode(const StateCall& call)
{
    auto* context = call.context;
    const auto mode = call.argument(0);
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
    } else if (mode != gles_abi::modelview && mode != gles_abi::projection &&
               mode != gles_abi::texture_matrix &&
               mode != gles_abi::matrix_palette_oes) {
        set_gl_error(call.processor, gles_abi::invalid_enum);
    } else {
        context->matrix_mode = mode;
    }
}

void OpenGlesHle::set_depth_mask(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
    } else {
        context->depth_mask = call.argument(0) != 0;
    }
}

void OpenGlesHle::set_front_face(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
    } else if (call.argument(0) != gles_abi::clockwise &&
               call.argument(0) != gles_abi::counter_clockwise) {
        set_gl_error(call.processor, gles_abi::invalid_enum);
    } else {
        context->front_face = call.argument(0);
    }
}

void OpenGlesHle::set_cull_face(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
    } else if (call.argument(0) != gles_abi::front &&
               call.argument(0) != gles_abi::back &&
               call.argument(0) != gles_abi::front_and_back) {
        set_gl_error(call.processor, gles_abi::invalid_enum);
    } else {
        context->cull_mode = call.argument(0);
    }
}

void OpenGlesHle::set_bind_texture(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    const auto target = call.argument(0);
    if (!texture_parameter_target(target)) {
        set_gl_error(call.processor, gles_abi::invalid_enum);
        return;
    }
    const auto name = call.argument(1);
    auto& unit = context->texture_units[context->active_texture_unit];
    auto& binding = target == gles_abi::texture_cube_map
                        ? unit.bound_texture_cube
                    : target == gles_abi::texture_3d ? unit.bound_texture_3d
                    : target == gles_abi::texture_2d_array ? unit.bound_texture_array
                    : target == gles_abi::texture_rectangle_apple
                        ? unit.bound_texture_rectangle
                        : unit.bound_texture_2d;
    std::uint32_t image = 0;
    if (name) {
        auto [it, inserted] = texture_names_.try_emplace(name);
        if (inserted)
            it->second = resources_.generate_texture();
        image = it->second;
        // The slot already certifies this resource's immutable target.
        // Deletion unbinds all contexts and removes the name mapping.
        if (!inserted && image && image == binding)
            return;
        const auto* texture = std::as_const(resources_).texture(image);
        if (texture && texture->target && texture->target != target)
            return set_gl_error(call.processor, gles_abi::invalid_operation);
        if (!texture || !texture->target) {
            if (!texture)
                resources_.ensure_texture(image);
            resources_.texture(image)->target = target;
        }
    }
    binding = image;
}

void OpenGlesHle::set_blend_func(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    const auto source = call.argument(0);
    const auto destination = call.argument(1);
    const auto programmable = context->client_api >= 2U;
    if (!valid_blend_factor(source, true, programmable) ||
        !valid_blend_factor(destination, false, programmable)) {
        set_gl_error(call.processor, gles_abi::invalid_enum);
        return;
    }
    const auto constant_color = [](std::uint32_t factor) {
        return factor == gl_constant_color ||
               factor == gl_one_minus_constant_color;
    };
    const auto constant_alpha = [](std::uint32_t factor) {
        return factor == gl_constant_alpha ||
               factor == gl_one_minus_constant_alpha;
    };
    if ((constant_color(source) && constant_alpha(destination)) ||
        (constant_alpha(source) && constant_color(destination)))
        return set_gl_error(call.processor, gles_abi::invalid_operation);
    if (call.live ? call.symbol != "_glBlendFunc" : call.words.size() == 4) {
        if (!valid_blend_factor(call.argument(2), true, programmable) ||
            !valid_blend_factor(call.argument(3), false, programmable)) {
            set_gl_error(call.processor, gles_abi::invalid_enum);
            return;
        }
        context->blend_alpha =
            std::array { call.argument(2), call.argument(3) };
    } else {
        context->blend_alpha.reset();
    }
    context->blend_source = source;
    context->blend_destination = destination;
}

void OpenGlesHle::set_pixel_storei(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    const auto parameter = call.argument(0);
    const auto value = call.argument(1);
    std::uint32_t* destination = nullptr;
    switch (parameter) {
    case 0x0d02U: destination = &context->pack_row_length; break;
    case 0x0d03U: destination = &context->pack_skip_rows; break;
    case 0x0d04U: destination = &context->pack_skip_pixels; break;
    case 0x806dU: destination = &context->unpack_skip_images; break;
    case 0x806eU: destination = &context->unpack_image_height; break;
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
        set_gl_error(call.processor, gles_abi::invalid_enum);
        return;
    }
    const auto alignment = parameter == gles_abi::unpack_alignment ||
                           parameter == gles_abi::pack_alignment;
    if ((alignment && value != 1U && value != 2U && value != 4U &&
            value != 8U) ||
        (!alignment && value > static_cast<std::uint32_t>(
                                   std::numeric_limits<std::int32_t>::max()))) {
        set_gl_error(call.processor, gles_abi::invalid_value);
        return;
    }
    *destination = value;
}

namespace {
    bool additional_buffer_target(std::uint32_t target)
    {
        switch (target) {
        case 0x88ebU: // PIXEL_PACK_BUFFER
        case 0x88ecU: // PIXEL_UNPACK_BUFFER
        case 0x8f36U: // COPY_READ_BUFFER
        case 0x8f37U: // COPY_WRITE_BUFFER
        case 0x8c8eU: // TRANSFORM_FEEDBACK_BUFFER
        case 0x8a11U: // UNIFORM_BUFFER
            return true;
        default:
            return false;
        }
    }
}

void OpenGlesHle::set_bind_buffer(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    const auto target = call.argument(0);
    if (additional_buffer_target(target)) {
        resources_.ensure_buffer(call.argument(1));
        context->additional_buffers[target] = call.argument(1);
        return;
    }
    if (target != gles_abi::array_buffer &&
        target != gles_abi::element_array_buffer) {
        set_gl_error(call.processor, gles_abi::invalid_enum);
        return;
    }
    auto& binding = target == gles_abi::array_buffer
                        ? context->bound_array_buffer
                        : context->vertex_arrays().bound_element_array_buffer;
    const auto name = call.argument(1);
    if (name && !resources_.has_buffer(name))
        resources_.ensure_buffer(name);
    binding = name;
}

void OpenGlesHle::set_alpha_func(const StateCall& call)
{
    alpha_function(call, std::bit_cast<float>(call.argument(1)));
}

namespace {
    // A mutable resource lookup detaches every level still held by a queued
    // draw. Reapplying a known filter or wrap needs no mutation. Leave first
    // writes (including explicit rectangle defaults) and validation to the
    // ordinary setter. Never retain a resource pointer across commands.
    bool unchanged_sampling_parameter(const GlesResourceStore& resources,
        const auto& call, std::uint32_t value)
    {
        const auto target = call.argument(0);
        if (!call.context || (target != gles_abi::texture_2d &&
                target != gles_abi::texture_rectangle_apple))
            return false;
        const auto parameter = call.argument(1);
        if (parameter < gles_abi::texture_mag_filter || parameter > gles_abi::texture_wrap_t)
            return false;
        const auto& unit = call.context->texture_units[call.context->active_texture_unit];
        const auto image = target == gles_abi::texture_2d ? unit.bound_texture_2d
                                                          : unit.bound_texture_rectangle;
        const auto* texture = image ? resources.texture(image) : nullptr;
        if (!texture)
            return false;
        switch (parameter) {
        case gles_abi::texture_mag_filter:
            return texture->mag_filter == value;
        case gles_abi::texture_min_filter:
            return texture->min_filter_set && texture->min_filter == value;
        case gles_abi::texture_wrap_s:
            return texture->wrap_s_set && texture->wrap_s == value;
        case gles_abi::texture_wrap_t:
            return texture->wrap_t_set && texture->wrap_t == value;
        default:
            return false;
        }
    }
}

void OpenGlesHle::set_tex_parameteri(const StateCall& call)
{
    const auto raw = call.argument(2);
    if (unchanged_sampling_parameter(resources_, call, raw))
        return;
    const auto value = continuous_parameter(call.argument(1))
                           ? std::bit_cast<std::uint32_t>(static_cast<float>(
                                 static_cast<std::int32_t>(raw)))
                           : raw;
    set_texture_parameter(call, value);
}

void OpenGlesHle::set_tex_parameterf(const StateCall& call)
{
    // Keep continuous parameters as float bits in the resource store.
    const auto raw = call.argument(2);
    if (continuous_parameter(call.argument(1))) {
        set_texture_parameter(call, raw);
        return;
    }
    const auto value = std::bit_cast<float>(raw);
    if (!std::isfinite(value) || value < 0.0F ||
        static_cast<double>(value) >
            std::numeric_limits<std::uint32_t>::max()) {
        set_gl_error(call.processor, gles_abi::invalid_enum);
        return;
    }
    const auto rounded = static_cast<std::uint32_t>(std::round(value));
    if (!unchanged_sampling_parameter(resources_, call, rounded))
        set_texture_parameter(call, rounded);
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
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    for (std::size_t index = 0; index < 4; ++index) {
        context->clear_color[index] =
            std::clamp(std::bit_cast<float>(call.argument(index)), 0.0F, 1.0F);
    }
    const auto channel = [](float value) {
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
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    const auto width = static_cast<std::int32_t>(call.argument(2));
    const auto height = static_cast<std::int32_t>(call.argument(3));
    if (width < 0 || height < 0) {
        set_gl_error(call.processor, gles_abi::invalid_value);
        return;
    }
    context->viewport = { static_cast<std::int32_t>(call.argument(0)),
        static_cast<std::int32_t>(call.argument(1)), width, height };
}

void OpenGlesHle::set_scissor(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    const auto width = static_cast<std::int32_t>(call.argument(2));
    const auto height = static_cast<std::int32_t>(call.argument(3));
    if (width < 0 || height < 0) {
        set_gl_error(call.processor, gles_abi::invalid_value);
        return;
    }
    context->scissor_box = { static_cast<std::int32_t>(call.argument(0)),
        static_cast<std::int32_t>(call.argument(1)), width, height };
}

void OpenGlesHle::set_color_mask(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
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
        set_gl_error(call.processor, gles_abi::invalid_operation);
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
        set_gl_error(call.processor, gles_abi::invalid_operation);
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
        set_gl_error(call.processor, context == nullptr ? gles_abi::invalid_operation
                                              : gles_abi::invalid_value);
        return;
    }
    auto& environment = context->texture_units[context->active_texture_unit]
                            .texture_environment;
    const auto name = call.argument(1);
    const auto decode = [&, fixed = call.symbol == "_glTexEnvxv"](
                            std::uint32_t raw) {
        if (call.symbol == "_glTexEnviv") {
            const auto value = static_cast<float>(static_cast<std::int32_t>(raw));
            return name == gles_abi::texture_environment_color
                ? value / static_cast<float>(INT32_MAX) : value;
        }
        return fixed ? fixed_environment_value(name, raw)
                     : std::bit_cast<float>(raw);
    };
    if (call.argument(0) == gles_abi::texture_environment &&
        name == gles_abi::texture_environment_color) {
        Vec4 color;
        for (std::size_t component = 0; component < color.size(); ++component) {
            const auto raw = call.input_word(2, component);
            if (!raw) {
                set_gl_error(call.processor, gles_abi::invalid_value);
                return;
            }
            const auto value = decode(*raw);
            if (!std::isfinite(value)) {
                set_gl_error(call.processor, gles_abi::invalid_value);
                return;
            }
            color[component] = std::clamp(value, 0.0F, 1.0F);
        }
        environment.color = color;
        return;
    }
    const auto raw = call.input_word(2, 0);
    if (!raw) {
        set_gl_error(call.processor, gles_abi::invalid_value);
        return;
    }
    set_texture_environment(call, decode(*raw));
}

void OpenGlesHle::set_line_width(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    const auto raw = call.argument(0);
    const auto width = call.symbol == "_glLineWidthx"
        ? fixed_float(raw)
        : std::bit_cast<float>(raw);
    if (!std::isfinite(width) || width <= 0.0F) {
        set_gl_error(call.processor, gles_abi::invalid_value);
        return;
    }
    context->line_width = width;
}

void OpenGlesHle::set_stencil_mask(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
    } else {
        context->stencil_mask = context->stencil_writemask_back = call.argument(0);
    }
}

void OpenGlesHle::set_alpha_funcx(const StateCall& call)
{
    const auto reference = static_cast<std::int32_t>(call.argument(1));
    alpha_function(call, static_cast<float>(reference) / 65536.0F);
}

void OpenGlesHle::set_tex_envx(const StateCall& call)
{
    set_texture_environment(call,
        fixed_environment_value(call.argument(1), call.argument(2)));
}

OpenGlesHle::StateCall OpenGlesHle::state_call(UserlandHleCall& call)
{
    return { call.cpu().processor_id(), current_context(call), call.symbol(), &call, {} };
}

std::optional<std::pair<std::uint32_t, std::uint32_t>>
OpenGlesHle::texture_image(
    UserlandHleCall& call, ContextState& context, std::int32_t level)
{
    const auto target = call.argument(0);
    const bool cube = target >= gles_abi::cube_positive_x &&
                      target <= gles_abi::cube_negative_z;
    const auto symbol = call.symbol();
    const bool volume =
        target == gles_abi::texture_3d || target == gles_abi::texture_2d_array;
    if (volume != symbol.ends_with("3D") && !symbol.starts_with("_glGetTex")) {
        set_gl_error(call, gles_abi::invalid_enum);
        return std::nullopt;
    }
    const auto maximum =
        target == gles_abi::texture_3d
            ? gles_abi::maximum_3d_size
            : open_gles_guest_capabilities(context.guest_capabilities)
                  .maximum_texture_dimension;
    if (level < 0 || level >= std::bit_width(maximum) ||
        (target == gles_abi::texture_rectangle_apple && level != 0)) {
        set_gl_error(call, gles_abi::invalid_value);
        return std::nullopt;
    }
    if (symbol == "_glTexImage2D" || symbol == "_glCompressedTexImage2D") {
        const auto width = call.argument(3), height = call.argument(4);
        if (width > (maximum >> level) || height > (maximum >> level) ||
            (cube && width != height)) {
            set_gl_error(call, gles_abi::invalid_value);
            return std::nullopt;
        }
    }
    const auto image_level = static_cast<std::uint32_t>(level) +
                             (cube ? (target - gles_abi::cube_positive_x) *
                                         gles_abi::cube_face_stride
                                   : 0U);
    if (!volume && !cube && target != gles_abi::texture_2d &&
        target != gles_abi::texture_rectangle_apple) {
        set_gl_error(call, gles_abi::invalid_enum);
        return std::nullopt;
    }
    const auto binding =
        active_texture(context, cube ? gles_abi::texture_cube_map : target);
    return std::pair { binding, image_level };
}

std::optional<std::uint32_t> OpenGlesHle::buffer_binding(
    UserlandHleCall& call, std::size_t argument)
{
    const auto* context = current_context(call);
    if (!context) {
        set_gl_error(call, gles_abi::invalid_operation);
        return std::nullopt;
    }
    switch (call.argument(argument)) {
    case gles_abi::array_buffer:
        return context->bound_array_buffer;
    case gles_abi::element_array_buffer:
        return context->vertex_arrays().bound_element_array_buffer;
    default:
        if (additional_buffer_target(call.argument(argument))) {
            const auto it =
                context->additional_buffers.find(call.argument(argument));
            return it == context->additional_buffers.end() ? 0U : it->second;
        }
        set_gl_error(call, gles_abi::invalid_enum);
        return std::nullopt;
    }
}

void OpenGlesHle::register_gles(UserlandHleRegistry& registry)
{
    registry.register_guest_function(
        "/QuartzCore.framework/QuartzCore", quartzcore_update_image);
    const auto add = [&registry](std::string_view symbol,
                         UserlandHleRegistry::Handler handler) {
        registry.register_function(opengles_image, symbol, std::move(handler));
    };
    // GLI reserves r0 for the context. Four-word setters need one
    // captured stack word when reached through that dispatch table.
    const auto state4 = [&registry](std::string_view symbol, UserlandHleRegistry::Handler handler) {
        registry.register_state_function(opengles_image,
            symbol, std::move(handler), UserlandHleRegistry::StateAbi::Words4);
    };
    const auto context_state = [&registry](std::string_view symbol,
                                   UserlandHleRegistry::Handler handler) {
        registry.register_state_function(opengles_image,
            symbol, std::move(handler),
            UserlandHleRegistry::StateAbi::ContextFirst);
    };
    add("_glGetError", [this](UserlandHleCall& call) {
        if (program_renderer_ && program_renderer_->errors_ready())
            collect_program_draw_errors();
        auto& current = thread(call);
        call.set_return(current.gl_error);
        current.gl_error = gl_no_error;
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
            value = context && context->client_api >= 3U ? "OpenGL ES 3.0"
                : context && context->client_api >= 2U ? "OpenGL ES 2.0"
                                                       : profile.version;
            break;
        case gl_shading_language_version:
            if (!context || context->client_api < 2) {
                set_gl_error(call, gles_abi::invalid_enum);
                call.set_return(0);
                return;
            }
            value = context->client_api >= 3U ? "OpenGL ES GLSL ES 3.00"
                                              : "OpenGL ES GLSL ES 1.00";
            break;
        case gl_extensions:
            call.set_return(call.intern_string(open_gles_extensions(
                context ? context->guest_capabilities
                        : OpenGlesGuestCapabilitySet::MbxLiteLegacy,
                context ? context->client_api : 1U)));
            return;
        default:
            set_gl_error(call, gles_abi::invalid_enum);
            call.set_return(0);
            return;
        }
        call.set_return(call.intern_string(value));
    });
    context_state("_glActiveTexture", setter<&OpenGlesHle::set_active_texture>());
    context_state("_glClientActiveTexture", setter<&OpenGlesHle::set_client_active_texture>());
    state4("_glColor4f", setter<&OpenGlesHle::set_color4f>());
    state4("_glColor4ub", setter<&OpenGlesHle::set_color4ub>());
    context_state("_glLineWidth", setter<&OpenGlesHle::set_line_width>());
    context_state("_glAlphaFunc", setter<&OpenGlesHle::set_alpha_func>());
    add("_glAlphaFuncx", setter<&OpenGlesHle::set_alpha_funcx>());
    add("_glColor4x", setter<&OpenGlesHle::set_color4f>());
    add("_glLineWidthx", setter<&OpenGlesHle::set_line_width>());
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
        context->depth_range_near = endpoint(call.argument(0));
        context->depth_range_far = endpoint(call.argument(1));
    };
    context_state("_glDepthRangef", set_depth_range);
    add("_glDepthRangex", set_depth_range);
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
        case gles_abi::point_size_array_oes: return &arrays.point_size_array;
        case gles_abi::matrix_index_array_oes: return &arrays.matrix_index_array;
        case gles_abi::weight_array_oes: return &arrays.weight_array;
        case gles_abi::texture_coord_array:
            return &arrays.texture_arrays[context.client_active_texture_unit];
        default:
            return nullptr;
        }
    };
    context_state("_glMatrixMode", setter<&OpenGlesHle::set_matrix_mode>());
    context_state("_glLoadIdentity", setter<&OpenGlesHle::set_load_identity>());
    registry.register_state_function(opengles_image, "_glLoadMatrixf",
        setter<&OpenGlesHle::matrix_data>(), UserlandHleRegistry::StateAbi::MatrixPointer);
    add("_glLoadMatrixx", setter<&OpenGlesHle::matrix_data>());
    registry.register_state_function(opengles_image, "_glMultMatrixf",
        setter<&OpenGlesHle::matrix_data>(), UserlandHleRegistry::StateAbi::MatrixPointer);
    add("_glMultMatrixx", setter<&OpenGlesHle::matrix_data>());
    context_state("_glTranslatef", setter<&OpenGlesHle::transform>());
    add("_glTranslatex", setter<&OpenGlesHle::transform>());
    context_state("_glScalef", setter<&OpenGlesHle::transform>());
    add("_glScalex", setter<&OpenGlesHle::transform>());
    state4("_glRotatef", setter<&OpenGlesHle::transform>());
    add("_glRotatex", setter<&OpenGlesHle::transform>());
    registry.register_state_function(opengles_image, "_glOrthof",
        setter<&OpenGlesHle::projection>(), UserlandHleRegistry::StateAbi::Words6);
    add("_glOrthox", setter<&OpenGlesHle::projection>());
    registry.register_state_function(opengles_image, "_glFrustumf",
        setter<&OpenGlesHle::projection>(), UserlandHleRegistry::StateAbi::Words6);
    add("_glFrustumx", setter<&OpenGlesHle::projection>());
    context_state("_glPushMatrix", setter<&OpenGlesHle::set_push_matrix>());
    context_state("_glPopMatrix", setter<&OpenGlesHle::set_pop_matrix>());
    state4("_glClearColor", setter<&OpenGlesHle::set_clear_color>());
    add("_glClearColorx", [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        for (std::size_t index = 0; index < 4; ++index) {
            context->clear_color[index] =
                std::clamp(fixed_float(call.argument(index)), 0.0F, 1.0F);
        }
        const auto channel = [](float value) {
            return static_cast<std::uint32_t>(value * 255.0F);
        };
        const auto red = channel(context->clear_color[0]);
        const auto green = channel(context->clear_color[1]);
        const auto blue = channel(context->clear_color[2]);
        const auto alpha = channel(context->clear_color[3]);
        context->clear_argb =
            (alpha << 24U) | (red << 16U) | (green << 8U) | blue;
    });
    add("_glClear", [this](UserlandHleCall& call) {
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
        if (!framebuffer_complete(*context, context->bound_framebuffer))
            return set_gl_error(call, gles_abi::invalid_framebuffer_operation);
        try {
            clear_depth_stencil(call, *context, mask, context->depth_clear,
                context->stencil_clear);
            if (!(mask & gles_abi::color_buffer_bit) ||
                std::ranges::none_of(context->color_mask, [](bool enabled) { return enabled; }))
                return;
            const auto& fb =
                context->framebuffer_state(context->bound_framebuffer);
            if (std::any_of(fb.draw_buffers.begin() + 1, fb.draw_buffers.end(),
                    [](auto slot) { return slot != 0; }))
                return write_framebuffer_colors(
                    call, std::nullopt, context->clear_argb);
            if (!fb.draw_buffers[0] || (context->bound_framebuffer &&
                                           !fb.color_attachments[0].texture))
                return;
        } catch (const std::bad_alloc&) {
            return set_gl_error(call, gles_abi::out_of_memory);
        }
        const auto binding = resolve_render_target(call, *context, true);
        if (!binding)
            return set_gl_error(call, gles_abi::invalid_operation);
        const auto clear_argb = binding->premultiplied
                                    ? premultiply_argb(context->clear_argb)
                                    : context->clear_argb;
        const auto all_channels = std::all_of(context->color_mask.begin(),
            context->color_mask.end(), [](bool enabled) { return enabled; });
        const auto scissor_enabled =
            context->enabled_capabilities.contains(gles_abi::scissor_test);
        const auto scissor = context->raster_box(context->scissor_box);
        if (pending_program_targets_.contains(binding->key)) {
            // Use the same rounded, optionally premultiplied bytes as Vulkan.
            const auto channel = [clear_argb](unsigned shift) {
                return static_cast<float>((clear_argb >> shift) & 255U) / 255.0f;
            };
            return submit_program_clear(call, binding->key,
                { channel(16), channel(8), channel(0), channel(24) },
                context->color_mask, scissor_enabled, scissor);
        }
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
        const auto target = binding->key;
        if (renderer_->accelerated() && command_encoder_ &&
            (all_channels || (binding->backing_identifier && program_renderer_))) {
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
#if defined(__ANDROID__)
            // Start the same resident pass as a programmable draw. In
            // particular, a full IOSurface clear followed by a simple blit
            // must not bounce through Vulkan before the next GLSL layer.
            // Native pixmaps and FBOs share the normal publication boundaries.
            const bool full = !left && !top && right == width && bottom == height;
            const auto kind = binding->host_surface->descriptor().kind;
            const bool private_fbo = binding->framebuffer_texture && !binding->backing_identifier &&
                kind == PerfSurfaceKind::GlesRenderTarget && !binding->host_surface->presentation_leased();
            const auto shared_target = [&] {
                if (!binding->backing_identifier || kind != PerfSurfaceKind::CoreSurface ||
                    frame->host_surface != binding->host_surface ||
                    !native_target_live(*binding) || binding->host_surface->presentation_leased() ||
                    !binding->host_surface->work_succeeded())
                    return false;
                // A scissored or masked scanout clear must load the old
                // pixels. Keep that load and subsequent layers in one pass
                // instead of invalidating the last published AHB in Vulkan.
                if ((!full || !all_channels) && !binding->host_surface->scanout_presentation_sequence())
                    return false;
                const auto backing = surface_store_->find(*binding->backing_identifier);
                return backing && !backing->provenance.client_memory;
            };
            if (jit_draws_ && context->client_api >= 2 && program_renderer_ && program_renderer_->initialized() &&
                program_renderer_->shares_target_with(*renderer_) &&
                (private_fbo || shared_target())) {
                GlesProgramDraw clear;
                clear.clear_argb = clear_argb;
                clear.stencil_attachment = current_stencil_buffer(call, *context) != nullptr;
                if (!program_draw_flush(*binding, clear)) {
                    GlesRasterState state;
                    state.resource_owner = renderer_owner_;
                    state.render_target_inverted_vertical = binding->inverted_vertical;
                    state.color_mask = context->color_mask;
                    state.scissor_enabled = !full;
                    state.scissor_box = scissor;
                    std::size_t bytes {};
                    std::shared_ptr<GlesProgramWorker::PreparedDraw> prepared;
                    try {
                        prepared = program_renderer_->prepare_draw(*frame, binding->key,
                            std::move(clear), gles_abi::triangles, state, draw_issuer(call),
                            bytes, true, true, *surface_store_);
                    } catch (const std::bad_alloc&) {
                        // No FIFO admission yet. The native clear needs no packet.
                    } catch (const std::length_error&) {
                        // Larger than the snapshot budget.
                    }
                    if (prepared)
                        return submit_program_draw(call, *binding, { frame->width, frame->height },
                            std::move(prepared), true);
                }
            }
#endif
            if (all_channels) {
                write_native_async(call, *binding,
                    { static_cast<std::int32_t>(left),
                        static_cast<std::int32_t>(top),
                        static_cast<std::uint32_t>(right - left),
                        static_cast<std::uint32_t>(bottom - top) },
                    clear_argb);
                return;
            }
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
    });
    state4("_glViewport", setter<&OpenGlesHle::set_viewport>());
    state4("_glScissor", setter<&OpenGlesHle::set_scissor>());
    state4("_glColorMask", setter<&OpenGlesHle::set_color_mask>());
    context_state("_glDepthMask", setter<&OpenGlesHle::set_depth_mask>());
    add("_glClearDepthx", [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (!context) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        const auto value = static_cast<std::int32_t>(call.argument(0));
        context->depth_clear =
            static_cast<float>(std::clamp(value, 0, 65'536)) / 65'536.0F;
    });
    context_state("_glStencilMask", setter<&OpenGlesHle::set_stencil_mask>());
    context_state("_glFrontFace", setter<&OpenGlesHle::set_front_face>());
    context_state("_glCullFace", setter<&OpenGlesHle::set_cull_face>());
    context_state("_glEnable", setter<&OpenGlesHle::set_enable>());
    context_state("_glDisable", setter<&OpenGlesHle::set_disable>());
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
        const GlesWorkTrace trace { "GLES allocate guest names" };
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
                // BindTexture can reserve arbitrary guest names. A normal
                // monotonic allocation appends without a second tree walk.
                for (;;) {
                    name = next_texture_name_++;
                    if (!name)
                        continue;
                    const auto before = texture_names_.size();
                    auto it = texture_names_.try_emplace(texture_names_.end(), name);
                    if (texture_names_.size() != before) {
                        it->second = resources_.generate_texture();
                        break;
                    }
                }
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
        call.set_return(current_context(call) && found != texture_names_.end() &&
                        resources_.has_texture(found->second));
    });
    add("_glIsBuffer", [this](UserlandHleCall& call) {
        call.set_return(current_context(call) &&
                        resources_.has_buffer(call.argument(0)));
    });

    context_state("_glBindTexture", setter<&OpenGlesHle::set_bind_texture>());
    context_state("_glBindBuffer", setter<&OpenGlesHle::set_bind_buffer>());
    add("_glDeleteTextures",
        [this](UserlandHleCall& call) { delete_names(call); });
    add("_glDeleteBuffers",
        [this](UserlandHleCall& call) { delete_names(call); });
    context_state("_glPixelStorei", setter<&OpenGlesHle::set_pixel_storei>());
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
    add("_glTexImage2D", [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        // GLI puts the dimensions, format and pixel pointer on the stack.
        // Take one VM snapshot, including any QuartzCore pitch metadata,
        // and release it before the allocation and bulk pixel transfer.
        std::optional<AddressSpace::ExclusiveAccess> arguments;
        if (!call.memory().owns_exclusive_access())
            arguments.emplace(call.memory());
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
        const auto format = call.argument(6);
        const auto type = call.argument(7);
        const auto pixels = call.argument(8);
        const auto buffer = context->additional_binding(gles_abi::pixel_unpack_buffer);
        const auto unpack = buffer ? context->unpack :
            texture_unpack(call, context->unpack, static_cast<std::uint32_t>(width),
                static_cast<std::uint32_t>(height), pixels);
        arguments.reset();
        auto error = resources_.upload_texture_2d(call.memory(), binding,
            image_level, call.argument(2), static_cast<std::uint32_t>(width),
            static_cast<std::uint32_t>(height), format, type, pixels, unpack,
            texture_client_bitmap_profile(call, context->guest_capabilities),
            resources_.buffer(buffer));
        if (error == gles_abi::no_error && level == 0)
            error = generate_texture_mipmaps(resources_, binding, false, image_level);
        if (error != gles_abi::no_error)
            set_gl_error(call, error);
    });
    add("_glCompressedTexImage2D", [this](UserlandHleCall& call) {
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
        if (std::ranges::find(gles_abi::compressed_formats, format) ==
            gles_abi::compressed_formats.end()) {
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        if (level < 0 || width <= 0 || height <= 0 || border != 0) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        auto error = resources_.upload_compressed_texture_2d(call.memory(),
            binding, image_level, format, static_cast<std::uint32_t>(width),
            static_cast<std::uint32_t>(height), call.argument(6),
            call.argument(7),
            resources_.buffer(
                context->additional_binding(gles_abi::pixel_unpack_buffer)));
        if (error == gles_abi::no_error && level == 0)
            error = generate_texture_mipmaps(resources_, binding, false, image_level);
        if (error != gles_abi::no_error)
            set_gl_error(call, error);
    });
    add("_glTexSubImage2D", [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        // GLI puts the dimensions, format and pixel pointer on the stack.
        // Take one VM snapshot, including any QuartzCore pitch metadata,
        // and release it before the allocation and bulk pixel transfer.
        std::optional<AddressSpace::ExclusiveAccess> arguments;
        if (!call.memory().owns_exclusive_access())
            arguments.emplace(call.memory());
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
        const auto* texture = std::as_const(resources_).texture(binding);
        const auto previous = texture && texture->levels.contains(image_level)
            ? texture->levels.at(image_level).revision : 0;
        const auto format = call.argument(6);
        const auto type = call.argument(7);
        const auto pixels = call.argument(8);
        const auto buffer = context->additional_binding(gles_abi::pixel_unpack_buffer);
        const auto unpack = buffer ? context->unpack :
            texture_unpack(call, context->unpack, static_cast<std::uint32_t>(width),
                static_cast<std::uint32_t>(height), pixels);
        arguments.reset();
        auto error = resources_.update_texture_2d(call.memory(), binding,
            image_level, static_cast<std::uint32_t>(x),
            static_cast<std::uint32_t>(y), static_cast<std::uint32_t>(width),
            static_cast<std::uint32_t>(height), format, type, pixels, unpack,
            texture_client_bitmap_profile(call, context->guest_capabilities),
            resources_.buffer(buffer));
        if (!error && previous && width && height) {
            const auto& updated = std::as_const(resources_).texture(binding)->levels.at(image_level);
            texture_updates.record(renderer_owner_, previous, updated.revision,
                { x, y, static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height) });
        }
        if (error == gles_abi::no_error && level == 0)
            error = generate_texture_mipmaps(resources_, binding, false, image_level);
        if (error != gles_abi::no_error)
            set_gl_error(call, error);
    });
    context_state("_glTexParameteri", setter<&OpenGlesHle::set_tex_parameteri>());
    context_state("_glTexParameterf", setter<&OpenGlesHle::set_tex_parameterf>());
    context_state("_glTexParameterx", setter<&OpenGlesHle::set_tex_parameterx>());
    context_state("_glTexEnvi", setter<&OpenGlesHle::set_tex_envi>());
    context_state("_glTexEnvf", setter<&OpenGlesHle::set_tex_envf>());
    add("_glTexEnvx", setter<&OpenGlesHle::set_tex_envx>());
    add("_glTexEnvfv", setter<&OpenGlesHle::set_tex_envfv>());
    add("_glTexEnvxv", setter<&OpenGlesHle::set_tex_envfv>());
    const auto parameter_vector = [this](UserlandHleCall& call) {
        texture_parameter_vector(call);
    };
    add("_glTexParameteriv", parameter_vector);
    add("_glTexParameterfv", parameter_vector);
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
    add("_glBufferData", [this](UserlandHleCall& call) {
        const auto binding = buffer_binding(call);
        if (!binding)
            return;
        const auto size = static_cast<std::int32_t>(call.argument(1));
        if (size < 0) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        const auto usage = call.argument(3);
        if ((usage & ~3U) != gles_abi::static_draw &&
            (usage & ~3U) != gles_abi::dynamic_draw &&
            (usage & ~3U) != gles_abi::stream_draw) {
            return set_gl_error(call, gles_abi::invalid_enum);
        }
        if ((usage & 3U) == 3U) {
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        const auto error = resources_.upload_buffer(call.memory(), *binding,
            static_cast<std::uint32_t>(size), call.argument(2),
            call.argument(3));
        if (error != gles_abi::no_error)
            set_gl_error(call, error);
    });
    add("_glBufferSubData", [this](UserlandHleCall& call) {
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
    add("_glMapBufferOES", [this](UserlandHleCall& call) { map_buffer(call); });
    state4("_glVertexPointer", setter<&OpenGlesHle::set_vertex_pointer>());
    context_state("_glNormalPointer", setter<&OpenGlesHle::set_normal_pointer>());
    state4("_glColorPointer", setter<&OpenGlesHle::set_color_pointer>());
    state4("_glTexCoordPointer", setter<&OpenGlesHle::set_tex_coord_pointer>());
    context_state("_glEnableClientState", setter<&OpenGlesHle::set_client_array>());
    context_state("_glDisableClientState", setter<&OpenGlesHle::set_client_array>());
    context_state("_glClearStencil", [this](UserlandHleCall& call) {
        if (auto* context = current_context(call))
            context->stencil_clear = call.argument(0);
        else
            set_gl_error(call, gles_abi::invalid_operation);
    });
    context_state("_glPolygonOffset", [this](UserlandHleCall& call) {
        if (auto* context = current_context(call)) {
            context->polygon_factor = std::bit_cast<float>(call.argument(0));
            context->polygon_units = std::bit_cast<float>(call.argument(1));
        } else {
            set_gl_error(call, gles_abi::invalid_operation);
        }
    });
    state4("_glBlendFuncSeparate", setter<&OpenGlesHle::set_blend_func>());
    state4("_glBlendFuncSeparateOES", setter<&OpenGlesHle::set_blend_func>());
    context_state("_glBlendFunc", setter<&OpenGlesHle::set_blend_func>());
    context_state("_glBlendEquation", setter<&OpenGlesHle::set_blend_equation>());
    context_state("_glBlendEquationOES", setter<&OpenGlesHle::set_blend_equation>());
    context_state("_glBlendEquationSeparate", setter<&OpenGlesHle::set_blend_equation>());
    context_state("_glBlendEquationSeparateOES", setter<&OpenGlesHle::set_blend_equation>());
    add("_glDrawArrays", [this](UserlandHleCall& call) { draw(call, false); });
    add("_glDrawElements", [this](UserlandHleCall& call) { draw(call, true); });
    add("_glReadPixels", [this](UserlandHleCall& call) { read_pixels(call); });
    add("_glFlush",
        [this](UserlandHleCall& call) { finish_async(call, false); });
    add("_glFinish",
        [this](UserlandHleCall& call) { finish_async(call, true); });
    registry.register_prefix(opengles_image, "_gl",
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
