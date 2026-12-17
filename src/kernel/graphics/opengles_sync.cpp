// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "graphics/surface_store.hpp"
#include "graphics/surface_transport_abi.hpp"
#include "kernel/opengles_hle.hpp"
#include "opengles_dispatch_hle.hpp"

#include <algorithm>
#include <new>
#include <stdexcept>
#include <utility>

namespace ilemu {
namespace {
    constexpr std::size_t result_limit = 64U * 1024U * 1024U;
    bool surface_access(std::string_view symbol)
    {
        return symbol.starts_with(surface_transport::core_surface_client_buffer.symbol_prefix) ||
               symbol.starts_with(surface_transport::io_surface_client.symbol_prefix);
    }
    // These handlers flush before effects. Draw target/alias changes and
    // MakeCurrent park at their validated preparation boundaries instead.
    bool flush_boundary(std::string_view symbol)
    {
        return surface_access(symbol) || symbol == "_gliSetInteger" || symbol == "_gliDestroyContext" ||
               symbol == "_glFinishTextureAPPLE" || symbol == "_glFinish" ||
               symbol == "_glFlush" || symbol == "_glReadPixels" ||
               symbol == "_glClear" || symbol == "_glGenerateMipmap" ||
               symbol == "_glTexImage2D" || symbol == "_glTexSubImage2D" ||
               symbol == "_glCompressedTexImage2D" || symbol == "_glTexImageCoreSurfaceAPPLE" ||
               symbol.starts_with("_glCopyTex") || symbol.starts_with("_glFramebufferTexture") ||
               symbol.starts_with("_glFramebufferRenderbuffer") ||
               symbol == "_glGenerateMipmapOES" ||
               symbol == "_glRenderbufferStorage" ||
               symbol == "_glRenderbufferStorageOES" ||
               symbol == "_glRenderbufferStorageMultisampleAPPLE" ||
               symbol == "_glResolveMultisampleFramebufferAPPLE" ||
               symbol == "_eglSwapBuffers" || symbol == "_eglDestroySurface" ||
               symbol == "_eglDestroyContext" ||
               symbol == "_glDeleteTextures" || symbol == "_glDeleteBuffers" ||
               symbol == "_glDeleteFramebuffersOES" ||
               symbol == "_glDeleteRenderbuffersOES" ||
               symbol == "_glDeleteFramebuffers" ||
               symbol == "_glDeleteRenderbuffers" ||
               symbol == "-[EAGLContext presentRenderbuffer:]" ||
               symbol == "-[EAGLContext attachImage:toCoreSurface:invertedRender:]" ||
               symbol == "-[EAGLContext renderbufferStorage:fromDrawable:]";
    }
}

bool OpenGlesHle::binding_live(const RenderTargetBinding& binding) const
{
    if (binding.backing_identifier) {
        const auto backing = surface_store_->find(*binding.backing_identifier);
        if (!backing ||
            binding.key != GlesRenderTargetKey {
                               0, backing->provenance.publication_sequence })
            return false;
    }
    if (binding.host_surface && binding.host_surface->key() != binding.key)
        return false;
    // Compare addresses and lifetime tokens, never a retired store entry.
    if (binding.pixmap_surface || binding.display_surface) {
        bool found =
            binding.display_surface == &compatibility_display_surface_ &&
            binding.surface_identity == compatibility_display_surface_.identity;
        for (const auto& [name, surface] : surfaces_) {
            static_cast<void>(name);
            found = found ||
                    ((&surface == binding.pixmap_surface ||
                         &surface == binding.display_surface) &&
                        binding.surface_identity == surface.identity);
        }
        if (!found)
            return false;
    }
    return true;
}

bool OpenGlesHle::native_target_live(const RenderTargetBinding& binding) const
{
    if (binding.kind == RenderTargetKind::Pixmap)
        return binding.backing_identifier &&
               surface_store_->host_surface(*binding.backing_identifier) ==
                   binding.host_surface;
    const auto* texture = resources_.texture(binding.framebuffer_texture);
    if (!texture)
        return false;
    const auto level = texture->levels.find(0U);
    return level != texture->levels.end() &&
           level->second.host_surface == binding.host_surface &&
           (binding.backing_identifier
                   ? level->second.surface_id == binding.backing_identifier
                   : !level->second.surface_id &&
                         level->second.native_lifetime);
}

std::shared_ptr<void> OpenGlesHle::retain_native_target(
    const RenderTargetBinding& binding) const
{
    if (!native_target_live(binding))
        return { };
    if (binding.backing_identifier)
        return surface_store_->acquire_transport_lease(*binding.backing_identifier);
    return resources_.texture(binding.framebuffer_texture)
        ->levels.at(0U).native_lifetime;
}

void OpenGlesHle::service_graphics_completions(bool process_live)
{
    service_frame_draw(process_live);
    // Poll every producer at the serial core boundary, including processes
    // with no ready guest observer. Ready draws must not pin the global result
    // budget merely because their producer has stopped making GL calls.
    if (program_renderer_ && program_renderer_->has_pending_work()) {
        if (process_live)
            collect_program_draw_errors();
        else
            static_cast<void>(program_renderer_->collect_errors());
    }
    if (sync_lease_ && sync_lease_->cancelled && sync_lease_->ready()) {
        // Retire canceled host payloads on the core even if the owning guest
        // has exited and no subsequent GL call will consume their credit.
        try {
            sync_lease_->consume();
        } catch (...) {
            // The retired observer has no ABI/error destination. Metadata
            // committers leave shared objects failed if allocation fails.
        }
        sync_lease_.reset();
    }
}

void OpenGlesHle::cancel_pending_work(std::optional<std::size_t> processor)
{
    cancel_frame_draw(processor);
    if (sync_lease_ && (!processor || sync_lease_->owner == *processor)) {
        sync_lease_->cancelled = true;
        if (!processor)
            sync_lease_->complete_core = { };
    }
}

void OpenGlesHle::enter_graphics_call(
    UserlandHleCall& call, const UserlandHleRegistry::Handler& handler)
{
    // All public GL wrappers resolve TLS before their prefixed driver entry,
    // including programmable and query calls. GLI entries already name their
    // context and must enter the store gate directly.
    const auto symbol = call.symbol();
    if (symbol.starts_with("_gl") && symbol.size() > 3U &&
        symbol[3] >= 'A' && symbol[3] <= 'Z' && !call.prefix_argument(0U) &&
        dispatch_hle_->uses_context_first_dispatch()) {
        call.resume_original_persistently();
        return;
    }
    drain_guest_frontend(call);
    if (call.symbol() == "_glReadPixels") {
        std::shared_ptr<ReadPixelsOutput> output;
        try {
            output = capture_read_pixels_output(call);
        } catch (const std::bad_alloc&) {
            set_gl_error(call, gles_abi::out_of_memory);
            return;
        }
        await_graphics_call(call, [this, output](UserlandHleCall& ready) {
            read_pixels(ready, output);
        });
    } else {
        await_graphics_call(call, handler);
    }
    // A context switch, draw, resource access or query always traps. The
    // registered setters only update CPU-side state between those stops.
    // A runner batch and the ARM queue have independent cursors. Mixing
    // them would reorder interleaved setters when the next call drains both.
    // A temporary context switch keeps the mapping. Permanent disarm
    // releases it after draining the owner and clearing the guest header.
    if ((!guest_ || !guest_->mapping.valid()) &&
        !call.has_pending_completion() && !sync_lease_ &&
        renderer_lifetime_->active() &&
        (!dispatch_hle_->uses_context_first_dispatch() ||
            (call.prefix_argument(0) && current_context(call))))
        call.allow_register_calls();
}

std::uint32_t OpenGlesHle::ContextState::presentation_framebuffer() const
{
    for (const auto& [name, framebuffer] : framebuffers)
        if (framebuffer.color_renderbuffer == bound_renderbuffer)
            return name;
    return framebuffers.contains(bound_framebuffer) ? bound_framebuffer : 0U;
}

bool OpenGlesHle::should_wait_for_target_allocation(UserlandHleCall& call)
{
    const auto symbol = call.symbol();
    const auto present = symbol == "-[EAGLContext presentRenderbuffer:]";
    const bool read = symbol == "_glReadPixels" || symbol.starts_with("_glCopyTex");
    if (!present && !read && symbol != "_glClear" && symbol != "_glDrawArrays" &&
        symbol != "_glDrawElements" &&
        symbol != "_glResolveMultisampleFramebufferAPPLE" &&
        symbol != "_glFinish" && symbol != "_glFlush")
        return false;
    if (GlesRendererOwner::capacity() || !GlesRendererOwner::retirement_pending())
        return false;
    const auto* context = present ? eagl_context(call) : current_context(call);
    if (!context)
        return false;
    if (present && (call.argument(2) != gles_abi::renderbuffer ||
                       !context->bound_renderbuffer))
        return false;
    const auto framebuffer = context->framebuffers.find(
        present ? context->presentation_framebuffer()
        : read ? context->read_framebuffer : context->bound_framebuffer);
    if (framebuffer == context->framebuffers.end())
        return false;
    const auto* texture = resources_.texture(framebuffer->second.color_texture);
    if (!texture)
        return false;
    const auto found = texture->levels.find(0U);
    if (found == texture->levels.end())
        return false;
    const auto& image = found->second;
    if (image.surface_id || !image.width || !image.height ||
        image.pixels().size() != static_cast<std::uint64_t>(image.width) * image.height)
        return false;
    const auto writable = symbol == "_glResolveMultisampleFramebufferAPPLE" ||
                          symbol == "_glClear" || symbol == "_glDrawArrays" ||
                          symbol == "_glDrawElements";
    return resources_.needs_texture_render_target(
        framebuffer->second.color_texture, 0U, writable);
}

bool OpenGlesHle::graphics_call_ready(
    UserlandHleCall& call, const GraphicsHandler& handler)
{
    if (jit_draws_ && renderer_lifetime_->active() && !needs_completion_poll() &&
        pending_targets_.empty() && call.symbol() != "_glGetError" &&
        !should_wait_for_target_allocation(call)) {
        return !prepare_pixmap_surface(call, handler) &&
               !prepare_texture_target(call, handler);
    }
    if (!renderer_lifetime_->activate()) {
        call.suspend_for_host(
            [this] {
                return renderer_lifetime_->active() ||
                       GlesRendererOwner::capacity();
            },
            [this, handler = handler.retain()](UserlandHleCall& resumed) {
                await_graphics_call(resumed, handler);
            });
        return false;
    }
    service_graphics_completions();
    if (sync_lease_ && !sync_lease_->consumed) {
        // Only calls touching this process's graphics stores depend on this
        // lease. Other guest threads, devices and processes keep executing.
        const auto lease = sync_lease_;
        call.suspend_for_host([lease] { return lease->ready(); },
            [this, handler = handler.retain()](UserlandHleCall& resumed) {
                await_graphics_call(resumed, handler);
            },
            lease->result ? lease->result->ticket() : HostCompletionTicket { });
        return false;
    }
    sync_lease_.reset();
    // Native draws own their inputs, so CPU state commands may continue.
    // Consume their core metadata before a target access, image mutation,
    // lifecycle boundary, or the issuing context's error observation. In
    // particular this releases our temporary owner before COW allocation.
    const auto symbol = call.symbol();
    if (symbol == "_glDeleteTextures" && !pending_targets_.empty()) {
        // Reject before walking guest memory or publishing any attachment.
        // Queue the error behind earlier draws from this context only.
        const auto error = current_context(call) ? validate_texture_deletion(call)
                                                 : gles_abi::invalid_operation;
        if (error != gles_abi::no_error) {
            set_gl_error(call, error);
            return false;
        }
    }
    if (!pending_frame_draws_.empty()) {
        const auto indexed_draw = symbol == "_glDrawElements";
        if (indexed_draw || symbol == "_glDrawArrays") {
            if (const auto predecessor = frame_draw_predecessor(call)) {
                draw(call, indexed_draw, &*predecessor);
                return false;
            }
        }
        const auto target_access = flush_boundary(symbol) ||
                                   symbol == "_glDrawArrays" ||
                                   symbol == "_glDrawElements" ||
                                   symbol == "_glTexImage2D" ||
                                   symbol == "_glCompressedTexImage2D" ||
                                   symbol == "_glTexSubImage2D" ||
                                   symbol == "_glTexImageCoreSurfaceAPPLE" ||
                                   !symbol.starts_with("_gl");
        const auto dependency = target_access
                                    ? frame_draw_dependency()
                                    : symbol == "_glGetError"
                                          ? frame_draw_dependency(context_handle(call))
                                          : nullptr;
        if (dependency && dependency->ready()) {
            // The worker can publish between the initial completion poll and
            // this dependency lookup. Consume it in this core turn.
            service_frame_draw(true);
        } else if (dependency) {
            call.suspend_for_host([dependency] { return dependency->ready(); },
                [this, handler = handler.retain()](UserlandHleCall& resumed) {
                    await_graphics_call(resumed, handler);
                }, dependency->ticket());
            return false;
        }
    }
    if (should_wait_for_target_allocation(call)) {
        // No native target or handler effect has been accepted. Hold the
        // existing store gate while already retired GPU resources are reclaimed.
        // Deletion/binding/query calls do not need this creation credit.
        const auto lease = program_wait(call);
        call.suspend_for_host(
            [] {
                return GlesRendererOwner::capacity() ||
                       !GlesRendererOwner::retirement_pending();
            },
            [this, lease, handler = handler.retain()](UserlandHleCall& resumed) {
                lease->consume();
                await_graphics_call(resumed, handler);
            });
        return false;
    }
    if (const auto issuer = symbol == "_glGetError" ? context_handle(call) : 0U;
        issuer && program_renderer_ && !program_renderer_->issuer_ready(issuer)) {
        const auto boundary = program_renderer_->issuer_boundary(issuer);
        call.suspend_for_host(
            [this, issuer, sequence = boundary.sequence] {
                return !program_renderer_ ||
                       program_renderer_->issuer_ready(issuer, sequence);
            },
            [handler = handler.retain()](
                UserlandHleCall& resumed) { handler(resumed); },
            boundary);
        return false;
    }
    if (!pending_targets_.empty() && flush_boundary(symbol)) {
        if (symbol == "_glDeleteTextures") {
            drain_texture_deletion(call);
            return false;
        }
        if (const auto* dependency = pending_consumer(call)) {
            await_program_flush(call, handler.retain(), FlushScope::Context,
                dependency->binding.key);
            return false;
        }
    }
    return !prepare_pixmap_surface(call, handler) &&
           !prepare_texture_target(call, handler);
}

OpenGlesHle::PendingProgramTarget* OpenGlesHle::pending_consumer(UserlandHleCall& call)
{
    const auto symbol = call.symbol();
    if (surface_access(symbol)) {
        for (auto& pending : pending_targets_)
            if (pending.binding.backing_identifier)
                return &pending;
        return nullptr;
    }
    auto* context = symbol.starts_with("-[EAGLContext ") ? eagl_context(call) : current_context(call);
    const auto framebuffer = [&](std::uint32_t name, bool read = false) -> PendingProgramTarget* {
        if (!name)
            return pending_target(render_target_key(read ? thread(call).read_surface : thread(call).draw_surface));
        const auto found = context->framebuffers.find(name);
        return found == context->framebuffers.end() ? nullptr
            : pending_texture(found->second.color_texture);
    };
    if (symbol == "_glClear" && context) {
        auto* pending = framebuffer(context->bound_framebuffer);
        if (pending && pending->issuer.identity == context->identity &&
            pending->binding.host_surface &&
            complete_color_clear(*context, call.argument(0), pending->frame.width, pending->frame.height))
            return nullptr;
        return pending;
    }
    if (contexts_.size() == 1 && context) {
        if (symbol == "-[EAGLContext presentRenderbuffer:]")
            return framebuffer(context->presentation_framebuffer());
        if (symbol == "_eglSwapBuffers" || symbol == "_eglDestroySurface")
            return pending_target(render_target_key(call.argument(1)));
    }
    if (symbol == "_glReadPixels" && context)
        return framebuffer(context->read_framebuffer, true);
    if (symbol == "_glResolveMultisampleFramebufferAPPLE" && context) {
        if (auto* input = framebuffer(context->read_framebuffer, true))
            return input;
        return framebuffer(context->bound_framebuffer);
    }
    if (symbol == "_glFlush" && contexts_.size() == 1) {
        // Private images stay ordered in the same EGL stream. A shared
        // backing or another GL context can observe this flush externally.
        for (auto& pending : pending_targets_)
            if (pending.binding.backing_identifier || !pending.binding.host_surface)
                return &pending;
        return nullptr;
    }
    if (context && (symbol.starts_with("_glFramebufferTexture") ||
                       symbol.starts_with("_glFramebufferRenderbuffer")))
        return framebuffer(context->framebuffer_binding(call.argument(0)));
    if (context && symbol.starts_with("_glCopyTex"))
        if (auto* source = framebuffer(context->read_framebuffer, true))
            return source;
    if (context && (symbol.starts_with("_glCopyTex") ||
                       symbol == "_glTexImage2D" || symbol == "_glTexSubImage2D" ||
                       symbol == "_glCompressedTexImage2D" || symbol.starts_with("_glGenerateMipmap"))) {
        const auto& unit = context->texture_units[context->active_texture_unit];
        const auto target = call.argument(0);
        return pending_texture(target == gles_abi::texture_2d ? context->texture_2d(unit)
            : target == gles_abi::texture_rectangle_apple ? unit.bound_texture_rectangle
                                                         : context->texture_cube(unit));
    }
    if (context && symbol.starts_with("_glRenderbufferStorage")) {
        const auto buffer = context->sharegroup->renderbuffers.find(context->bound_renderbuffer);
        if (buffer == context->sharegroup->renderbuffers.end())
            return nullptr;
        return pending_texture(buffer->second.color_texture);
    }
    if (symbol == "_glDeleteBuffers")
        return nullptr;
    // Drain rasterized images before a failed clear can take the direct
    // destruction path. A clear-only image has no renderer dependency.
    if (symbol == "_gliDestroyContext" || symbol == "_eglDestroyContext")
        for (auto& pending : pending_targets_)
            if (pending.resident || !pending.clear)
                return &pending;
    // Explicit finish, shared-context submission, presentation and lifetime
    // barriers must drain predecessors even when another FBO is now bound.
    return &pending_targets_.front();
}

void OpenGlesHle::await_program_flush(UserlandHleCall& call,
    UserlandHleRegistry::Handler handler, FlushScope scope,
    std::optional<GlesRenderTargetKey> key)
{
    // Reserve the existing store gate before queue admission as well as GPU
    // execution. A snapshot must not race a new target/name while capacity is
    // unavailable. Only this guest continuation retries its own admission.
    const auto lease = program_wait(call);
    auto* selected = key ? pending_target(*key) : &pending_targets_.front();
    if (!selected) {
        lease->consume();
        if (scope == FlushScope::TextureDeletion)
            return handler(call);
        return await_graphics_call(call, handler);
    }
    const auto& pending = *selected;
    const ProgramFlush flush { pending.issuer, pending.binding.key, scope };
    const auto fail = [&](std::uint32_t error) {
        lease->consume();
        fail_program_flush(call, handler, flush, error);
    };
    const auto clear_color = !pending.resident && pending.clear
        ? std::optional { pending.clear->argb } : std::nullopt;
    const auto& surface = pending.binding.host_surface;
    if ((!program_renderer_ && !clear_color) || !binding_live(pending.binding) ||
        (surface && (!native_target_live(pending.binding) ||
            !pending.stamp.succeeded() || pending.stamp != surface->write_stamp())))
        return fail(gles_abi::invalid_operation);
    if (!pending.frame.pixels.empty()) {
        // A cancelled observer already paid for the transient readback.
        // Consume the retained frame once, under the same incarnation gate.
        try {
            if (!commit_render_target(call, pending.binding, std::move(selected->frame)))
                return fail(gles_abi::invalid_operation);
        } catch (const std::bad_alloc&) {
            return fail(gles_abi::out_of_memory);
        }
        forget_target(flush.key, true);
        lease->consume();
        if (scope == FlushScope::TextureDeletion)
            return handler(call);
        return await_graphics_call(call, handler);
    }
    const bool shared = surface && (clear_color || program_renderer_->shares_target_with(*renderer_));
    const auto pixels = static_cast<std::uint64_t>(pending.frame.width) *
                        pending.frame.height;
    if (!shared && pixels > result_limit / sizeof(std::uint32_t))
        return fail(gles_abi::out_of_memory);
    const auto bytes = shared ? 0U
                              : static_cast<std::size_t>(pixels) * sizeof(std::uint32_t);
    std::shared_ptr<GlesWorkResult> result;
    std::shared_ptr<void> native_lifetime;
    try {
        if (shared)
            native_lifetime = retain_native_target(pending.binding);
        if (clear_color && native_lifetime && !program_renderer_) {
            result = enqueue_gles_surface_write(surface,
                [surface, renderer = renderer_, native_lifetime, color = *clear_color](DisplayFrame& frame) {
                    const auto encoder = renderer->create_command_encoder();
                    const auto size = surface->descriptor();
                    frame.host_surface = surface;
                    return encoder && encoder->fill(surface,
                        { 0, 0, size.width, size.height }, color);
                }, {}, {}, &pending.stamp, true, true);
        } else if (!shared || native_lifetime) {
            result = program_renderer_->enqueue_readback(flush.key, bytes, renderer_,
                surface, native_lifetime, clear_color, shared ? &pending.stamp : nullptr,
                pending.clear ? std::optional { pending.clear->argb } : std::nullopt);
        }
    } catch (const std::bad_alloc&) {
        return fail(gles_abi::out_of_memory);
    } catch (const std::exception&) {
        return fail(gles_abi::invalid_operation);
    }
    if (shared && !native_lifetime)
        return fail(gles_abi::invalid_operation);
    if (!result) {
        call.suspend_for_host([bytes] { return gles_host_work_capacity(bytes); },
            [this, lease, flush, handler = std::move(handler)](UserlandHleCall& resumed) {
                if (!pending_target(flush.key)) {
                    lease->consume();
                    return fail_program_flush(
                        resumed, handler, flush, gles_abi::invalid_operation);
                }
                await_program_flush(resumed, handler, flush.scope, flush.key);
            });
        return;
    }
    lease->result = result;
    lease->complete_core = [this, result, native_lifetime, flush,
                               binding = pending.binding,
                               owner = renderer_owner_] {
        static_cast<void>(native_lifetime);
        if (owner != renderer_owner_)
            return;
        const bool cancelled = sync_lease_ && sync_lease_->cancelled;
        if (!result->succeeded()) {
            const auto* current = pending_target(binding.key);
            if (!current || current->binding.host_surface != binding.host_surface ||
                current->binding.surface_identity != binding.surface_identity ||
                current->issuer.identity != flush.issuer.identity)
                return;
            // update_target already discarded a failed readback on the worker.
            // Keep a failed initial draw visible until its fallback is resolved.
            if (current->resident && program_renderer_ &&
                !program_renderer_->target_failed(binding.key))
                program_renderer_->forget_target(binding.key, true);
            if (cancelled)
                retire_failed_publication(flush, result->out_of_memory
                    ? gles_abi::out_of_memory : gles_abi::invalid_operation);
            return;
        }
        if (cancelled) {
            if (result->frame.host_surface)
                forget_target(binding.key, true);
            else if (auto* target = pending_target(binding.key);
                target && gles_target_bytes(target->frame.width, target->frame.height) > gles_target_budget) {
                // Oversized draws are serialized through immediate publication.
                // Keep their one bounded CPU result instead of pinning EGL too.
                target->frame = std::move(result->frame);
                target->resident = false;
                target->clear.reset();
                program_renderer_->forget_target(binding.key, true, true);
            }
        }
        if (result->frame.host_surface &&
            result->frame.host_surface == binding.host_surface &&
            binding_live(binding) && native_target_live(binding) &&
            binding.framebuffer_texture)
            resources_.update_texture_render_target_generation(
                binding.framebuffer_texture, 0U);
    };
    call.suspend_for_host([result] { return result->ready(); },
        [this, result, lease, flush, handler = std::move(handler)](
            UserlandHleCall& resumed) {
            const auto* current = pending_target(flush.key);
            if (!result->succeeded() && current && current->resident && current->clear &&
                program_renderer_ && program_renderer_->target_failed(flush.key)) {
                collect_program_draw_errors();
                // Retry only the transition from a failed capture to its
                // independent clear. A failed fill must return to the caller.
                current = pending_target(flush.key);
                if (current && !current->resident && current->clear) {
                    lease->consume();
                    return await_program_flush(resumed, handler, flush.scope, flush.key);
                }
            }
            if (!result->succeeded() || !current || !binding_live(current->binding)) {
                lease->consume();
                fail_program_flush(resumed, handler, flush, result->out_of_memory
                    ? gles_abi::out_of_memory : gles_abi::invalid_operation);
                return;
            }
            bool committed = false;
            try {
                const auto binding = current->binding;
                committed =
                    result->frame.host_surface
                        ? result->frame.host_surface == binding.host_surface &&
                              native_target_live(binding)
                        : commit_render_target(
                              resumed, binding, std::move(result->frame));
            } catch (const std::bad_alloc&) {
                lease->consume();
                fail_program_flush(resumed, handler, flush, gles_abi::out_of_memory);
                return;
            } catch (...) {
                lease->consume();
                fail_program_flush(resumed, handler, flush, gles_abi::invalid_operation);
                return;
            }
            if (committed) {
                if (current->binding.framebuffer_texture) {
                    auto* texture = resources_.texture(current->binding.framebuffer_texture);
                    if (texture && texture->levels.contains(0))
                        texture->levels.at(0).publication_failed = false;
                }
                forget_target(flush.key, true);
            }
            lease->consume();
            collect_program_draw_errors();
            if (committed && flush.scope == FlushScope::TextureDeletion)
                return handler(resumed);
            if (committed)
                // Other tasks may have consumed target capacity during the
                // readback. The completed target is already removed above.
                await_graphics_call(resumed, handler);
            else
                fail_program_flush(
                    resumed, handler, flush, gles_abi::invalid_operation);
        },
        result->ticket());
}

void OpenGlesHle::record_program_error(const ProgramIssuer& issuer, std::uint32_t error)
{
    const auto found = contexts_.find(issuer.handle);
    if (found == contexts_.end() || found->second.identity != issuer.identity ||
        found->second.gl_error != gles_abi::no_error)
        return;
    if (!program_renderer_ || !program_renderer_->defer_error(issuer.handle, error))
        found->second.gl_error = error;
}

void OpenGlesHle::retire_failed_publication(const ProgramFlush& flush, std::uint32_t error)
{
    auto* pending = pending_target(flush.key);
    record_program_error(flush.issuer, error);
    if (!pending)
        return;
    const auto& binding = pending->binding;
    if (binding_live(binding) && (!binding.host_surface || native_target_live(binding))) {
        // A clear is independent only until the first successful draw.
        // A failed readback of rasterized pixels must never roll back to it.
        if (pending->clear && (!pending->resident ||
                (program_renderer_ && program_renderer_->target_failed(flush.key)))) {
            pending->resident = false;
            if (program_renderer_)
                program_renderer_->forget_target(flush.key);
            return;
        }
        if (auto* texture = resources_.texture(binding.framebuffer_texture);
            texture && texture->levels.contains(0))
            texture->levels.at(0).publication_failed = true;
    }
    forget_target(flush.key);
}

void OpenGlesHle::fail_program_flush(UserlandHleCall& call,
    const UserlandHleRegistry::Handler& handler, const ProgramFlush& flush,
    std::uint32_t error)
{
    const auto symbol = call.symbol();
    retire_failed_publication(flush, error);
    if (flush.scope == FlushScope::TextureDeletion)
        return handler(call);
    if (surface_access(symbol)) {
        if (symbol.ends_with("Release"))
            handler(call);
        else
            call.set_return(symbol.ends_with("Lock") || symbol.ends_with("LockPlane") ||
                symbol.ends_with("Unlock") || symbol.ends_with("UnlockPlane") ||
                symbol.ends_with("FlushProcessorCaches") ? 1U : 0U);
        return;
    }
    if (flush.scope == FlushScope::Context) {
        const auto* current = symbol.starts_with("-[EAGLContext ")
                                  ? eagl_context(call) : current_context(call);
        const bool other = !current || current->identity != flush.issuer.identity;
        // Never re-enter the gate on a retained clear. A replacement
        // handler can validate its arguments and retire the old binding
        // after committing the new storage or context removal.
        const bool retained = pending_target(flush.key) != nullptr;
        if (symbol == "_glTexImage2D" || symbol == "_glCompressedTexImage2D" ||
            symbol == "_gliDestroyContext" || symbol == "_eglDestroyContext")
            return retained ? handler(call) : await_graphics_call(call, handler);
        if (!retained) {
            if (symbol == "_glDeleteTextures" || symbol == "_glDeleteRenderbuffers" ||
                symbol == "_glDeleteRenderbuffersOES")
                return await_graphics_call(call, handler);
            if (symbol == "_glClear" && current) {
                const auto* level = framebuffer_level(*current, current->bound_framebuffer);
                if (level && complete_color_clear(*current, call.argument(0), level->width, level->height))
                    return await_graphics_call(call, handler);
            }
            if (other && (symbol == "_glFlush" || symbol == "_glFinish" ||
                    (symbol == "_eglSwapBuffers" && render_target_key(call.argument(1)) != flush.key)))
                return await_graphics_call(call, handler);
            if (other && current && symbol == "-[EAGLContext presentRenderbuffer:]") {
                const auto* level = framebuffer_level(*current, current->presentation_framebuffer());
                if (level) {
                    const auto surface = level->surface_id
                        ? surface_store_->host_surface(*level->surface_id) : level->host_surface;
                    if (!surface || surface->key() != flush.key)
                        return await_graphics_call(call, handler);
                }
            }
        }
        // No dependent GL mutation can fall through to a handler after a
        // failed publication, including a retry from another context.
        if (symbol.starts_with("_gl") && !symbol.starts_with("_gli")) {
            if (other && current)
                set_gl_error(call, error);
            return;
        }
    }
    // Reuse the handler's EGL/GL failure ABI without resubmitting a readback.
    struct FailureScope {
        bool& value;
        ~FailureScope() { value = false; }
    } failure { program_flush_failed_ };
    program_flush_failed_ = true;
    handler(call);
}

void OpenGlesHle::finish_async(UserlandHleCall& call, bool finish)
{
    auto* context = current_context(call);
    const auto binding =
        context ? resolve_render_target(call, *context) : std::nullopt;
    if (!binding) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    if (!finish && !pending_targets_.empty() && program_renderer_ &&
        std::ranges::any_of(pending_targets_, &PendingProgramTarget::resident)) {
        submit_host_work_async(call, 0, program_renderer_->flush_work(),
            [this, key = binding->key](UserlandHleCall& resumed,
                const std::shared_ptr<GlesWorkResult>& result) {
                if (!result || !result->succeeded())
                    return set_gl_error(resumed, gles_abi::invalid_operation);
                submit_renderer_async(resumed, key, false, renderer_lifetime_,
                    [this](UserlandHleCall& done, bool success) {
                        if (!success)
                            set_gl_error(done, gles_abi::invalid_operation);
                    });
            });
        return;
    }
    submit_renderer_async(call, binding->key, finish, renderer_lifetime_,
        [this, binding = *binding, owner = renderer_owner_](
            UserlandHleCall& resumed, bool succeeded) {
            if (!succeeded || owner != renderer_owner_ || !binding_live(binding))
                set_gl_error(resumed, gles_abi::invalid_operation);
        });
}

void OpenGlesHle::submit_renderer_async(UserlandHleCall& call,
    GlesRenderTargetKey key, bool finish, std::shared_ptr<void> lifetime,
    std::function<void(UserlandHleCall&, bool)> completed)
{
    // Never infer completion from the currently bound target. A previous
    // FBO or another backing can still have unsubmitted commands.
    if (!finish && GlesCopyAssist::flush_redundant(*renderer_)) {
        completed(call, true);
        return;
    }
    submit_host_work_async(call, 0,
        [renderer = renderer_, key, finish, lifetime](DisplayFrame&) {
            return finish ? renderer->finish(key) : renderer->flush(key);
        },
        [completed](UserlandHleCall& resumed,
            const std::shared_ptr<GlesWorkResult>& result) {
            completed(resumed, result && result->succeeded());
        });
}

void OpenGlesHle::submit_host_work_async(UserlandHleCall& call, std::size_t bytes,
    std::function<bool(DisplayFrame&)> execute, HostCompletion completed,
    std::function<void()> complete_core,
    std::shared_ptr<HostSurface> read_source,
    std::shared_ptr<HostSurface> write_target)
{
    std::shared_ptr<SyncLease> lease;
    try {
        lease = program_wait(call);
    } catch (const std::bad_alloc&) {
        return completed(call, { });
    }
    try {
        auto result = write_target
                          ? enqueue_gles_surface_write(write_target, execute, {}, {},
                                nullptr, false, true)
                          : enqueue_gles_host_work(bytes, execute);
        if (!result) {
            call.suspend_for_host(
                [bytes, write_target] {
                    const auto writer =
                        write_target ? write_target->writer() : nullptr;
                    return (!writer || writer->ready()) &&
                           gles_host_work_capacity(bytes);
                },
                [this, lease, bytes, execute, completed, complete_core,
                    read_source, write_target](UserlandHleCall& resumed) {
                    lease->consume();
                    submit_host_work_async(resumed, bytes, execute, completed,
                        complete_core, read_source, write_target);
                });
            return;
        }
        lease->result = result;
        if (read_source)
            read_source->record_read(result->completion());
        // Core-only metadata follows real accepted work, including issuer exit.
        lease->complete_core = std::move(complete_core);
        call.suspend_for_host([result] { return result->ready(); },
            [result, lease, completed](UserlandHleCall& resumed) {
                lease->consume();
                completed(resumed, result);
            }, result->ticket());
    } catch (const std::exception&) {
        lease->cancelled = true;
        if (lease->ready())
            lease->consume();
        completed(call, { });
    }
}

void OpenGlesHle::flush_surface_async(UserlandHleCall& call,
    std::uint32_t surface,
    std::function<void(UserlandHleCall&, bool)> completed)
{
    const auto found = surfaces_.find(surface);
    if (found == surfaces_.end()) {
        completed(call, false);
        return;
    }
    const auto& state = found->second;
    if (!state.backing_identifier) {
        flush_surface_frame_async(call, surface, std::move(completed));
        return;
    }
    const auto key = render_target_key(surface);
    auto finish = [this, surface, key, identity = state.identity,
                      owner = renderer_owner_, completed](
                      UserlandHleCall& resumed, bool succeeded) {
        const auto current = surfaces_.find(surface);
        completed(resumed, succeeded && owner == renderer_owner_ &&
            current != surfaces_.end() && current->second.identity == identity &&
            render_target_key(surface) == key);
    };
    auto lifetime = surface_store_->acquire_transport_lease(
        *state.backing_identifier);
    if (!lifetime) {
        finish(call, false);
        return;
    }
    submit_renderer_async(call, key, false,
        std::move(lifetime), std::move(finish));
}


} // namespace ilemu
