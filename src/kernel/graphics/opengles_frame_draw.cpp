// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/opengles_hle.hpp"

#include "foundation/cpu.hpp"
#include "graphics/gles_frame_draw.hpp"
#include "graphics/surface_store.hpp"

#include <algorithm>
#include <new>
#include <stdexcept>
#include <utility>

namespace ilemu {

struct OpenGlesHle::FrameDraw {
    RenderTargetBinding binding;
    std::uint64_t owner { };
    std::optional<GlesFrameDraw> host;
    std::shared_ptr<GlesWorkResult> result;
    std::shared_ptr<SyncLease> lease;
    std::shared_ptr<const GlesWorkCompletion> predecessor;
    ResourceIdentity context;
    std::size_t issuer { };
    std::uint32_t framebuffer { }, color_renderbuffer { };
    std::uint32_t draw_surface { };
    std::uint32_t following_error { };
    bool cancelled { };
    bool indexed { };
};

void OpenGlesHle::recycle_vertices(FrameDraw& draw)
{
    // The completed packet owns only host-decoded vertices. Reuse its
    // capacity on either executor after the FIFO's last read.
    auto& a = vertex_scratch_.front();
    auto& b = vertex_scratch_.back();
    draw.host->recycle_vertices(a.capacity() <= b.capacity() ? a : b, scratch_limit);
}

void OpenGlesHle::service_frame_draw(bool process_live)
{
    while (!pending_frame_draws_.empty() &&
           pending_frame_draws_.front()->result->ready()) {
        const auto pending = std::move(pending_frame_draws_.front());
        pending_frame_draws_.pop_front();
        const auto succeeded = pending->host->complete();
        recycle_vertices(*pending);
        if (!process_live || pending->owner != renderer_owner_)
            continue;
        if (succeeded && pending->binding.framebuffer_texture != 0U &&
            binding_live(pending->binding) && native_target_live(pending->binding)) {
            resources_.update_texture_render_target_generation(
                pending->binding.framebuffer_texture,
                pending->binding.framebuffer_level);
        }
        if (!pending->cancelled) {
            auto& error = threads_.at(pending->issuer).gl_error;
            if (error == gles_abi::no_error)
                error = succeeded ? pending->following_error
                                  : gles_abi::invalid_operation;
        }
    }
}

void OpenGlesHle::cancel_frame_draw(std::optional<std::size_t> processor)
{
    for (const auto& pending : pending_frame_draws_)
        if (!processor || pending->issuer == *processor)
            pending->cancelled = true;
}

std::shared_ptr<const GlesWorkCompletion> OpenGlesHle::frame_draw_dependency(
    std::optional<std::size_t> processor) const
{
    for (auto it = pending_frame_draws_.rbegin();
        it != pending_frame_draws_.rend(); ++it) {
        if (!processor || (*it)->issuer == *processor)
            return (*it)->result->completion();
    }
    return { };
}

bool OpenGlesHle::defer_frame_draw_error(
    std::size_t processor, std::uint32_t error)
{
    const auto found = std::find_if(pending_frame_draws_.rbegin(),
        pending_frame_draws_.rend(), [processor](const auto& draw) {
            return draw->issuer == processor && !draw->cancelled;
        });
    if (found == pending_frame_draws_.rend())
        return false;
    const auto& last = *found;
    // Preserve the first error after this draw until the worker's own error
    // can be observed. Neither error is visible ahead of an older ticket.
    if (last->following_error == gles_abi::no_error)
        last->following_error = error;
    return true;
}

std::optional<OpenGlesHle::FrameDrawPredecessor>
OpenGlesHle::frame_draw_predecessor(UserlandHleCall& call)
{
    if (pending_frame_draws_.empty() ||
        pending_frame_draws_.size() >= max_pending_frame_draws)
        return std::nullopt;
    const auto& prior = pending_frame_draws_.back();
    if (prior->cancelled || prior->issuer != draw_issuer(call) ||
        prior->result->ready() || !prior->binding.host_surface ||
        pending_program_targets_.contains(prior->binding.key))
        return std::nullopt;
    const auto* context = current_context(call);
    if (!context || context->identity != prior->context ||
        context->bound_framebuffer != prior->framebuffer)
        return std::nullopt;
    if (const auto* program = programs_.program(context->current_program);
        program && program->native_execution &&
        ((!can_copy_opaque_texture(*context, *program) &&
             !can_composite_texture(*context, *program) &&
             !can_rasterize_simple_program(*context, *program)) ||
            prefer_program_draw(call, *context, *program)))
        return std::nullopt;
    const auto& binding = prior->binding;
    const auto& target = binding.host_surface;
    if (!binding_live(binding) || !native_target_live(binding))
        return std::nullopt;
    if (binding.kind == RenderTargetKind::Pixmap) {
        if (prior->framebuffer || !prior->draw_surface ||
            thread(call).draw_surface != prior->draw_surface)
            return std::nullopt;
        const auto* state = current_pixmap_surface(call);
        if (!state || state != binding.pixmap_surface ||
            state->identity != binding.surface_identity ||
            state->backing_identifier != binding.backing_identifier)
            return std::nullopt;
        const auto cpu = target->cpu_generation();
        if (cpu > state->backing_cpu_generation &&
            target->gpu_generation() <= cpu)
            return std::nullopt;
    } else if (binding.kind == RenderTargetKind::Framebuffer) {
        const auto framebuffer = context->framebuffers.find(prior->framebuffer);
        if (framebuffer == context->framebuffers.end() ||
            framebuffer->second.color_attachments[0].texture !=
                binding.framebuffer_texture ||
            framebuffer->second.color_attachments[0].image_level() !=
                binding.framebuffer_level ||
            framebuffer->second.color_attachments[0].renderbuffer !=
                prior->color_renderbuffer)
            return std::nullopt;
        const auto* level = current_framebuffer_level(*context);
        if (!level)
            return std::nullopt;
        if (!level->surface_id) {
            // Each accepted draw retains one owner until core completion.
            // Any additional owner requires normal copy-on-write handling.
            const auto retained = std::count_if(pending_frame_draws_.begin(),
                pending_frame_draws_.end(), [&](const auto& draw) {
                    return draw->binding.host_surface == target;
                });
            const auto descriptor = target->descriptor();
            if (level->native_lifetime.use_count() != 1 + retained ||
                descriptor.width != level->width ||
                descriptor.height != level->height ||
                level->pixels().size() !=
                    static_cast<std::size_t>(level->width) * level->height)
                return std::nullopt;
        }
    } else {
        return std::nullopt;
    }
    const auto completion = prior->result->completion();
    const auto reader = target->reader();
    if (target->presentation_leased() || target->writer() != completion ||
        (reader && !reader->ready()))
        return std::nullopt;
    // The native raster path only captures the fixed raster units. Programs
    // requiring any other bindings were excluded before inspecting the target.
    for (const auto& unit :
        std::span(context->texture_units).first(gles_abi::texture_unit_count)) {
        for (const auto name : { context->texture_2d(unit), unit.bound_texture_rectangle }) {
            if (!name)
                continue;
            if (const auto* texture = std::as_const(resources_).texture(name)) {
                for (const auto& [index, image] : texture->levels) {
                    static_cast<void>(index);
                    if (image.host_surface == target || (image.surface_id &&
                            image.surface_id == binding.backing_identifier))
                        return std::nullopt;
                }
            }
        }
    }
    return FrameDrawPredecessor { prior->binding, completion };
}

void OpenGlesHle::draw_frame_async(UserlandHleCall& call,
    const ContextState& context, const RenderTargetBinding& binding,
    const DisplayFrame& frame, std::vector<GlesRasterVertex>&& vertices,
    std::uint32_t mode, const GlesRasterState& raster, bool indexed,
    std::shared_ptr<const GlesWorkCompletion> predecessor)
try {
    std::size_t bytes = 0;
    auto native_lifetime =
        binding.host_surface ? retain_native_target(binding) : nullptr;
    if (binding.host_surface && !native_lifetime)
        return set_gl_error(call, gles_abi::invalid_operation);
    auto host = GlesFrameDraw::prepare(
        frame, binding.key, std::move(vertices), mode, raster, *surface_store_,
        bytes, binding.host_surface != nullptr, std::move(native_lifetime));
    if (!host) {
        // No command or snapshot was accepted. Only scalar ABI is retained;
        // preparation may restart after capacity returns and store dependencies
        // have been consumed, just as for program-draw preparation.
        call.suspend_for_host(
            [bytes] { return gles_host_preparation_capacity(bytes); },
            [this, indexed](UserlandHleCall& resumed) {
                await_graphics_call(
                    resumed, [this, indexed](UserlandHleCall& ready) {
                        draw(ready, indexed);
                    });
            });
        return;
    }
    auto pending = std::make_shared<FrameDraw>();
    pending->binding = binding;
    pending->indexed = indexed;
    pending->owner = renderer_owner_;
    pending->issuer = draw_issuer(call);
    pending->context = context.identity;
    pending->framebuffer = context.bound_framebuffer;
    pending->draw_surface = thread(call).draw_surface;
    if (const auto found = context.framebuffers.find(pending->framebuffer);
        found != context.framebuffers.end())
        pending->color_renderbuffer =
            found->second.color_attachments[0].renderbuffer;
    pending->predecessor = std::move(predecessor);
    pending->host = std::move(host);
    // A native draw normally publishes its own FIFO observer in this turn.
    // It needs a store lease only if admission must suspend the caller.
    if (!binding.host_surface || sync_lease_)
        pending->lease = program_wait(call);
    await_frame_draw(call, std::move(pending));
} catch (const std::bad_alloc&) {
    set_gl_error(call, gles_abi::out_of_memory);
} catch (const std::length_error&) {
    set_gl_error(call, gles_abi::out_of_memory);
} catch (const std::invalid_argument&) {
    set_gl_error(call, gles_abi::invalid_operation);
}

void OpenGlesHle::await_frame_draw(
    UserlandHleCall& call, std::shared_ptr<FrameDraw> pending)
try {
    // Native inputs are validated while retaining their owner during
    // preparation. Native admission always runs in that same core turn.
    if (pending->owner != renderer_owner_ || !binding_live(pending->binding)) {
        if (pending->lease)
            pending->lease->cancelled = true;
        return set_gl_error(call, gles_abi::invalid_operation);
    }
    if (!pending->result) {
        // Allocate the queue entry before publishing a native write. A failed
        // allocation must never leave an accepted command without an observer.
        const bool native = pending->binding.host_surface != nullptr;
        if (native) {
            if (pending_frame_draws_.size() >= max_pending_frame_draws)
                throw std::runtime_error {
                    "native GLES draw completion queue is full" };
            pending_frame_draws_.push_back(pending);
        }
        try {
            pending->result =
                pending->host->enqueue(renderer_, pending->predecessor);
        } catch (...) {
            if (native)
                pending_frame_draws_.pop_back();
            throw;
        }
        if (!pending->result) {
            if (pending->binding.host_surface) {
                pending_frame_draws_.pop_back();
                // A shared source can change while admission is unavailable.
                // Nothing was accepted: release live inputs, keep the store
                // gate, and prepare again after capacity returns.
                if (!pending->lease)
                    pending->lease = program_wait(call);
                pending->lease->complete_core = { };
                pending->host.reset();
                const auto predecessor = pending->predecessor;
                call.suspend_for_host([predecessor] {
                        return (!predecessor || predecessor->ready()) &&
                               gles_host_work_capacity(0);
                    },
                    [this, lease = pending->lease, indexed = pending->indexed](
                        UserlandHleCall& resumed) {
                        lease->consume();
                        await_graphics_call(resumed,
                            [this, indexed](UserlandHleCall& ready) {
                                draw(ready, indexed);
                            });
                    }, predecessor ? predecessor->ticket() : HostCompletionTicket { });
                return;
            }
            call.suspend_for_host(
                [pending] { return pending->host->capacity(); },
                [this, pending](UserlandHleCall& resumed) {
                    await_frame_draw(resumed, pending);
                });
            return;
        }
        record_submitted_draw(call, pending->binding.key);
        performance_counters().record_draw();
    }
    if (pending->binding.host_surface) {
        if (pending->lease)
            pending->lease->consume();
        return;
    }
    pending->lease->result = pending->result;
    const auto result = pending->result;
    auto complete = [this, pending](UserlandHleCall& resumed) {
        recycle_vertices(*pending);
        try {
            if (pending->owner != renderer_owner_ ||
                !binding_live(pending->binding) ||
                !pending->result->succeeded() ||
                !commit_render_target(resumed, pending->binding,
                    std::move(pending->result->frame))) {
                set_gl_error(resumed, gles_abi::invalid_operation);
            }
        } catch (const std::bad_alloc&) {
            set_gl_error(resumed, gles_abi::out_of_memory);
        } catch (...) {
            set_gl_error(resumed, gles_abi::invalid_operation);
        }
        pending->lease->consume();
    };
    if (result->ready()) {
        complete(call);
        return;
    }
    call.suspend_for_host([result] { return result->ready(); },
        std::move(complete), result->ticket());
} catch (const std::bad_alloc&) {
    if (pending->lease)
        pending->lease->cancelled = true;
    set_gl_error(call, gles_abi::out_of_memory);
} catch (const std::invalid_argument&) {
    if (pending->lease)
        pending->lease->cancelled = true;
    set_gl_error(call, gles_abi::invalid_operation);
} catch (const std::runtime_error&) {
    // If saving the observer fails after acceptance, keep its ticket in the
    // canceled lease until the normal core poll sees real host completion.
    if (pending->lease)
        pending->lease->cancelled = true;
    set_gl_error(call, gles_abi::invalid_operation);
}

} // namespace ilemu
