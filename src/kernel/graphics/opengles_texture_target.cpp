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

namespace ilemu {
struct OpenGlesHle::TextureTargetInput {
    ResourceIdentity context;
    std::uint64_t owner, revision;
    std::uint32_t texture;
    std::shared_ptr<HostSurface> surface;
    std::shared_ptr<GlesPreparedTextures> pixels;
    std::optional<GlesResourceStore::TextureLevel> candidate;
    std::shared_ptr<GlesTextureTarget> source_lifetime;
    std::uint64_t source_gpu { };
    std::uint32_t mipmap_target { }, base_level { };
    std::shared_ptr<void> credit;
    std::size_t bytes;
    bool cpu_retry { };
    std::shared_ptr<GlesWorkResult> result;
};

bool OpenGlesHle::prepare_texture_target(
    UserlandHleCall& call, const GraphicsHandler& handler, bool allow_clone)
{
    const auto symbol = call.symbol();
    const bool mipmap = symbol == "_glGenerateMipmap" || symbol == "_glGenerateMipmapOES";
    if (!mipmap && symbol != "_glClear" && symbol != "_glDrawArrays" &&
        symbol != "_glDrawElements" &&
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
    const auto* context = current_context(call);
    if (!context)
        return false;
    const auto await_access = [&](const std::shared_ptr<HostSurface>& surface) {
        auto dependency = surface ? surface->writer() : nullptr;
        if (dependency && dependency->ready() && !dependency->succeeded() &&
            !(symbol == "_glClear" && complete_color_clear(*context, call.argument(0),
                surface->descriptor().width, surface->descriptor().height))) {
            set_gl_error(call, gles_abi::invalid_operation);
            return true;
        }
        if (!dependency || dependency->ready())
            dependency = surface ? surface->reader() : nullptr;
        if (!dependency || dependency->ready())
            return false;
        const auto lease = program_wait(call);
        call.suspend_for_host([dependency] { return dependency->ready(); },
            [this, lease, handler = handler.retain()](UserlandHleCall& resumed) {
                lease->consume();
                await_graphics_call(resumed, handler);
            }, dependency->sequence());
        return true;
    };
    std::uint32_t name = 0, base_level = 0;
    const auto target = mipmap ? call.argument(0) : 0U;
    if (mipmap) {
        if (target != gles_abi::texture_2d && target != gles_abi::texture_cube_map &&
            target != gles_abi::texture_rectangle_apple)
            return false;
        // Mipmap generation reads the active binding, independent of the FBO.
        const auto& unit = context->texture_units[context->active_texture_unit];
        const bool cube = target == gles_abi::texture_cube_map;
        name = cube ? context->texture_cube(unit)
            : target == gles_abi::texture_rectangle_apple ? unit.bound_texture_rectangle
                                                         : context->texture_2d(unit);
        const auto* texture = resources_.texture(name);
        if (!texture)
            return false;
        bool stale = false;
        for (auto face = 0U; face < (cube ? 6U : 1U); ++face) {
            const auto level = texture->levels.find(face * gles_abi::cube_face_stride);
            if (level == texture->levels.end())
                return false;
            const auto& image = level->second;
            if (image.publication_failed) {
                set_gl_error(call, gles_abi::invalid_operation);
                return true;
            }
            if (!image.host_surface)
                continue;
            if (await_access(image.host_surface))
                return true;
            if (image.argb_generation != std::max(image.host_surface->cpu_generation(),
                    image.host_surface->gpu_generation())) {
                stale = true;
                base_level = level->first;
            }
        }
        if (!stale)
            return false;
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
        name = framebuffer->second.color_texture;
    }
    const auto* texture = resources_.texture(name);
    if (!texture)
        return false;
    const auto level = texture->levels.find(base_level);
    if (level == texture->levels.end())
        return false;
    const auto& image = level->second;
    if (image.publication_failed && !(symbol == "_glClear" &&
            complete_color_clear(*context, call.argument(0), image.width, image.height))) {
        set_gl_error(call, gles_abi::invalid_operation);
        return true;
    }
    if (!mipmap && image.surface_id)
        return await_access(surface_store_->host_surface(*image.surface_id));
    if (!image.host_surface || (!mipmap && !image.native_lifetime))
        return false;
    const auto cpu_clear =
        symbol == "_glClear" &&
        (!renderer_->accelerated() || !command_encoder_ ||
            !std::all_of(context->color_mask.begin(), context->color_mask.end(),
                [](bool enabled) { return enabled; }));
    if (!mipmap && !cpu_clear && !resources_.needs_texture_render_target(name, 0U, true))
        return false;
    // Publish before a writable lookup can replace a shared allocation,
    // including a clear whose canonical GPU generation is still zero.
    if (!mipmap && pending_target(image.host_surface->key())) {
        await_program_flush(call, handler.retain(), FlushScope::Context,
            image.host_surface->key());
        return true;
    }
    const auto cpu = image.host_surface->cpu_generation();
    const auto gpu = image.host_surface->gpu_generation();
    const auto descriptor = image.host_surface->descriptor();
    const bool complete = image.pixels().size() ==
        static_cast<std::size_t>(image.width) * image.height;
    const bool clone = !mipmap && allow_clone && !cpu_clear && renderer_->accelerated() &&
        command_encoder_ && image.native_lifetime.use_count() > 1 &&
        descriptor.width == image.width && descriptor.height == image.height &&
        complete && gpu >= cpu && gpu != 0;
    if (!clone && complete && image.argb_generation == std::max(cpu, gpu))
        return false;
    const auto fail = [&](std::uint32_t error) {
        if (sync_lease_ && sync_lease_->owner == call.cpu().processor_id() &&
            !sync_lease_->consumed)
            sync_lease_->cancelled = true;
        set_gl_error(call, error);
    };
    try {
        constexpr std::size_t limit = 64U * 1024U * 1024U;
        if (clone) {
            const auto writer = image.host_surface->writer();
            if (writer && !writer->succeeded() && await_access(image.host_surface))
                return true;
        }
        const std::array names { name };
        const auto bytes = clone ? sizeof(TextureTargetInput) :
            sizeof(TextureTargetInput) + sizeof(GlesPreparedTextures) +
            GlesPreparedTextures::payload_bytes(resources_, names,
                limit - sizeof(TextureTargetInput) -
                    sizeof(GlesPreparedTextures));
        auto credit = reserve_gles_host_preparation(bytes);
        if (!credit) {
            const auto lease = program_wait(call);
            call.suspend_for_host(
                [bytes] { return gles_host_preparation_capacity(bytes); },
                [this, lease, allow_clone, handler = handler.retain()](UserlandHleCall& resumed) {
                    lease->consume();
                    if (allow_clone)
                        await_graphics_call(resumed, handler);
                    else if (!prepare_texture_target(resumed, GraphicsHandler { handler }, false))
                        handler(resumed);
                });
            return true;
        }
        auto pending = std::make_shared<TextureTargetInput>();
        pending->context = context->identity;
        pending->owner = renderer_owner_;
        pending->texture = name;
        pending->mipmap_target = target;
        pending->base_level = base_level;
        pending->revision = image.revision;
        pending->surface = image.host_surface;
        pending->bytes = bytes;
        pending->credit = std::move(credit);
        if (clone) {
            pending->source_gpu = gpu;
            pending->source_lifetime = image.native_lifetime;
            pending->candidate = resources_.allocate_texture_target(image, renderer_,
                renderer_lifetime_, renderer_owner_, texture_render_target_namespace, true);
            if (!pending->candidate) {
                pending.reset();
                return prepare_texture_target(call, handler, false);
            }
        } else {
            pending->cpu_retry = !allow_clone;
            pending->pixels = std::make_shared<GlesPreparedTextures>(
                resources_, names, *surface_store_);
        }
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
        if (!pending->result && pending->candidate) {
            const auto& candidate = *pending->candidate;
            const HostRectangle full { 0, 0, candidate.width, candidate.height };
            pending->result = enqueue_gles_surface_write(candidate.host_surface,
                [renderer = renderer_, source = pending->surface,
                    destination = candidate.host_surface, full,
                    source_owner = pending->source_lifetime,
                    destination_owner = candidate.native_lifetime,
                    credit = pending->credit](DisplayFrame&) mutable {
                    // Query residency on the worker. A missing image must
                    // not silently turn the clone into a CPU upload.
                    if (renderer->native_image(*source).api == HostNativeImage::Api::None)
                        return false;
                    const auto encoder = renderer->create_command_encoder();
                    const bool copied = encoder && encoder->copy(source, destination,
                        full, full, HostCompositeMode::Copy, 0xff, HostFilter::Nearest,
                        HostRotation::Identity);
                    // The worker may retain the closure past result publication.
                    destination_owner.reset();
                    return copied && destination->gpu_generation() > destination->cpu_generation();
                });
            if (pending->result)
                pending->surface->record_read(pending->result->completion());
        } else if (!pending->result)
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
            [bytes = pending->candidate ? 0 : pending->bytes] {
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
            auto* texture = resources_.texture(pending->texture);
            GlesResourceStore::TextureLevel* image = nullptr;
            if (texture) {
                const auto level = texture->levels.find(pending->base_level);
                if (level != texture->levels.end())
                    image = &level->second;
            }
            bool attached = false;
            if (context && pending->mipmap_target) {
                const auto& unit = context->texture_units[context->active_texture_unit];
                attached = pending->texture ==
                    (pending->mipmap_target == gles_abi::texture_cube_map
                            ? context->texture_cube(unit)
                            : pending->mipmap_target == gles_abi::texture_rectangle_apple
                                ? unit.bound_texture_rectangle : context->texture_2d(unit));
            } else if (context) {
                const auto framebuffer =
                    context->framebuffers.find(context->bound_framebuffer);
                attached =
                    framebuffer != context->framebuffers.end() &&
                    framebuffer->second.color_texture == pending->texture;
            }
            if (!attached || (!pending->candidate && !pending->result->succeeded()) ||
                renderer_owner_ != pending->owner || !context ||
                context->identity != pending->context || !image ||
                image->revision != pending->revision ||
                image->host_surface != pending->surface ||
                (pending->candidate &&
                    (image->native_lifetime != pending->source_lifetime ||
                        pending->surface->gpu_generation() != pending->source_gpu ||
                        // A concurrent readback may catch up to the GPU.
                        // Only a CPU write advances beyond that generation.
                        pending->surface->cpu_generation() > pending->source_gpu))) {
                lease->consume();
                set_gl_error(resumed, gles_abi::invalid_operation);
                return;
            }
            try {
                if (pending->candidate) {
                    const bool copied = pending->result->succeeded();
                    if (copied) {
                        auto& candidate = *pending->candidate;
                        candidate.host_generation = candidate.host_surface->gpu_generation();
                        *image = std::move(candidate);
                    }
                    pending->candidate.reset();
                    pending->source_lifetime.reset();
                    if (!copied) {
                        pending->credit.reset();
                        lease->consume();
                        if (!prepare_texture_target(resumed, GraphicsHandler { handler }, false))
                            handler(resumed);
                        return;
                    }
                } else {
                    pending->pixels->complete(resources_);
                }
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
            // A failed native attempt has already passed the call-entry
            // gates. Resolve the now-current CPU image without retrying GPU COW.
            if (pending->cpu_retry)
                handler(resumed);
            else
                await_graphics_call(resumed, handler);
        },
        pending->result->sequence());
}
} // namespace ilemu
