// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space.hpp"
#include "foundation/userland_hle.hpp"
#include "graphics/surface_store.hpp"
#include "guest_eagl_window.hpp"
#include "kernel/opengles_hle.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <memory>
#include <new>
#include <vector>

namespace ilemu {
namespace {
    constexpr std::string_view opengles_image {
        "/OpenGLES.framework/OpenGLES"
    };
    constexpr std::uint32_t gl_renderbuffer_width = 0x8d42;
    constexpr std::uint32_t gl_renderbuffer_height = 0x8d43;
    constexpr std::uint32_t gl_renderbuffer_internal_format = 0x8d44;
    constexpr std::uint32_t gl_renderbuffer_color_format = 0x8e10;
    constexpr std::uint32_t gl_framebuffer_incomplete_missing_attachment = 0x8cd7;
    constexpr std::uint32_t gl_framebuffer_attachment_object_type = 0x8cd0;
    constexpr std::uint32_t gl_framebuffer_attachment_object_name = 0x8cd1;
    constexpr std::uint32_t gl_framebuffer_attachment_texture_level = 0x8cd2;
    constexpr std::uint32_t gl_framebuffer_attachment_texture_cube_map_face =
        0x8cd3;
    bool framebuffer_target(std::uint32_t target)
    {
        return target == gles_abi::framebuffer ||
               target == gles_abi::read_framebuffer_apple ||
               target == gles_abi::draw_framebuffer_apple;
    }

    class DrawableWindowRelease
        : public std::enable_shared_from_this<DrawableWindowRelease> {
    public:
        explicit DrawableWindowRelease(std::vector<GuestEaglWindow> windows)
            : windows_ { std::move(windows) }
        {
        }

        void run(UserlandHleCall& call)
        {
            if (next_ == windows_.size()) {
                call.set_return(0U);
                return;
            }
            const auto window = windows_[next_++];
            window.release(
                call, [self = shared_from_this()](
                          UserlandHleCall& released) { self->run(released); });
        }

    private:
        std::vector<GuestEaglWindow> windows_;
        std::size_t next_ { };
    };

