// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/userland_hle.hpp"
#include "graphics/gles_prepared_textures.hpp"
#include "graphics/gles_primitive_assembler.hpp"
#include "graphics/surface_store.hpp"
#include "foundation/cpu.hpp"
#include "kernel/opengles_hle.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <utility>

namespace ilemu {
struct OpenGlesHle::TextureTargetInput {
    ResourceIdentity context;
    std::uint64_t owner, revision;
    std::uint32_t texture, level;
    bool texture_access { };
    std::shared_ptr<HostSurface> surface;
    std::shared_ptr<GlesPreparedTextures> pixels;
    std::shared_ptr<void> credit;
    std::size_t bytes;
    std::shared_ptr<GlesWorkResult> result;
};

bool OpenGlesHle::prepare_texture_target(
    UserlandHleCall& call, const GraphicsHandler& handler)
{
    const auto symbol = call.symbol();
    const auto copy = symbol == "_glCopyTexImage2D" ||
                      symbol == "_glCopyTexSubImage2D" ||
                      symbol == "_glCopyTexSubImage3D";
    const bool levels = symbol == "_glCopyTextureLevelsAPPLE";
    const auto texture_access =
        levels || symbol == "_glGetTexImage" || symbol == "_glTexSubImage3D" ||
        symbol == "_glCompressedTexSubImage3D" ||
        symbol == "_glTexSubImage2D" ||
        symbol == "_glCompressedTexSubImage2D" ||
        symbol == "_glCopyTexSubImage2D" || symbol == "_glCopyTexSubImage3D";
    if (!copy && !texture_access && symbol != "_glClear" &&
        symbol != "_glDrawArrays" && symbol != "_glDrawElements" &&
        !is_draw_texture(symbol) && !es3_draw(symbol) &&
        !es3_framebuffer_access(symbol) &&
        symbol != "_glResolveMultisampleFramebufferAPPLE")
        return false;
    if (symbol == "_glDrawArrays" || symbol == "_glDrawElements") {
        const auto count = static_cast<std::int32_t>(
            call.argument(symbol == "_glDrawArrays" ? 2U : 1U));
        if (count <= 0 ||
            static_cast<std::uint32_t>(count) <
                GlesPrimitiveAssembler::minimum_vertex_count(
                    call.argument(0)) ||
            (symbol == "_glDrawArrays" &&
                static_cast<std::int32_t>(call.argument(1)) < 0))
            return false;
    }
    if (symbol == "_glClear" &&
        ((call.argument(0) & gles_abi::color_buffer_bit) == 0U ||
            (call.argument(0) &
                ~(gles_abi::color_buffer_bit | gles_abi::depth_buffer_bit |
                    gles_abi::stencil_buffer_bit)) != 0U))
        return false;
    auto* context = current_context(call);
    if (!context)
        return false;
    const auto await_access = [&](const std::shared_ptr<HostSurface>& surface) {
        auto dependency = surface ? surface->writer() : nullptr;
        if (dependency && dependency->ready() && !dependency->succeeded()) {
            set_gl_error(call, gles_abi::invalid_operation);
            return true;
        }
        if (!dependency || dependency->ready()) {
            dependency = surface ? surface->reader() : nullptr;
            if (!dependency || dependency->ready())
                return false;
            // The first fused draw reads the canonical image into its EGL
            // attachment. Subsequent draws and resident clears use that
            // same FIFO. Keep waiting for all other readers and every writer.
            if (program_renderer_ && pending_program_targets_.contains(surface->key()) &&
                (symbol == "_glDrawElements" || symbol == "_glDrawArrays" ||
                    (symbol == "_glClear" && resident_clear(call, *context, surface->key()))) &&
                program_renderer_->owns_target_read(surface->key(), *dependency))
                return false;
        }
        const auto lease = program_wait(call);
        call.suspend_for_host([dependency] { return dependency->ready(); },
            [this, lease, handler = handler.retain()](UserlandHleCall& resumed) {
                lease->consume();
                await_graphics_call(resumed, handler);
            }, dependency->ticket());
        return true;
    };
    if (copy || symbol == "_glBlitFramebuffer") {
        const auto* source = framebuffer_level(*context,
            context->read_framebuffer,
            context->framebuffer_state(context->read_framebuffer).read_buffer -
                gles_abi::color_attachment0);
        const auto* pixmap =
            !context->read_framebuffer ? current_pixmap_surface(call) : nullptr;
        if ((source && await_access(source->host_surface)) ||
            (pixmap && pixmap->backing_identifier &&
                await_access(
                    surface_store_->host_surface(*pixmap->backing_identifier))))
            return true;
        if (copy && !texture_access)
            return false;
    }
    std::uint32_t name = 0, image_level = 0;
    if (texture_access) {
        if (levels) {
            const auto source = texture_names_.find(call.argument(1));
            if (source == texture_names_.end())
                return false;
            name = source->second;
            image_level = call.argument(2);
        } else {
            const auto selected = texture_image(
                call, *context, static_cast<std::int32_t>(call.argument(1)));
            if (!selected)
                return true;
            name = selected->first;
            image_level = selected->second;
        }
        if (!image_level) {
            const auto error = resources_.refresh_surface_texture(
                call.memory(), name, *surface_store_);
            if (error) {
                set_gl_error(call, error);
                return true;
            }
        }
    } else {
        if (!context->bound_framebuffer) {
            const auto* pixmap = current_pixmap_surface(call);
            return pixmap && pixmap->backing_identifier &&
                   await_access(surface_store_->host_surface(
                       *pixmap->backing_identifier));
        }
        const auto framebuffer =
            context->framebuffers.find(context->bound_framebuffer);
        if (framebuffer == context->framebuffers.end())
            return false;
        const auto& fb = framebuffer->second;
        const auto index =
            symbol.starts_with("_glClearBuffer") ? call.argument(1) : 0U;
        if (index >= fb.color_attachments.size())
            return false;
        const auto* selected = &fb.color_attachments[index];
        if (es3_framebuffer_access(symbol) || symbol == "_glClear" ||
            es3_draw(symbol) || symbol == "_glDrawArrays" ||
            symbol == "_glDrawElements") {
            // Visit every enabled destination. A capture restarts preparation
            // after publishing the CPU shadow, including fork-shared targets.
            for (auto i = 0U; i < fb.draw_buffers.size(); ++i) {
                if (!fb.draw_buffers[i] ||
                    (symbol.starts_with("_glClearBuffer") && i != index))
                    continue;
                const auto* image =
                    framebuffer_level(*context, context->bound_framebuffer, i);
                if (!image)
                    continue;
                const auto surface =
                    image->surface_id
                        ? surface_store_->host_surface(*image->surface_id)
                        : image->host_surface;
                if (await_access(surface))
                    return true;
                const auto& color = fb.color_attachments[i];
                if (surface && !image->surface_id &&
                    resources_.needs_texture_render_target(
                        color.texture, color.image_level(), true) &&
                    image->argb_generation != surface->pixel_generation()) {
                    selected = &color;
                    break;
                }
            }
        }
        name = selected->texture;
        image_level = selected->image_level();
    }
    const auto* texture = std::as_const(resources_).texture(name);
    if (!texture)
        return false;
    // A single prepared texture captures all stale slices. Order every
    // surface before queuing that capture, including nonzero faces and mips.
    if (texture_access) {
        for (const auto& [key, slice] : texture->levels) {
            const auto& surface = slice.host_surface;
            if (!surface)
                continue;
            if (await_access(surface))
                return true;
            if ((slice.native_lifetime || slice.surface_id) &&
                (slice.argb_generation != surface->pixel_generation() ||
                    slice.pixel_count() !=
                        static_cast<std::size_t>(slice.width) * slice.height))
                image_level = key;
        }
    }
    const auto level = texture->levels.find(image_level);
    if (level == texture->levels.end())
        return false;
    const auto& image = level->second;
    if (image.surface_id && !texture_access)
        return await_access(surface_store_->host_surface(*image.surface_id));
    if (texture_access && await_access(image.host_surface))
        return true;
    if (!image.host_surface || (!image.native_lifetime && !image.surface_id))
        return false;
    // A resident single-output clear uses EGL, including masked clears.
    // The boundary selector already drained incompatible targets.
    if (symbol == "_glClear" && pending_program_targets_.contains(image.host_surface->key()))
        return false;
    const auto cpu_clear =
        symbol == "_glClear" &&
        (!renderer_->accelerated() || !command_encoder_ ||
            !std::all_of(context->color_mask.begin(), context->color_mask.end(),
                [](bool enabled) { return enabled; }));
    if (!texture_access && !cpu_clear &&
        !resources_.needs_texture_render_target(name, image_level, true))
        return false;
    if (image.argb_generation == image.host_surface->pixel_generation() &&
        image.pixel_count() ==
            static_cast<std::size_t>(image.width) * image.height)
        return false;
    const auto fail = [&](std::uint32_t error) {
        if (sync_lease_ && sync_lease_->owner == draw_issuer(call) &&
            !sync_lease_->consumed)
            sync_lease_->cancelled = true;
        set_gl_error(call, error);
    };
    try {
        constexpr std::size_t limit = 64U * 1024U * 1024U;
        const std::array names { name };
        const auto bytes =
            sizeof(TextureTargetInput) + sizeof(GlesPreparedTextures) +
            GlesPreparedTextures::payload_bytes(resources_, names,
                limit - sizeof(TextureTargetInput) -
                    sizeof(GlesPreparedTextures));
        auto credit = reserve_gles_host_preparation(bytes);
        if (!credit) {
            const auto lease = program_wait(call);
            call.suspend_for_host(
                [bytes] { return gles_host_preparation_capacity(bytes); },
                [this, lease, handler = handler.retain()](UserlandHleCall& resumed) {
                    lease->consume();
                    await_graphics_call(resumed, handler);
                });
            return true;
        }
        auto pending = std::make_shared<TextureTargetInput>();
        pending->context = context->identity;
        pending->owner = renderer_owner_;
        pending->texture = name;
        pending->level = image_level;
        pending->texture_access = texture_access;
        pending->revision = image.revision;
        pending->surface = image.host_surface;
        pending->bytes = bytes;
        pending->credit = std::move(credit);
        pending->pixels = std::make_shared<GlesPreparedTextures>(
            resources_, names, *surface_store_);
        await_texture_target(call, std::move(pending), handler.retain());
    } catch (const std::bad_alloc&) {
        fail(gles_abi::out_of_memory);
    } catch (const std::length_error&) {
        fail(gles_abi::out_of_memory);
    } catch (const std::invalid_argument&) {
        fail(gles_abi::invalid_operation);
    }
    return true;
}

void OpenGlesHle::await_texture_target(UserlandHleCall& call,
    std::shared_ptr<TextureTargetInput> pending,
    UserlandHleRegistry::Handler handler)
{
    const auto lease = program_wait(call);
    try {
        if (!pending->result)
            pending->result = enqueue_gles_host_work(
                0,
                [pixels = pending->pixels, credit = pending->credit,
                    renderer = renderer_](
                    DisplayFrame&) { return pixels->capture(renderer); },
                pending->bytes);
    } catch (const std::bad_alloc&) {
        lease->consume();
        set_gl_error(call, gles_abi::out_of_memory);
        return;
    } catch (const std::exception&) {
        lease->consume();
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    if (!pending->result) {
        call.suspend_for_host(
            [bytes = pending->bytes] {
                return gles_host_work_capacity(0, bytes);
            },
            [this, pending, handler](UserlandHleCall& resumed) {
                await_texture_target(resumed, pending, handler);
            });
        return;
    }
    lease->result = pending->result;
    call.suspend_for_host([result = pending->result] { return result->ready(); },
        [this, pending, lease, handler](UserlandHleCall& resumed) {
            const auto* context = current_context(resumed);
            const auto* texture = std::as_const(resources_).texture(pending->texture);
            const GlesResourceStore::TextureLevel* image = nullptr;
            if (texture) {
                const auto level = texture->levels.find(pending->level);
                if (level != texture->levels.end())
                    image = &level->second;
            }
            bool attached = pending->texture_access;
            if (context && !attached) {
                const auto framebuffer =
                    context->framebuffers.find(context->bound_framebuffer);
                attached =
                    framebuffer != context->framebuffers.end() &&
                    std::ranges::any_of(framebuffer->second.color_attachments,
                        [&](const auto& color) {
                            return color.texture == pending->texture &&
                                   color.image_level() == pending->level;
                        });
            }
            if (!attached || !pending->result->succeeded() ||
                renderer_owner_ != pending->owner || !context ||
                context->identity != pending->context || !image ||
                image->revision != pending->revision ||
                image->host_surface != pending->surface) {
                lease->consume();
                set_gl_error(resumed, gles_abi::invalid_operation);
                return;
            }
            try {
                pending->pixels->complete(resources_);
                // Drop temporary reader ownership before deciding whether the
                // logical target is still shared with another fork or job.
                pending->pixels.reset();
                pending->credit.reset();
                lease->consume();
            } catch (const std::bad_alloc&) {
                lease->consume();
                set_gl_error(resumed, gles_abi::out_of_memory);
                return;
            } catch (...) {
                lease->consume();
                set_gl_error(resumed, gles_abi::invalid_operation);
                return;
            }
            await_graphics_call(resumed, handler);
        },
        pending->result->ticket());
}
} // namespace ilemu