    template <typename Objects>
    std::uint32_t available_name(const Objects& objects)
    {
        // Both namespaces reuse the lowest free nonzero name on drawable rebuilds.
        std::uint32_t name = 1U;
        for (const auto& entry : objects) {
            if (entry.first > name)
                break;
            if (entry.first == name && ++name == 0U)
                return 0U;
        }
        return name;
    }
} // namespace

std::uint32_t OpenGlesHle::ContextState::framebuffer_samples(
    std::uint32_t name) const
{
    const auto fb = framebuffers.find(name);
    if (fb == framebuffers.end())
        return 0;
    const auto samples = [&](std::uint32_t buffer) {
        const auto it = sharegroup->renderbuffers.find(buffer);
        return it == sharegroup->renderbuffers.end() ? 0U : it->second.samples;
    };
    for (const auto& color : fb->second.color_attachments)
        if (color.texture || color.renderbuffer)
            return samples(color.renderbuffer);
    return samples(fb->second.depth_renderbuffer
                       ? fb->second.depth_renderbuffer
                       : fb->second.stencil_renderbuffer);
}

bool OpenGlesHle::ContextState::matching_samples(std::uint32_t name) const
{
    if (!name)
        return true;
    const auto& fb = framebuffer_state(name);
    const auto samples = framebuffer_samples(name);
    const auto matches = [&](std::uint32_t buffer, std::uint32_t texture) {
        if (!buffer)
            return !texture || !samples;
        const auto it = sharegroup->renderbuffers.find(buffer);
        return it == sharegroup->renderbuffers.end() ||
               it->second.samples == samples;
    };
    return std::ranges::all_of(fb.color_attachments,
               [&](const auto& color) {
                   return matches(color.renderbuffer, color.texture);
               }) &&
           matches(fb.depth_renderbuffer, fb.depth_texture.texture) &&
           matches(fb.stencil_renderbuffer, fb.stencil_texture.texture);
}

void OpenGlesHle::ContextState::FramebufferState::attach(
    std::uint32_t slot, Attachment image)
{
    if (slot - gles_abi::color_attachment0 < color_attachments.size()) {
        color_attachments[slot - gles_abi::color_attachment0] = image;
        return;
    }
    if (slot == gles_abi::depth_attachment ||
        slot == gles_abi::depth_stencil_attachment) {
        depth_renderbuffer = image.renderbuffer;
        depth_texture = image.renderbuffer ? Attachment { } : image;
    }
    if (slot == gles_abi::stencil_attachment ||
        slot == gles_abi::depth_stencil_attachment) {
        stencil_renderbuffer = image.renderbuffer;
        stencil_texture = image.renderbuffer ? Attachment { } : image;
    }
}

// Four samples occupy a 2x2 grid in the host color and depth images.
// Keep all guest queries and resolve coordinates in logical pixels.
std::array<std::int32_t, 4> OpenGlesHle::ContextState::raster_box(
    std::array<std::int32_t, 4> box) const
{
    if (framebuffer_samples(bound_framebuffer)) {
        for (auto& value : box)
            value = static_cast<std::int32_t>(std::clamp<std::int64_t>(
                2LL * value, std::numeric_limits<std::int32_t>::min(),
                std::numeric_limits<std::int32_t>::max()));
    }
    return box;
}

bool OpenGlesHle::framebuffer_complete(
    const ContextState& context, std::uint32_t name) const
{
    if (!name)
        return true;
    if (!context.framebuffers.contains(name) || !context.matching_samples(name))
        return false;
    const auto& fb = context.framebuffer_state(name);
    std::uint32_t width = 0, height = 0;
    const auto complete = [&](const auto& image, std::uint32_t renderbuffer,
                              std::size_t component) {
        if (!image.texture && !renderbuffer)
            return true;
        auto texture = image.texture;
        if (renderbuffer) {
            const auto& buffers = context.sharegroup->renderbuffers;
            const auto found = buffers.find(renderbuffer);
            if (found == buffers.end())
                return false;
            texture = found->second.color_texture;
        }
        const auto* object = resources_.texture(texture);
        const auto level = renderbuffer ? 0U : image.image_level();
        if (!object || !object->levels.contains(level))
            return false;
        const auto& storage = object->levels.at(level);
        if (!width) {
            width = storage.width;
            height = storage.height;
        }
        const auto bits =
            GlesResourceStore::component_bits(storage.internal_format);
        return width && height && storage.width == width &&
               storage.height == height &&
               (component ? bits[component] != 0
                          : !bits[4] && !bits[5] && !storage.compressed_size());
    };
    return std::ranges::all_of(fb.color_attachments,
               [&](const auto& color) {
                   return complete(color, color.renderbuffer, 0);
               }) &&
           complete(fb.depth_texture, fb.depth_renderbuffer, 4) &&
           complete(fb.stencil_texture, fb.stencil_renderbuffer, 5) && width;
}

const GlesResourceStore::TextureLevel* OpenGlesHle::framebuffer_level(
    const ContextState& context, std::uint32_t name,
    std::uint32_t color_index) const
{
    if (!name || color_index >= gles_abi::draw_buffer_count ||
        !framebuffer_complete(context, name))
        return nullptr;
    const auto& image =
        context.framebuffer_state(name).color_attachments[color_index];
    const auto* texture = resources_.texture(image.texture);
    if (!texture)
        return nullptr;
    const auto level = texture->levels.find(image.image_level());
    return level == texture->levels.end() ? nullptr : &level->second;
}

OpenGlesHle::DepthBufferState* OpenGlesHle::current_depth_buffer(
    UserlandHleCall& call, ContextState& context, bool read)
{
    const auto name =
        read ? context.read_framebuffer : context.bound_framebuffer;
    if (name == 0) {
        const auto surface = surfaces_.find(
            read ? thread(call).read_surface : thread(call).draw_surface);
        return surface != surfaces_.end() && surface->second.depth
                   ? &*surface->second.depth
                   : nullptr;
    }
    const auto framebuffer = context.framebuffers.find(name);
    if (framebuffer == context.framebuffers.end())
        return nullptr;
    const auto buffer = context.sharegroup->renderbuffers.find(
        framebuffer->second.depth_renderbuffer);
    return buffer != context.sharegroup->renderbuffers.end() &&
                   buffer->second.depth
               ? &*buffer->second.depth
               : nullptr;
}

OpenGlesHle::StencilBufferState* OpenGlesHle::current_stencil_buffer(
    UserlandHleCall& call, ContextState& context, bool read)
{
    const auto name =
        read ? context.read_framebuffer : context.bound_framebuffer;
    if (!name) {
        // The EGL depth configuration is packed depth24/stencil8.
        auto* depth = current_depth_buffer(call, context, read);
        return depth ? &depth->stencil : nullptr;
    }
    const auto fb = context.framebuffers.find(name);
    if (fb == context.framebuffers.end())
        return nullptr;
    auto& buffers = context.sharegroup->renderbuffers;
    const auto buffer = buffers.find(fb->second.stencil_renderbuffer);
    return buffer == buffers.end() ? nullptr : &buffer->second.stencil;
}

void OpenGlesHle::record_depth_clear(
    DepthBufferState& depth, const ContextState& context, float value)
{
    GlesDepthClear clear { depth.clear_generation + 1U, value, std::nullopt };
    if (context.enabled_capabilities.contains(gles_abi::scissor_test)) {
        const auto box = context.raster_box(context.scissor_box);
        const std::int64_t x = box[0], y = box[1];
        const auto left = std::clamp<std::int64_t>(x, 0, depth.width);
        const auto bottom = std::clamp<std::int64_t>(y, 0, depth.height);
        const auto right = std::clamp<std::int64_t>(x + box[2], 0, depth.width);
        const auto top = std::clamp<std::int64_t>(y + box[3], 0, depth.height);
        if (left >= right || bottom >= top)
            return;
        if (left != 0 || bottom != 0 || right != depth.width ||
            top != depth.height) {
            clear.scissor = { static_cast<std::int32_t>(left),
                static_cast<std::int32_t>(bottom),
                static_cast<std::int32_t>(right - left),
                static_cast<std::int32_t>(top - bottom) };
        }
    }
    if (!clear.scissor || !depth.clears) {
        depth.clears = std::make_shared<std::vector<GlesDepthClear>>(1, clear);
    } else {
        // A prepared draw retains the clears from its own command boundary.
        // A later clear of the same rectangle supersedes the older record.
        auto clears = depth.clears.use_count() == 1
                          ? depth.clears
                          : std::make_shared<std::vector<GlesDepthClear>>(
                                *depth.clears);
        clears->push_back(clear);
        std::erase_if(*clears, [&](const auto& earlier) {
            return earlier.generation < clear.generation &&
                   earlier.scissor == clear.scissor;
        });
        depth.clears = std::move(clears);
    }
    depth.clear_generation = clear.generation;
}

std::uint32_t OpenGlesHle::ensure_renderbuffer_storage(ContextState& context,
    std::uint32_t name, std::uint32_t width, std::uint32_t height,
    std::uint32_t internal_format, std::uint32_t samples)
try {
    const auto scale = samples ? 2U : 1U;
    if (width > gles_abi::maximum_texture_dimension / scale ||
        height > gles_abi::maximum_texture_dimension / scale)
        return gles_abi::invalid_value;
    auto renderbuffer = context.sharegroup->renderbuffers.find(name);
    if (renderbuffer == context.sharegroup->renderbuffers.end())
        return gles_abi::invalid_operation;
    std::optional<DepthBufferState> depth;
    if (width != 0 && height != 0 &&
        (internal_format == gles_abi::depth_component16 ||
            internal_format == gles_abi::depth_component24 ||
            internal_format == gles_abi::depth24_stencil8)) {
        depth.emplace(width * scale, height * scale);
    }
    if (renderbuffer->second.color_texture == 0U) {
        renderbuffer->second.color_texture = resources_.generate_texture();
        resources_.ensure_texture(renderbuffer->second.color_texture);
    }
    const auto error = resources_.allocate_texture_2d(
        renderbuffer->second.color_texture, 0U, internal_format,
        width * scale, height * scale);
    if (error != gles_abi::no_error)
        return error;
    renderbuffer->second.width = width;
    renderbuffer->second.height = height;
    renderbuffer->second.internal_format = internal_format;
    renderbuffer->second.depth = std::move(depth);
    renderbuffer->second.stencil = { };
    renderbuffer->second.samples = samples;
    renderbuffer->second.display_oriented = samples != 0;
    renderbuffer->second.native_window = 0U;
    renderbuffer->second.pending_drawable_surface = 0U;
    renderbuffer->second.drawable_surface_id.reset();
    // Storage can be allocated by a different context from the one
    // that attached the renderbuffer to its local framebuffer.
    for (auto& [handle, owner] : contexts_) {
        if (owner.sharegroup != context.sharegroup)
            continue;
        for (auto& [framebuffer_name, framebuffer] : owner.framebuffers) {
            for (auto& color : framebuffer.color_attachments)
                if (color.renderbuffer == name)
                    color.texture = renderbuffer->second.color_texture;
        }
    }
    return gles_abi::no_error;
} catch (const std::bad_alloc&) {
    return gles_abi::out_of_memory;
}

std::uint32_t OpenGlesHle::stage_eagl_window_surface(ContextState& context,
    std::uint32_t name, DisplayGeometry pixels, std::uint32_t window,
    std::uint32_t pending_surface)
{
    const auto error = ensure_renderbuffer_storage(
        context, name, pixels.width, pixels.height, gles_abi::bgra_apple);
    auto& buffer = context.sharegroup->renderbuffers.at(name);
    // Preserve QuartzCore's ownership while there is no writable IOSurface.
    // The previously presented IOSurface belongs to the compositor.
    if (error != gles_abi::no_error) {
        resources_.erase_texture(buffer.color_texture);
        buffer.color_texture = 0U;
        buffer.drawable_surface_id.reset();
    }
    buffer.native_window = window;
    buffer.pending_drawable_surface = pending_surface;
    buffer.display_oriented = true;
    return error;
}

void OpenGlesHle::present_eagl_window_async(UserlandHleCall& call,
    const ContextState& context,
    const std::optional<RenderTargetBinding>& binding)
try {
    const auto renderbuffer_name = context.bound_renderbuffer;
    const auto& renderbuffer =
        context.sharegroup->renderbuffers.at(renderbuffer_name);
    const auto window = GuestEaglWindow::open(call, renderbuffer.native_window);
    std::shared_ptr<void> transport;
    if (renderbuffer.drawable_surface_id && binding &&
        binding->backing_identifier == renderbuffer.drawable_surface_id) {
        transport = surface_store_->acquire_transport_lease(
            *renderbuffer.drawable_surface_id);
    }
    if (!window || (renderbuffer.drawable_surface_id && !transport)) {
        call.set_return(0U);
        return;
    }
    // Guest callbacks and host work can yield. Re-resolve the same drawable
    // and buffer before altering the attachment on the guest core.
    const auto live =
        [this, context_id = context.identity, buffer_id = renderbuffer.identity,
            renderbuffer_name, binding, address = window->address(),
            surface_id = renderbuffer.drawable_surface_id,
            pending = renderbuffer.pending_drawable_surface,
            owner = renderer_owner_, transport]() -> ContextState* {
        static_cast<void>(transport);
        if (owner != renderer_owner_ ||
            (surface_id &&
                (!binding_live(*binding) || !native_target_live(*binding))))
            return nullptr;
        const auto found =
            std::ranges::find_if(contexts_, [&](const auto& entry) {
                return entry.second.identity == context_id;
            });
        if (found == contexts_.end())
            return nullptr;
        auto& state = found->second;
        const auto buffer =
            state.sharegroup->renderbuffers.find(renderbuffer_name);
        if (buffer == state.sharegroup->renderbuffers.end() ||
            buffer->second.identity != buffer_id ||
            buffer->second.native_window != address ||
            buffer->second.pending_drawable_surface != pending ||
            buffer->second.drawable_surface_id != surface_id)
            return nullptr;
        return &state;
    };
    const auto rotate = [this, live, renderbuffer_name,
                            address = window->address()](
                            UserlandHleCall& completed, bool presented,
                            std::uint32_t next_surface) {
        const auto finish = [this, live, renderbuffer_name, address, presented,
                                next_surface](UserlandHleCall& ready) {
            auto* current = live();
            if (program_flush_failed_ || !current) {
                ready.set_return(0U);
                return;
            }
            auto& buffer =
                current->sharegroup->renderbuffers.at(renderbuffer_name);
            const auto attached = next_surface != 0U &&
                                  attach_eagl_window_surface(ready, *current,
                                      renderbuffer_name, address, next_surface);
            if (!attached) {
                if (presented) {
                    const DisplayGeometry pixels { buffer.width,
                        buffer.height };
                    static_cast<void>(stage_eagl_window_surface(*current,
                        renderbuffer_name, pixels, address, next_surface));
                } else {
                    buffer.native_window = address;
                    buffer.pending_drawable_surface = next_surface;
                }
            }
            ready.set_return(presented ? 1U : 0U);
        };
        enter_graphics_call(completed, finish);
    };
    if (!renderbuffer.drawable_surface_id) {
        // A skipped frame leaves the last guest composition visible. Acquire
        // a fresh target for the next frame, or retry the buffer already held
        // by QuartzCore when its surface import was temporarily unavailable.
        if (renderbuffer.pending_drawable_surface != 0U) {
            rotate(call, false, renderbuffer.pending_drawable_surface);
        } else {
            window->acquire(call,
                [rotate](UserlandHleCall& acquired, std::uint32_t surface) {
                    rotate(acquired, false, surface);
                });
        }
        return;
    }
    submit_renderer_async(call, binding->key, false, transport,
        [live, rotate, window = *window](
            UserlandHleCall& submitted, bool succeeded) {
            if (!succeeded || !live()) {
                submitted.set_return(0U);
                return;
            }
            window.present(
                submitted, [rotate](UserlandHleCall& completed, bool presented,
                               std::uint32_t next_surface) {
                    if (!presented) {
                        completed.set_return(0U);
                        return;
                    }
                    rotate(completed, true, next_surface);
                });
        });
} catch (...) {
    call.set_return(0U);
}

void OpenGlesHle::complete_drawable_storage(UserlandHleCall& call,
    ResourceIdentity context_id, ResourceIdentity renderbuffer_id,
    std::uint32_t name, DisplayGeometry pixels,
    std::optional<DisplayViewport> viewport, std::uint32_t window,
    std::uint32_t surface, std::uint64_t publication)
{
    const auto retry = [this, context_id, renderbuffer_id, name, pixels,
                           viewport, window, surface,
                           publication](UserlandHleCall& resumed) {
        complete_drawable_storage(resumed, context_id, renderbuffer_id, name,
            pixels, viewport, window, surface, publication);
    };
    // Guest geometry/window queries can yield before this callback. Another
    // thread may have submitted GL work or deleted/replaced either object.
    enter_graphics_call(call, [this, context_id, renderbuffer_id, name, pixels,
                                  viewport, window, surface, publication,
                                  retry](UserlandHleCall& ready) {
        if (program_flush_failed_) {
            ready.set_return(0U);
            return;
        }
        const auto found =
            std::ranges::find_if(contexts_, [&](const auto& entry) {
                return entry.second.identity == context_id;
            });
        if (found == contexts_.end()) {
            ready.set_return(0U);
            return;
        }
        auto& context = found->second;
        const auto buffer = context.sharegroup->renderbuffers.find(name);
        if (buffer != context.sharegroup->renderbuffers.end())
            for (const auto& [key, entry] : pending_program_targets_)
                if (samples_target(entry.binding, buffer->second.color_texture) ||
                    (surface && entry.binding.backing_identifier == surface))
                    return await_program_flush(ready, retry, key);
        if (buffer == context.sharegroup->renderbuffers.end() ||
            buffer->second.identity != renderbuffer_id ||
            (window == 0U && buffer->second.native_window != 0U)) {
            ready.set_return(0U);
            return;
        }
        const auto identifier = core_surface_identifier(ready, surface);
        const auto backing =
            identifier ? surface_store_->find(*identifier) : std::nullopt;
        const auto available_surface =
            publication &&
                    (!backing ||
                        backing->provenance.publication_sequence != publication)
                ? 0U
                : surface;
        const auto attached = available_surface != 0U &&
                              attach_eagl_window_surface(ready, context, name,
                                  window, available_surface);
        auto error = gles_abi::no_error;
        if (!attached) {
            error = window != 0U ? stage_eagl_window_surface(context, name,
                                       pixels, window, available_surface)
                                 : ensure_renderbuffer_storage(context, name,
                                       pixels.width, pixels.height,
                                       gles_abi::bgra_apple);
        }
        if (error == gles_abi::no_error) {
            buffer->second.display_oriented = true;
            buffer->second.drawable_viewport = viewport;
        }
        ready.set_return(error == gles_abi::no_error ? 1U : 0U);
    });
}

void OpenGlesHle::resolve_multisample(UserlandHleCall& call)
{
    if (program_flush_failed_)
        return;
    auto* context = current_context(call);
    if (!context || !context->read_framebuffer)
        return set_gl_error(call, gles_abi::invalid_operation);
    const auto read = context->read_framebuffer;
    const auto draw = context->bound_framebuffer;
    const auto* input = framebuffer_level(*context, read);
    const auto* output = framebuffer_level(*context, draw);
    if (!input || (draw && !output))
        return set_gl_error(call, gles_abi::invalid_framebuffer_operation);
    if (!context->framebuffer_samples(read) || context->framebuffer_samples(draw))
        return set_gl_error(call, gles_abi::invalid_operation);
    const auto source = resolve_render_target(call, *context, false, read);
    const auto target = resolve_render_target(call, *context, true);
    if (!source || !source->host_surface || !target || !target->host_surface)
        return set_gl_error(call, gles_abi::invalid_operation);
    const auto width = target->host_surface->descriptor().width;
    const auto height = target->host_surface->descriptor().height;
    if (input->width != width * 2 || input->height != height * 2)
        return set_gl_error(call, gles_abi::invalid_operation);
    HostRectangle rectangle { 0, 0, width, height };
    if (context->enabled_capabilities.contains(gles_abi::scissor_test)) {
        const auto& box = context->scissor_box;
        const std::int64_t x = box[0], y = box[1];
        const auto left = std::clamp<std::int64_t>(x, 0, width);
        const auto right = std::clamp<std::int64_t>(x + box[2], 0, width);
        const auto bottom = std::clamp<std::int64_t>(y, 0, height);
        const auto top = std::clamp<std::int64_t>(y + box[3], 0, height);
        if (left >= right || bottom >= top)
            return;
        rectangle = { static_cast<std::int32_t>(left),
            static_cast<std::int32_t>(target->inverted_vertical ? bottom : height - top),
            static_cast<std::uint32_t>(right - left),
            static_cast<std::uint32_t>(top - bottom) };
    }
    write_native_async(call, *target, rectangle, 0, &*source);
}

void OpenGlesHle::set_bind_renderbuffer(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    if (call.argument(0) != gles_abi::renderbuffer) {
        set_gl_error(call.processor, gles_abi::invalid_enum);
        return;
    }
    const auto name = call.argument(1);
    if (name != 0U && !context->sharegroup->renderbuffers.contains(name)) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    if (name)
        context->sharegroup->renderbuffers.at(name).created = true;
    context->bound_renderbuffer = name;
}

void OpenGlesHle::set_bind_framebuffer(const StateCall& call)
{
    auto* context = call.context;
    if (context == nullptr) {
        set_gl_error(call.processor, gles_abi::invalid_operation);
        return;
    }
    if (!framebuffer_target(call.argument(0))) {
        set_gl_error(call.processor, gles_abi::invalid_enum);
        return;
    }
    const auto name = call.argument(1);
    if (name != 0U)
        context->framebuffers[name].created = true;
    if (call.argument(0) != gles_abi::read_framebuffer_apple)
        context->bound_framebuffer = name;
    if (call.argument(0) != gles_abi::draw_framebuffer_apple)
        context->read_framebuffer = name;
}

void OpenGlesHle::framebuffer_texture(UserlandHleCall& call)
{
    auto* context = current_context(call);
    if (!context)
        return set_gl_error(call, gles_abi::invalid_operation);
    const bool layered = call.symbol() == "_glFramebufferTextureLayer";
    const bool volume = call.symbol() == "_glFramebufferTexture3D";
    const auto target = call.argument(0), attachment = call.argument(1);
    const auto name = call.argument(layered ? 2U : 3U);
    const auto found = texture_names_.find(name);
    const auto texture = found == texture_names_.end() ? 0U : found->second;
    const auto* object = resources_.texture(texture);
    const auto image =
        layered ? (object ? object->target : 0U) : call.argument(2);
    const auto level = call.argument(layered ? 3U : 4U);
    const auto layer = layered  ? call.argument(4)
                       : volume ? call.argument(5)
                                : 0U;
    const bool cube = image >= gles_abi::cube_positive_x &&
                      image <= gles_abi::cube_negative_z;
    if (!framebuffer_target(target) ||
        (attachment - gles_abi::color_attachment0 >=
                gles_abi::draw_buffer_count &&
            attachment != gles_abi::depth_stencil_attachment &&
            attachment != gles_abi::depth_attachment &&
            attachment != gles_abi::stencil_attachment) ||
        (!layered && (volume ? image != 0x806fU
                             : !cube && image != gles_abi::texture_2d &&
                                   image != gles_abi::texture_rectangle_apple)))
        return set_gl_error(call, gles_abi::invalid_enum);
    const auto maximum =
        volume || image == gles_abi::texture_3d
            ? gles_abi::maximum_3d_size
            : open_gles_guest_capabilities(context->guest_capabilities)
                  .maximum_texture_dimension;
    if (level >= static_cast<std::uint32_t>(std::bit_width(maximum)) ||
        (image == gles_abi::texture_rectangle_apple && level) ||
        layer >= (image == gles_abi::texture_2d_array
                         ? gles_abi::maximum_array_layers
                         : maximum >> level))
        return set_gl_error(call, gles_abi::invalid_value);
    const auto bound = context->framebuffer_binding(target);
    if (!bound ||
        (name && (!object ||
                     (layered && image != gles_abi::texture_3d &&
                         image != gles_abi::texture_2d_array) ||
                     (object->target &&
                         object->target !=
                             (cube ? gles_abi::texture_cube_map : image)))))
        return set_gl_error(call, gles_abi::invalid_operation);
    using Attachment = ContextState::FramebufferState::Attachment;
    context->framebuffers.at(bound).attach(attachment,
        name ? Attachment { texture, image, level, layer } : Attachment { });
}

void OpenGlesHle::renderbuffer_storage(UserlandHleCall& call)
{
    if (program_flush_failed_)
        return;
    auto* context = current_context(call);
    const bool multisample =
        call.symbol().starts_with("_glRenderbufferStorageMultisample");
    const auto samples = multisample ? call.argument(1) : 0U;
    const auto format = call.argument(multisample ? 2 : 1);
    const auto width = call.argument(multisample ? 3 : 2);
    const auto height = call.argument(multisample ? 4 : 3);
    if (context == nullptr) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    if (call.argument(0) != gles_abi::renderbuffer) {
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    if (samples > 4)
        return set_gl_error(call, gles_abi::invalid_value);
    const auto error = ensure_renderbuffer_storage(*context,
        context->bound_renderbuffer, width, height, format, samples ? 4U : 0U);
    if (error != gles_abi::no_error)
        set_gl_error(call, error);
}

void OpenGlesHle::register_framebuffers(UserlandHleRegistry& registry)
{
    const auto add = [&](std::string_view name,
                         UserlandHleRegistry::Handler handler) {
        registry.register_function(std::string { opengles_image },
            std::string { name }, std::move(handler));
    };
    const auto generate_framebuffers = [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        const auto count = static_cast<std::int32_t>(call.argument(0));
        const auto output = call.argument(1);
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        if (count < 0 || (count != 0 && output == 0U)) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        for (std::int32_t index = 0; index < count; ++index) {
            const auto name = available_name(context->framebuffers);
            if (name == 0U) {
                set_gl_error(call, gles_abi::out_of_memory);
                return;
            }
            context->framebuffers.try_emplace(name);
            if (!call.memory().write32(
                    output + static_cast<std::uint32_t>(index) * 4U, name)) {
                context->framebuffers.erase(name);
                set_gl_error(call, gles_abi::invalid_value);
                return;
            }
        }
    };
    add("_glGenFramebuffers", generate_framebuffers);
    add("_glGenFramebuffersOES", generate_framebuffers);
    const auto is_framebuffer = [this](UserlandHleCall& call) {
        const auto* context = current_context(call);
        const auto name = call.argument(0);
        call.set_return(context && name && context->framebuffers.contains(name) &&
                        context->framebuffers.at(name).created);
    };
    add("_glIsFramebuffer", is_framebuffer);
    add("_glIsFramebufferOES", is_framebuffer);
    const auto bind_framebuffer = setter(&OpenGlesHle::set_bind_framebuffer);
    registry.register_state_function(std::string { opengles_image },
        "_glBindFramebuffer", bind_framebuffer, UserlandHleRegistry::StateAbi::ContextFirst);
    registry.register_state_function(std::string { opengles_image },
        "_glBindFramebufferOES", bind_framebuffer, UserlandHleRegistry::StateAbi::ContextFirst);
    const auto framebuffer_texture_2d = [this](UserlandHleCall& call) {
        framebuffer_texture(call);
    };
    add("_glFramebufferTexture2D", framebuffer_texture_2d);
    add("_glFramebufferTexture2DOES", framebuffer_texture_2d);
    const auto check_framebuffer_status = [this](UserlandHleCall& call) {
        const auto* context = current_context(call);
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            call.set_return(0U);
            return;
        }
        if (!framebuffer_target(call.argument(0))) {
            set_gl_error(call, gles_abi::invalid_enum);
            call.set_return(0U);
            return;
        }
        if (context->framebuffer_binding(call.argument(0)) == 0U) {
            call.set_return(gles_abi::framebuffer_complete);
            return;
        }
        const auto name = context->framebuffer_binding(call.argument(0));
        const auto& fb = context->framebuffer_state(name);
        if (!fb.depth_renderbuffer && !fb.stencil_renderbuffer &&
            !fb.depth_texture.texture && !fb.stencil_texture.texture &&
            std::ranges::none_of(fb.color_attachments, [](const auto& color) {
                return color.texture || color.renderbuffer;
            })) {
            call.set_return(gl_framebuffer_incomplete_missing_attachment);
            return;
        }
        if (!context->matching_samples(name)) {
            call.set_return(gles_abi::framebuffer_incomplete_multisample_apple);
            return;
        }
        const auto complete = framebuffer_complete(*context, name);
        call.set_return(complete ? gles_abi::framebuffer_complete
                                 : gles_abi::framebuffer_incomplete_attachment);
    };
    add("_glCheckFramebufferStatus", check_framebuffer_status);
    add("_glCheckFramebufferStatusOES", check_framebuffer_status);
    const auto get_framebuffer_attachment = [this](UserlandHleCall& call) {
        const auto* context = current_context(call);
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        if (!framebuffer_target(call.argument(0))) {
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        const auto framebuffer =
            context->framebuffers.find(context->framebuffer_binding(call.argument(0)));
        if (framebuffer == context->framebuffers.end()) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        const auto& state = framebuffer->second;
        std::uint32_t renderbuffer { };
        std::uint32_t texture { };
        ContextState::FramebufferState::Attachment image;
        const auto index = call.argument(1) - gles_abi::color_attachment0;
        if (index < state.color_attachments.size()) {
            image = state.color_attachments[index];
            renderbuffer = image.renderbuffer;
            if (!renderbuffer)
                texture = guest_texture_name(image.texture);
        } else
            switch (call.argument(1)) {
            case gles_abi::depth_stencil_attachment:
                if (state.depth_renderbuffer != state.stencil_renderbuffer ||
                    state.depth_texture != state.stencil_texture)
                    return set_gl_error(call, gles_abi::invalid_operation);
                [[fallthrough]];
            case gles_abi::depth_attachment:
                renderbuffer = state.depth_renderbuffer;
                image = state.depth_texture;
                texture = guest_texture_name(image.texture);
                break;
            case gles_abi::stencil_attachment:
                renderbuffer = state.stencil_renderbuffer;
                image = state.stencil_texture;
                texture = guest_texture_name(image.texture);
                break;
            default:
                set_gl_error(call, gles_abi::invalid_enum);
                return;
            }
        std::uint32_t value { };
        switch (call.argument(2)) {
        case gl_framebuffer_attachment_object_type:
            value = renderbuffer ? gles_abi::renderbuffer
                                 : texture ? gles_abi::texture_source : 0U;
            break;
        case gl_framebuffer_attachment_object_name:
            value = renderbuffer ? renderbuffer : texture;
            if (value == 0U) {
                set_gl_error(call, gles_abi::invalid_enum);
                return;
            }
            break;
        case gl_framebuffer_attachment_texture_level:
        case gl_framebuffer_attachment_texture_cube_map_face:
        case 0x8cd4U: // TEXTURE_LAYER
            if (texture == 0U) {
                set_gl_error(call, gles_abi::invalid_enum);
                return;
            }
            if (call.argument(2) == gl_framebuffer_attachment_texture_level)
                value = image.level;
            else if (call.argument(2) == 0x8cd4U)
                value = image.layer;
            else if (image.target >= gles_abi::cube_positive_x &&
                     image.target <= gles_abi::cube_negative_z)
                value = image.target;
            break;
        default:
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        if (call.argument(3) == 0U ||
            !call.memory().write32(call.argument(3), value))
            set_gl_error(call, gles_abi::invalid_value);
    };
    add("_glGetFramebufferAttachmentParameteriv", get_framebuffer_attachment);
    add("_glGetFramebufferAttachmentParameterivOES", get_framebuffer_attachment);
    const auto delete_framebuffers = [this](UserlandHleCall& call) {
        if (program_flush_failed_)
            return;
        auto* context = current_context(call);
        const auto count = static_cast<std::int32_t>(call.argument(0));
        const auto input = call.argument(1);
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        if (count < 0 || (count != 0 && input == 0U)) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        for (std::int32_t index = 0; index < count; ++index) {
            const auto name = call.memory().read32(
                input + static_cast<std::uint32_t>(index) * 4U);
            if (!name) {
                set_gl_error(call, gles_abi::invalid_value);
                return;
            }
            context->object_labels.erase({ gles_abi::framebuffer, *name });
            context->framebuffers.erase(*name);
            if (context->bound_framebuffer == *name)
                context->bound_framebuffer = 0U;
            if (context->read_framebuffer == *name)
                context->read_framebuffer = 0U;
        }
    };
    add("_glDeleteFramebuffers", delete_framebuffers);
    add("_glDeleteFramebuffersOES", delete_framebuffers);
    const auto generate_renderbuffers = [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        const auto count = static_cast<std::int32_t>(call.argument(0));
        const auto output = call.argument(1);
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        if (count < 0 || (count != 0 && output == 0U)) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        for (std::int32_t index = 0; index < count; ++index) {
            const auto name =
                available_name(context->sharegroup->renderbuffers);
            if (name == 0U) {
                set_gl_error(call, gles_abi::out_of_memory);
                return;
            }
            context->sharegroup->renderbuffers.try_emplace(name);
            if (!call.memory().write32(
                    output + static_cast<std::uint32_t>(index) * 4U, name)) {
                context->sharegroup->renderbuffers.erase(name);
                set_gl_error(call, gles_abi::invalid_value);
                return;
            }
        }
    };
    add("_glGenRenderbuffers", generate_renderbuffers);
    add("_glGenRenderbuffersOES", generate_renderbuffers);
    const auto is_renderbuffer = [this](UserlandHleCall& call) {
        const auto* context = current_context(call);
        const auto name = call.argument(0);
        call.set_return(context && name &&
                        context->sharegroup->renderbuffers.contains(name) &&
                        context->sharegroup->renderbuffers.at(name).created);
    };
    add("_glIsRenderbuffer", is_renderbuffer);
    add("_glIsRenderbufferOES", is_renderbuffer);
    const auto bind_renderbuffer = setter(&OpenGlesHle::set_bind_renderbuffer);
    registry.register_state_function(std::string { opengles_image },
        "_glBindRenderbuffer", bind_renderbuffer, UserlandHleRegistry::StateAbi::ContextFirst);
    registry.register_state_function(std::string { opengles_image },
        "_glBindRenderbufferOES", bind_renderbuffer, UserlandHleRegistry::StateAbi::ContextFirst);
    const auto storage = [this](UserlandHleCall& call) {
        renderbuffer_storage(call);
    };
    add("_glRenderbufferStorage", storage);
    add("_glRenderbufferStorageOES", storage);
    add("_glRenderbufferStorageMultisampleAPPLE", storage);
    add("_glResolveMultisampleFramebufferAPPLE",
        [this](UserlandHleCall& call) { resolve_multisample(call); });
    const auto framebuffer_renderbuffer = [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        const auto target = call.argument(0);
        const auto attachment = call.argument(1);
        const auto renderbuffer_target = call.argument(2);
        const auto name = call.argument(3);
        if (!framebuffer_target(target) ||
            (attachment - gles_abi::color_attachment0 >=
                    gles_abi::draw_buffer_count &&
                attachment != gles_abi::depth_stencil_attachment &&
                attachment != gles_abi::depth_attachment &&
                attachment != gles_abi::stencil_attachment) ||
            (name != 0U && renderbuffer_target != gles_abi::renderbuffer)) {
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        if (context->framebuffer_binding(call.argument(0)) == 0U) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        auto framebuffer =
            context->framebuffers.find(context->framebuffer_binding(call.argument(0)));
        if (framebuffer == context->framebuffers.end()) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        if (name && (!context->sharegroup->renderbuffers.contains(name) ||
                        !context->sharegroup->renderbuffers.at(name).created)) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        ContextState::FramebufferState::Attachment image;
        if (name) {
            image.renderbuffer = name;
            image.texture =
                context->sharegroup->renderbuffers.at(name).color_texture;
            image.target = gles_abi::renderbuffer;
        }
        framebuffer->second.attach(attachment, image);
    };
    add("_glFramebufferRenderbuffer", framebuffer_renderbuffer);
    add("_glFramebufferRenderbufferOES", framebuffer_renderbuffer);
    const auto get_renderbuffer_parameter = [this](UserlandHleCall& call) {
        auto* context = current_context(call);
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        const auto target = call.argument(0);
        const auto parameter = call.argument(1);
        const auto output = call.argument(2);
        const auto renderbuffer = context->sharegroup->renderbuffers.find(
            context->bound_renderbuffer);
        if (target != gles_abi::renderbuffer ||
            renderbuffer == context->sharegroup->renderbuffers.end() ||
            output == 0U) {
            set_gl_error(call, target != gles_abi::renderbuffer
                                   ? gles_abi::invalid_enum
                                   : gles_abi::invalid_operation);
            return;
        }
        std::uint32_t value { };
        switch (parameter) {
        case gles_abi::renderbuffer_samples_apple:
            value = renderbuffer->second.samples;
            break;
        case 0x8d50U:
        case 0x8d51U:
        case 0x8d52U:
        case 0x8d53U:
        case 0x8d54U:
        case 0x8d55U:
            value = GlesResourceStore::component_bits(
                renderbuffer->second.internal_format)[parameter - 0x8d50U];
            break;
        case gl_renderbuffer_width:
            value = renderbuffer->second.width;
            break;
        case gl_renderbuffer_height:
            value = renderbuffer->second.height;
            break;
        case gl_renderbuffer_internal_format:
        case gl_renderbuffer_color_format:
            value = renderbuffer->second.internal_format;
            break;
        default:
            set_gl_error(call, gles_abi::invalid_enum);
            return;
        }
        if (!call.memory().write32(output, value))
            set_gl_error(call, gles_abi::invalid_value);
    };
    add("_glGetRenderbufferParameteriv", get_renderbuffer_parameter);
    add("_glGetRenderbufferParameterivOES", get_renderbuffer_parameter);
    const auto delete_renderbuffers = [this](UserlandHleCall& call) {
        if (program_flush_failed_)
            return;
        auto* context = current_context(call);
        const auto count = static_cast<std::int32_t>(call.argument(0));
        const auto input = call.argument(1);
        if (context == nullptr) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        if (count < 0 || (count != 0 && input == 0U)) {
            set_gl_error(call, gles_abi::invalid_value);
            return;
        }
        std::vector<GuestEaglWindow> windows;
        for (std::int32_t index = 0; index < count; ++index) {
            const auto name = call.memory().read32(
                input + static_cast<std::uint32_t>(index) * 4U);
            if (!name) {
                set_gl_error(call, gles_abi::invalid_value);
                return;
            }
            const auto renderbuffer =
                context->sharegroup->renderbuffers.find(*name);
            if (renderbuffer == context->sharegroup->renderbuffers.end())
                continue;
            // Storage belongs to the sharegroup. No context may retain a
            // binding to the erased entry or alias a later reuse of its name.
            for (auto& [id, owner] : contexts_) {
                static_cast<void>(id);
                if (owner.sharegroup != context->sharegroup)
                    continue;
                if (owner.bound_renderbuffer == *name)
                    owner.bound_renderbuffer = 0;
                owner.object_labels.erase({ gles_abi::renderbuffer, *name });
                for (auto& [fb_name, framebuffer] : owner.framebuffers) {
                    static_cast<void>(fb_name);
                    if (framebuffer.depth_renderbuffer == *name)
                        framebuffer.depth_renderbuffer = 0;
                    if (framebuffer.stencil_renderbuffer == *name)
                        framebuffer.stencil_renderbuffer = 0;
                    for (auto& color : framebuffer.color_attachments)
                        if (color.renderbuffer == *name)
                            color = { };
                }
            }
            if (const auto window = GuestEaglWindow::open(
                    call, renderbuffer->second.native_window))
                windows.push_back(*window);
            if (renderbuffer->second.color_texture != 0U)
                resources_.erase_texture(renderbuffer->second.color_texture);
            context->sharegroup->renderbuffers.erase(renderbuffer);
        }
        // QuartzCore owns the drawable allocation. Release its outstanding
        // surface before a deleted name is reused for a new drawable.
        if (!windows.empty())
            std::make_shared<DrawableWindowRelease>(std::move(windows))
                ->run(call);
    };
    add("_glDeleteRenderbuffers", delete_renderbuffers);
    add("_glDeleteRenderbuffersOES", delete_renderbuffers);
}

} // namespace ilemu
