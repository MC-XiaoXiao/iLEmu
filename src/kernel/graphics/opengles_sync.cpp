// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "../../host/graphics/vulkan_program_transfer.hpp"
#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "graphics/surface_store.hpp"
#include "kernel/opengles_hle.hpp"
#include "kernel/core_surface_hle.hpp"
#include "kernel/iokit_abi.hpp"
#include "opengles_dispatch_hle.hpp"

#include <algorithm>
#include <limits>
#include <new>
#include <stdexcept>
#include <utility>

namespace ilemu {
// Producer-side storage lives with the worker whose readbacks it retains.
ProgramPublications& pending_program_commits(GlesProgramWorker& worker);

namespace {
    constexpr std::size_t result_limit = 64U * 1024U * 1024U;

    // These setters cannot change the GLI producer's array or program shadow.
    bool shadow_neutral_setter(std::string_view symbol)
    {
        return symbol == "_glBindTexture" || symbol == "_glEnable" || symbol == "_glDisable" ||
               symbol == "_glScissor" || symbol == "_glViewport" || symbol.starts_with("_glUniform");
    }

    bool generates_names(std::string_view symbol)
    {
        return symbol == "_glGenTextures" || symbol == "_glGenFramebuffers" ||
               symbol == "_glGenFramebuffersOES" || symbol == "_glGenBuffers";
    }

    bool sync_object_call(std::string_view symbol)
    {
        return symbol == "_glFenceSyncAPPLE" || symbol == "_glDeleteSyncAPPLE" ||
               symbol == "_glFenceSync" || symbol == "_glDeleteSync";
    }

    // These setters only change CPU state. Every accepted draw owns its
    // inputs, so they need the store gate, but no framebuffer preparation.
    bool state_setter(std::string_view symbol)
    {
        return shadow_neutral_setter(symbol) || symbol == "_glVertexAttribPointer" ||
               symbol == "_glBindSampler" || symbol == "_glBindBufferBase" ||
               symbol == "_glPolygonOffset" || symbol == "_glClearStencil" ||
               symbol == "_glBlendColor" || symbol == "_glDepthRangef" ||
               symbol == "_glLineWidth" || symbol == "_glVertexAttrib1f" ||
               symbol == "_glVertexAttrib2f" || symbol == "_glVertexAttrib3f" ||
               symbol == "_glVertexAttrib4f" || symbol == "_glBindBuffer" ||
               symbol == "_glPixelStorei" || symbol == "_glClearColor" ||
               symbol == "_glDepthMask" || symbol == "_glStencilMask" ||
               symbol == "_glFrontFace" || symbol == "_glCullFace" ||
               symbol == "_glTexParameteri" || symbol == "_glTexParameterf" ||
               symbol == "_glTexParameterx" || symbol == "_glClientActiveTexture" ||
               symbol == "_glBlendEquation" || symbol == "_glBlendEquationOES" ||
               symbol == "_glBlendEquationSeparate" || symbol == "_glBlendEquationSeparateOES" ||
               symbol == "_glBlendFuncSeparateOES" ||
               symbol == "_glActiveTexture" || symbol == "_glColorMask" ||
               symbol == "_glBindFramebuffer" || symbol == "_glBindFramebufferOES" ||
               symbol == "_glBindRenderbuffer" || symbol == "_glBindRenderbufferOES" ||
               symbol == "_glEnableVertexAttribArray" || symbol == "_glDisableVertexAttribArray" ||
               symbol == "_glBlendFunc" || symbol == "_glBlendFuncSeparate";
    }

    bool reads_framebuffer(std::string_view symbol)
    {
        return symbol == "_glReadPixels" || symbol == "_glCopyTexImage2D" ||
               symbol == "_glCopyTexSubImage2D" ||
               symbol == "_glCopyTexSubImage3D";
    }

    bool presentation(std::string_view symbol)
    {
        return symbol == "-[EAGLContext presentRenderbuffer:]" ||
               symbol == "-[EAGLContext presentRenderbuffer:atTime:]";
    }

    bool program_poll(std::string_view symbol)
    {
        return symbol == "_glClientWaitSync" || symbol == "_glClientWaitSyncAPPLE" ||
            symbol == "_glTestFenceAPPLE" || symbol == "_glTestObjectAPPLE" ||
            symbol == "_glGetSynciv" || symbol == "_glGetSyncivAPPLE";
    }

    bool program_barrier(std::string_view symbol)
    {
        return symbol == "_glFinish" || symbol == "_glFinishFenceAPPLE" ||
            symbol == "_glWaitSync" || symbol == "_glWaitSyncAPPLE" ||
            symbol == "_glFinishObjectAPPLE" || program_poll(symbol);
    }

    // These handlers flush before effects. Draw target/alias changes and
    // MakeCurrent park at their validated preparation boundaries instead.
    PublishSource boundary_source(UserlandHleCall& call)
    {
        const auto symbol = call.symbol();
        if (symbol == "_glFlush")
            return PublishSource::Flush;
        if (program_barrier(symbol) ||
            symbol == "-[EAGLContext attachImage:toCoreSurface:invertedRender:]" ||
            symbol == "-[EAGLContext renderbufferStorage:fromDrawable:]")
            return PublishSource::Target;
        if (symbol.starts_with("_IOSurfaceClient") || symbol.starts_with("_CoreSurfaceClientBuffer"))
            return PublishSource::Cpu;
        if (symbol == "_gliSetInteger")
            return call.argument(1) == eagl_gli::iosurface_attachment
                ? PublishSource::Set38e : PublishSource::Set399;
        if (symbol.starts_with("_glClear"))
            return PublishSource::Clear;
        if (symbol.starts_with("_glDelete") || symbol == "_gliDeleteObject")
            return PublishSource::Delete;
        if (presentation(symbol) || symbol == "_IOMobileFramebufferSwapEnd")
            return PublishSource::Present;
        if (symbol.find("Tex") != symbol.npos || symbol.find("Storage") != symbol.npos)
            return PublishSource::Texture;
        return PublishSource::Global;
    }

    bool flush_boundary(UserlandHleCall& call)
    {
        const auto symbol = call.symbol();
        // GLI scheduling hints, notifications and parameter storage never
        // observe framebuffer pixels. Only these two setters can alter an image.
        if (symbol == "_gliSetInteger") {
            const auto parameter = call.argument(1);
            return parameter == eagl_gli::iosurface_attachment ||
                   parameter == eagl_gli::iosurface_orientation;
        }
        return symbol.starts_with("_IOSurfaceClient") || symbol.starts_with("_CoreSurfaceClientBuffer") ||
               symbol == "_IOMobileFramebufferSwapEnd" ||
               symbol == "_glTexImage2D" || symbol == "_glCompressedTexImage2D" ||
               symbol.starts_with("_glTexStorage") || symbol == "_glTexImageCoreSurfaceAPPLE" ||
               symbol == "-[EAGLContext attachImage:toCoreSurface:invertedRender:]" ||
               program_barrier(symbol) ||
               symbol == "_glGetQueryObjectuiv" ||
               symbol == "_glGetQueryObjectuivEXT" ||
               symbol == "_glGetQueryObjectivEXT" ||
               symbol == "_glFlush" || reads_framebuffer(symbol) ||
               symbol == "_glGetTexImage" || symbol == "_glFinishTextureAPPLE" ||
               symbol == "_glCopyTextureLevelsAPPLE" ||
               symbol == "_glTexSubImage3D" ||
               symbol == "_glCompressedTexSubImage3D" ||
               symbol == "_glCompressedTexSubImage2D" ||
               symbol == "_glTexSubImage2D" || symbol == "_glClear" ||
               symbol == "_glGenerateMipmap" ||
               symbol == "_glGenerateMipmapOES" ||
               symbol == "_glRenderbufferStorage" ||
               symbol == "_glRenderbufferStorageOES" ||
               symbol == "_glRenderbufferStorageMultisample" ||
               symbol == "_glRenderbufferStorageMultisampleAPPLE" ||
               symbol == "_glResolveMultisampleFramebufferAPPLE" ||
               symbol == "_eglSwapBuffers" || symbol == "_eglDestroySurface" ||
               symbol == "_eglDestroyContext" ||
               symbol == "_glDeleteTextures" || symbol == "_glDeleteBuffers" ||
               symbol == "_glDeleteFramebuffersOES" ||
               symbol == "_glDeleteRenderbuffersOES" ||
               symbol == "_glDeleteFramebuffers" ||
               symbol == "_glDeleteRenderbuffers" || presentation(symbol) ||
               symbol == "-[EAGLContext renderbufferStorage:fromDrawable:]";
    }
}

bool OpenGlesHle::binding_live(const RenderTargetBinding& binding) const
{
    if (binding.backing_identifier && (binding.key.owner != 0 ||
            !surface_store_->matches_publication(
                *binding.backing_identifier, binding.key.surface)))
        return false;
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
    const auto level = texture->levels.find(binding.framebuffer_level);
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
    // Validate a pixmap and retain the same publication under one lock.
    // FBOs also need the attachment check in native_target_live().
    if (binding.kind == RenderTargetKind::Pixmap) {
        if (!binding.backing_identifier || !binding.host_surface)
            return { };
        return surface_store_->acquire_transport_lease(
            *binding.backing_identifier, binding.host_surface.get());
    }
    if (!native_target_live(binding))
        return { };
    if (binding.backing_identifier)
        return surface_store_->acquire_transport_lease(
            *binding.backing_identifier, binding.host_surface.get());
    return resources_.texture(binding.framebuffer_texture)
        ->levels.at(binding.framebuffer_level)
        .native_lifetime;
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
        // A retired producer can still reach its ARM fallback after guest_
        // has been replaced. Only the public entry owns the saved bytes.
        if (!call.tail_call_registered(symbol))
            call.resume_original();
        return;
    }
    // The same producer can query errors or change unrelated CPU state
    // without rebuilding the array guards. Never bypass a queued prefix,
    // a busy GLI producer or a setter that could suspend at the store gate.
    const auto name_overlaps_ring = [&] {
        if (!guest_ || !generates_names(symbol))
            return false;
        const auto address = call.argument(1);
        const auto end = address + 4ULL * call.argument(0);
        return end > (1ULL << 32) ||
            (end > guest_->data && address < std::uint64_t { guest_->data } + guest_->capacity());
    };
    const bool error_query = symbol == "_glGetError";
    const bool parameter = symbol == "_gliSetInteger" && !flush_boundary(call);
    const auto idle_producer = [&] {
        const auto& guest = *guest_;
        if (!guest.gli)
            return call.memory().read32(guest.data + 16) == guest.host_read_offset;
        // GLI names its context explicitly, whereas GL wrappers prefix it.
        const auto handle = parameter ? call.argument(0) : call.prefix_argument(0).value_or(0);
        if (!handle || handle != guest.owner_context ||
            guest.owner_tls != call.cpu().cthread_self().value_or(0) ||
            (parameter && dispatch_hle_->context_for_handle(handle) != guest.owner_host_context) ||
            name_overlaps_ring())
            return false;
        // An error query cannot dereference a vertex page or enable draws.
        // Still require the live owner, publication guard and empty cursor.
        std::array<std::uint32_t, 7> prefix;
        return call.memory().copy_out(guest.data, std::as_writable_bytes(std::span { prefix })) &&
            prefix[0] == guest.owner_tls && prefix[1] == handle && prefix[2] == 2 &&
            !prefix[3] && prefix[4] == guest.host_read_offset && (error_query || prefix[6] == 1);
    };
    if (guest_ && guest_->mapping.valid() &&
        (error_query || (guest_->gli && jit_draws_ && !sync_lease_ &&
            retired_guest_programs_.empty() && renderer_lifetime_->active() &&
            (parameter || shadow_neutral_setter(symbol) || generates_names(symbol) || sync_object_call(symbol)))) &&
        guest_->last_header_valid_ && guest_->records.empty() && guest_->waiting.expired() &&
        guest_->owner_processor == call.cpu().processor_id() && !guest_->owner_retired &&
        guest_->owner_stack_page == call.cpu().registers()[13] / AddressSpace::page_size &&
        idle_producer()) {
        await_graphics_call(call, handler);
        if (call.has_pending_completion())
            finish_guest_call(call);
        return;
    }
    if (name_overlaps_ring())
        guest_->last_header_valid_ = false;
    if (guest_frontend_active() && !drain_guest_records(call.memory(), &call, { &handler, true })) {
        if (!call.has_pending_completion())
            set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    // Claim only after draining the previous owner's complete prefix. A
    // factory or a peer query must never redirect an in-flight draw.
    if (guest_ && guest_->gli && guest_->mapping.valid() && call.prefix_argument(0)) {
        auto& guest = *guest_;
        const auto handle = *call.prefix_argument(0);
        const auto processor = call.cpu().processor_id();
        const auto tls = call.cpu().cthread_self().value_or(0);
        const auto stack = call.cpu().registers()[13] >> 12;
        const auto host = dispatch_hle_->context_for_handle(handle);
        const bool transfer = guest.owner_context != handle || guest.owner_host_context != host ||
            guest.owner_processor != processor || guest.owner_tls != tls;
        // A peer starting a pass can bind its program before the first
        // draw. Claim at that boundary so its uniforms can already queue.
        const auto* program = symbol == "_glUseProgram" && transfer
            ? programs_.program(call.argument(0)) : nullptr;
        const bool claim = !guest.owner_context || guest.owner_processor == processor ||
            symbol == "_glDrawElements" || symbol == "_glDrawArrays" ||
            (program && program->linked && !program->delete_pending);
        if (claim && host && (transfer || guest.owner_stack_page != stack)) {
            const AddressSpace::ExclusiveAccess access { call.memory() };
            // Disable the old producer before a live handler can suspend. Never
            // reinterpret a suffix published after the drain as the new owner's.
            if (guest.mapping.valid() && call.memory().read32(guest.data + 12) == 0U &&
                call.memory().read32(guest.data + 16) == guest.host_read_offset &&
                (!transfer || call.memory().write32(guest.data + 8, 0))) {
                if (transfer)
                    guest.last_header_valid_ = false;
                guest.owner_context = handle;
                guest.owner_host_context = *host;
                guest.owner_processor = processor;
                guest.owner_tls = tls;
                guest.owner_stack_page = stack;
                threads_.try_emplace(processor);
            }
        }
    }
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
    } else if ((symbol == "_gliSetInteger" && call.argument(1) == eagl_gli::iosurface_attachment) ||
        symbol == "_glDeleteTextures" || symbol.starts_with("_glDeleteRenderbuffer") ||
        symbol.starts_with("_glRenderbufferStorage") || symbol.starts_with("_glTexStorage") ||
        symbol == "_glTexImage2D" || symbol == "_glCompressedTexImage2D") {
        await_graphics_call(call, [this, handler](UserlandHleCall& ready) {
            handler(ready);
            if (!ready.has_pending_completion())
                discard_replaced_targets(ready);
        });
    } else {
        await_graphics_call(call, handler);
    }
    // Dynarmic engages guest_ when context-first dispatch installs its ring.
    if (!guest_)
        return;
    // Live pointer/buffer/VAO changes and asynchronous work can invalidate
    // the producer's draw eligibility even when its owner hasn't changed.
    finish_guest_call(call);
    // Only offer runner calls once the independent ARM cursor is drained.
    if (guest_frontend_active() || call.has_pending_completion() ||
        (dispatch_hle_->uses_context_first_dispatch() && !call.prefix_argument(0)))
        return;
    if (const auto* context = current_context(call); context && can_batch_state(*context))
        call.allow_register_calls();
}

bool OpenGlesHle::can_batch_state(const ContextState& context)
{
    if (sync_lease_ || !retired_guest_programs_.empty() || !renderer_lifetime_->active())
        return false;
    // Releasing the last binding of a deleted program can suspend for a
    // renderer erase. Other pending programs retain their existing bindings
    // throughout the single-context batch, which cannot delete objects.
    const auto* bound = programs_.program(context.current_program);
    return !bound || !bound->delete_pending;
}

bool OpenGlesHle::should_wait_for_target_allocation(UserlandHleCall& call)
{
    const auto symbol = call.symbol();
    const auto present = presentation(symbol);
    if (!present && symbol != "_glClear" && symbol != "_glDrawArrays" &&
        symbol != "_glDrawElements" && !is_draw_texture(symbol) &&
        !es3_draw(symbol) && !es3_framebuffer_access(symbol) &&
        !reads_framebuffer(symbol) &&
        symbol != "_glResolveMultisampleFramebufferAPPLE" &&
        symbol != "_glFinish" && symbol != "_glFlush")
        return false;
    if (!renderer_lifetime_->awaiting_reclamation())
        return false;
    const auto* context = present ? eagl_context(call) : current_context(call);
    if (!context)
        return false;
    auto framebuffer = context->framebuffers.find(
        reads_framebuffer(symbol) ? context->read_framebuffer
                                  : context->bound_framebuffer);
    if (present) {
        if (call.argument(2) != gles_abi::renderbuffer ||
            !context->bound_renderbuffer)
            return false;
        const auto attached = std::find_if(context->framebuffers.begin(),
            context->framebuffers.end(), [context](const auto& entry) {
                return entry.second.color_attachments[0].renderbuffer ==
                       context->bound_renderbuffer;
            });
        if (attached != context->framebuffers.end())
            framebuffer = attached;
    }
    if (framebuffer == context->framebuffers.end())
        return false;
    const auto& fb = framebuffer->second;
    const auto index = reads_framebuffer(symbol)
                           ? fb.read_buffer - gles_abi::color_attachment0
                       : symbol.starts_with("_glClearBuffer") ? call.argument(1)
                                                              : 0U;
    if (index >= fb.color_attachments.size())
        return false;
    const auto& color = fb.color_attachments[index];
    const auto* texture = std::as_const(resources_).texture(color.texture);
    if (!texture)
        return false;
    const auto found = texture->levels.find(color.image_level());
    if (found == texture->levels.end())
        return false;
    const auto& image = found->second;
    if (image.surface_id || !image.width || !image.height ||
        image.pixel_count() != static_cast<std::uint64_t>(image.width) * image.height)
        return false;
    const auto writable = es3_draw(symbol) || es3_framebuffer_access(symbol) ||
                          symbol == "_glResolveMultisampleFramebufferAPPLE" ||
                          symbol == "_glClear" || symbol == "_glDrawArrays" ||
                          symbol == "_glDrawElements" ||
                          is_draw_texture(symbol);
    return resources_.needs_texture_render_target(
        color.texture, color.image_level(), writable);
}

bool OpenGlesHle::graphics_call_ready(
    UserlandHleCall& call, const GraphicsHandler& handler)
{
    // Error queries observe completed draws and CPU validation only.
    if (call.symbol() == "_glGetError") {
        if (!pending_frame_draws_.empty())
            service_frame_draw(true);
        if (sync_lease_ && sync_lease_->consumed)
            sync_lease_.reset();
        return true;
    }
    // A consumed readback is no longer resident on the worker. Recover it
    // before even a fast draw can sample or overwrite its destination.
    const auto needs_commit = [this] {
        return program_renderer_ && !pending_program_targets_.empty() &&
               !pending_program_commits(*program_renderer_).empty();
    };
    // Defer collecting completed draws until the next observer or core poll.
    if (jit_draws_ && !sync_lease_ && !needs_commit() && retired_guest_programs_.empty() &&
        renderer_lifetime_->active()) {
        // A queued program draw is ordered by the same executor. Reap its
        // successful ticket at admission, or earlier if a failure is visible.
        if ((call.symbol() == "_glDrawElements" || call.symbol() == "_glDrawArrays") &&
            pending_frame_draws_.empty() && (!program_renderer_ || !program_renderer_->errors_ready()) &&
            !should_wait_for_target_allocation(call))
            return !prepare_pixmap_surface(call, handler) && !prepare_texture_target(call, handler);
        // Replay precedes name allocation (BindTexture can claim a name).
        // Successful program draws do not affect these CPU-only stores.
        if (((generates_names(call.symbol()) || sync_object_call(call.symbol())) &&
                pending_frame_draws_.empty() && (!program_renderer_ || !program_renderer_->errors_ready())) ||
            state_setter(call.symbol()) || (call.symbol() == "_gliSetInteger" && !flush_boundary(call)))
            return true;
        if (call.symbol() == "_glUseProgram") {
            // Rebinding an ordinary program only changes CPU state. Dropping
            // the final binding of a deleted program can enqueue an erase.
            const auto* context = current_context(call);
            const auto* bound = context ? programs_.program(context->current_program) : nullptr;
            if (!bound || !bound->delete_pending)
                return true;
        }
    }
    if (jit_draws_ && renderer_lifetime_->active() && !needs_completion_poll() && !needs_commit() &&
        (pending_program_targets_.empty() ||
            (!flush_boundary(call) && !es3_framebuffer_access(call.symbol()) &&
                !call.symbol().starts_with("_glDelete") && call.symbol() != "_gliDeleteObject")) &&
        retired_guest_programs_.empty() &&
        !should_wait_for_target_allocation(call)) {
        return !prepare_pixmap_surface(call, handler) &&
               (call.symbol() == "_glCopyTexSubImage2D" || !prepare_texture_target(call, handler));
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
    // Servicing a cancelled lease above can itself leave a pending copyout.
    if (needs_commit()) {
        await_program_flush(call, handler.retain());
        return false;
    }
    if (!retired_guest_programs_.empty()) {
        erase_host_programs(call, std::exchange(retired_guest_programs_, {}),
            [this, handler = handler.retain()](UserlandHleCall& resumed) {
                await_graphics_call(resumed, handler);
            });
        return false;
    }
    // Native draws own their inputs, so CPU state commands may continue.
    // Consume their core metadata before a target access, image mutation,
    // or lifecycle boundary to release our temporary owner before COW allocation.
    // The context-first delete slot also serves shaders. Only a program
    // deletion needs to flush pending work that may still use the program.
    const auto symbol = call.symbol();
    const bool deleting_program =
        (symbol == "_glDeleteProgram" || symbol == "_gliDeleteObject") &&
        programs_.is_program(call.argument(0));
    if (!pending_frame_draws_.empty()) {
        const auto indexed_draw = symbol == "_glDrawElements";
        if (indexed_draw || symbol == "_glDrawArrays" || is_draw_texture(symbol)) {
            if (const auto predecessor = frame_draw_predecessor(call)) {
                draw(call, indexed_draw, &*predecessor);
                return false;
            }
        }
        // A poll observes the FIFO finish ticket. Waiting for a native
        // draw first would turn availability and timed waits into drains.
        const bool poll = program_poll(symbol) ||
                          (symbol.starts_with("_glGetQueryObject") &&
                              call.argument(1) == 0x8867U);
        const auto target_access =
            deleting_program || (!poll && flush_boundary(call)) || es3_draw(symbol) ||
            es3_framebuffer_access(symbol) || symbol == "_glDrawArrays" ||
            symbol == "_glDrawElements" || is_draw_texture(symbol) ||
            symbol == "_glTexImage2D" || symbol == "_glCompressedTexImage2D" ||
            symbol == "_glTexImageCoreSurfaceAPPLE" ||
            symbol == "_glTexImage3D" || symbol == "_glCompressedTexImage3D" ||
            symbol.starts_with("_glTexStorage") || !symbol.starts_with("_gl");
        const auto dependency = target_access ? frame_draw_dependency() : nullptr;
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
    if (!pending_program_targets_.empty() &&
        (deleting_program || flush_boundary(call) ||
            es3_framebuffer_access(symbol))) {
        if (const auto key = boundary_target(call)) {
            ProgramFlushRetry batch { handler.retain(), {} };
            batch.collect(pending_program_targets_, *key, [&] { return boundary_target(call); });
            await_program_flush(call, std::move(batch), key, boundary_source(call));
            return false;
        }
    }
    // CopyTexSubImage can preserve the destination entirely on the GPU.
    // Its handler performs the ordinary texture preparation on CPU fallback.
    return !prepare_pixmap_surface(call, handler) &&
           (symbol == "_glCopyTexSubImage2D" || !prepare_texture_target(call, handler));
}

bool OpenGlesHle::resident_clear(UserlandHleCall& call, const ContextState& context,
    TargetKey key)
{
    if (!program_renderer_ || !program_renderer_->initialized())
        return false;
    const auto& fb = context.framebuffer_state(context.bound_framebuffer);
    if (!fb.draw_buffers[0] || std::any_of(fb.draw_buffers.begin() + 1,
            fb.draw_buffers.end(), [](auto slot) { return slot != 0; }))
        return false;
    const auto& entry = pending_program_targets_.at(key);
    const auto& binding = entry.binding;
    if (binding.host_surface && binding.host_surface->cpu_generation() > entry.surface_cpu_gen)
        return false;
    if (!context.bound_framebuffer)
        return key == render_target_key(thread(call).draw_surface) && !binding.inverted_vertical;

    // A name can also refer to a different mip or an IOSurface alias.
    // Require the same storage and GL row order before skipping publication.
    const auto& color = fb.color_attachments[0];
    const auto* level = current_framebuffer_level(context);
    if (!level || color.image_level() != binding.framebuffer_level)
        return false;
    if (level->surface_id)
        return level->surface_id == binding.backing_identifier &&
               level->render_target_inverted_vertical == binding.inverted_vertical;
    return level->host_surface && level->host_surface == binding.host_surface &&
           !resources_.needs_texture_render_target(color.texture, color.image_level(), true);
}

std::optional<GlesRenderTargetKey> OpenGlesHle::boundary_target(UserlandHleCall& call)
{
    const auto symbol = call.symbol();
    if (symbol == "_glFlush" || symbol == "_IOMobileFramebufferSwapEnd") {
        // Only externally visible images cross this boundary. Private FBOs
        // remain ordered by the shared program worker until observed.
        for (const auto& [key, entry] : pending_program_targets_) {
            const auto& binding = entry.binding;
            // Pixmaps can have a transport ID without a texture name. Check
            // the actual layer list first. Unknown/default outputs stay visible.
            if (symbol == "_IOMobileFramebufferSwapEnd" && binding.backing_identifier &&
                *binding.backing_identifier && binding.kind != RenderTargetKind::Display &&
                binding.host_surface && scanout_query_) {
                const auto id = *binding.backing_identifier;
                if (id == iokit_abi::mobile_framebuffer_default_surface_id ||
                    scanout_query_(id) || binding.host_surface->presentation_leased() ||
                    binding.host_surface->key() != key)
                    return key;
                continue;
            }
            if (!binding.framebuffer_texture || (binding.backing_identifier &&
                    (symbol != "_glFlush" || !surface_store_->process_private(*binding.backing_identifier))))
                return key;
        }
        return {};
    }
    if (symbol.starts_with("_IOSurfaceClient") || symbol.starts_with("_CoreSurfaceClientBuffer")) {
        // Resolve the host's client identity, never a mutable guest ID field.
        const auto id = surface_clients_ ? surface_clients_->client_surface_id(call.argument(0))
                                         : std::nullopt;
        for (const auto& [key, entry] : pending_program_targets_)
            if (entry.binding.backing_identifier && (!id || entry.binding.backing_identifier == id))
                return key;
        return {};
    }
    const auto texture = [&](std::uint32_t name, bool replacing = false) -> std::optional<TargetKey> {
        if (!name)
            return {};
        for (const auto& [key, target] : pending_program_targets_)
            if ((!replacing || target.binding.backing_identifier) && samples_target(target.binding, name))
                return key;
        return {};
    };
    const auto named = [&](std::uint32_t name) {
        const auto found = texture_names_.find(name);
        return found == texture_names_.end() ? 0U : found->second;
    };
    const bool attach = symbol == "-[EAGLContext attachImage:toCoreSurface:invertedRender:]";
    const bool drawable = symbol == "-[EAGLContext renderbufferStorage:fromDrawable:]";
    auto* context = presentation(symbol) || drawable || attach ? eagl_context(call) : current_context(call);
    if (symbol == "_gliSetInteger") {
        const auto id = dispatch_hle_->context_for_handle(call.argument(0));
        if (!id || !contexts_.contains(*id) || !flush_boundary(call))
            return {};
        context = &contexts_.at(*id);
    }
    const auto buffer = [&](std::uint32_t name) {
        if (!context)
            return 0U;
        const auto& buffers = context->sharegroup->renderbuffers;
        const auto it = buffers.find(name);
        return it == buffers.end() ? 0U : it->second.color_texture;
    };
    if (program_barrier(symbol)) {
        if (!context || pending_program_targets_.empty())
            return {};
        // The GPU timeline spans sharegroups. Publish every covered target
        // before polling it, including targets with unknown submission order.
        if ((symbol == "_glGetSynciv" || symbol == "_glGetSyncivAPPLE") &&
            call.argument(1) != 0x9114U) // SYNC_STATUS
            return {};
        const bool object = symbol == "_glFinishObjectAPPLE" || symbol == "_glTestObjectAPPLE";
        if (symbol == "_glFinish" || (object && call.argument(0) != 0x8a0bU)) // FENCE_APPLE
            return pending_program_targets_.begin()->first;
        std::uint64_t through;
        if (object || symbol == "_glFinishFenceAPPLE" || symbol == "_glTestFenceAPPLE") {
            const auto fence = context->fences.find(call.argument(object ? 1U : 0U));
            if (fence == context->fences.end() || !fence->second)
                return {};
            through = *fence->second;
        } else {
            const auto& syncs = context->sharegroup->syncs;
            const auto sync = syncs.find(call.argument(0));
            if (sync == syncs.end())
                return {};
            through = sync->second;
        }
        for (const auto& [key, entry] : pending_program_targets_)
            if (entry.first_submission <= through)
                return key;
        return {};
    }
    if ((attach || drawable) && !context)
        return {};
    if (symbol == "_glDeleteBuffers" || symbol.starts_with("_glDeleteFramebuffer"))
        return {};
    if (symbol == "_glDeleteTextures" || symbol.starts_with("_glDeleteRenderbuffer")) {
        const auto count = static_cast<std::int32_t>(call.argument(0));
        for (std::int32_t i = 0; i < count; ++i) {
            const auto address = call.argument(1) + 4ULL * static_cast<unsigned>(i);
            if (address > UINT32_MAX)
                break;
            const auto name = call.memory().read32(static_cast<std::uint32_t>(address));
            if (!name)
                break;
            if (auto key = texture(symbol == "_glDeleteTextures" ? named(*name) : buffer(*name), true))
                return key;
        }
        return {};
    }
    if (context && (presentation(symbol) || drawable || symbol.starts_with("_glRenderbufferStorage"))) {
        if (presentation(symbol)) {
            // Match the EAGL present handler's detached-drawable fallback.
            const auto attached = std::ranges::find_if(context->framebuffers, [&](const auto& pair) {
                return pair.second.color_attachments[0].renderbuffer == context->bound_renderbuffer;
            });
            if (attached == context->framebuffers.end() && context->bound_framebuffer)
                return texture(context->framebuffer_state(context->bound_framebuffer).color_attachments[0].texture);
        }
        return texture(buffer(context->bound_renderbuffer), !presentation(symbol) && !drawable);
    }
    if (symbol == "_glCopyTextureLevelsAPPLE") {
        if (auto key = texture(named(call.argument(1))))
            return key;
        return texture(named(call.argument(0)));
    }
    const auto framebuffer = [&](bool read) -> std::optional<TargetKey> {
        const auto name = read ? context->read_framebuffer : context->bound_framebuffer;
        if (!name) {
            const auto key = render_target_key(thread(call).draw_surface);
            return pending_program_targets_.contains(key) ? std::optional { key } : std::nullopt;
        }
        const auto& fb = context->framebuffer_state(name);
        for (auto i = 0U; i < fb.color_attachments.size(); ++i) {
            if (read ? (i != fb.read_buffer - gles_abi::color_attachment0)
                     : (!fb.draw_buffers[i] || (symbol.starts_with("_glClearBuffer") && i != call.argument(1))))
                continue;
            if (auto key = texture(fb.color_attachments[i].texture))
                return key;
        }
        return {};
    };
    const bool blit = symbol == "_glBlitFramebuffer" || symbol == "_glResolveMultisampleFramebufferAPPLE";
    if (context && (reads_framebuffer(symbol) || blit)) {
        if (auto key = framebuffer(true))
            return key;
        if (symbol == "_glReadPixels")
            return {};
    }
    if (context && (blit || symbol == "_glClear" || symbol.starts_with("_glClearBuffer"))) {
        if ((symbol == "_glClear" && !(call.argument(0) & gles_abi::color_buffer_bit)) ||
            (symbol.starts_with("_glClearBuffer") && call.argument(0) != 0x1800U))
            return {};
        const auto key = framebuffer(false);
        if (symbol == "_glClear" && key && resident_clear(call, *context, *key))
            return {};
        return key;
    }
    if (context && (attach || symbol == "_gliSetInteger" || symbol == "_glTexImageCoreSurfaceAPPLE")) {
        auto target = call.argument(0);
        std::optional<std::uint32_t> surface;
        if (symbol == "_gliSetInteger") {
            const bool importing = call.argument(1) == eagl_gli::iosurface_attachment;
            const auto values = call.argument(2);
            std::array<std::uint32_t, 2> words {};
            if (!call.memory().copy_out(values, std::as_writable_bytes(std::span { words })))
                return {};
            target = words[importing ? 1 : 0];
            const auto name = target == gles_abi::renderbuffer
                ? buffer(context->bound_renderbuffer) : active_texture(*context, target);
            if (importing) {
                for (const auto& [key, entry] : pending_program_targets_)
                    if (entry.binding.backing_identifier == words[0])
                        return key;
                return texture(name, true);
            }
            const auto* resource = std::as_const(resources_).texture(name);
            if (resource && resource->levels.contains(0) &&
                (words[1] == 0) == resource->levels.at(0).render_target_inverted_vertical)
                return {};
            return texture(name);
        } else {
            if (attach)
                target = call.argument(2);
            surface = core_surface_identifier(call, call.argument(attach ? 3 : 1));
        }
        if (surface)
            for (const auto& [key, entry] : pending_program_targets_)
                if (entry.binding.backing_identifier == surface)
                    return key;
        if (target == gles_abi::renderbuffer)
            return attach ? framebuffer(false) : texture(buffer(context->bound_renderbuffer));
        return texture(active_texture(*context, target));
    }
    if (context && (symbol.starts_with("_glTex") || symbol.starts_with("_glCompressedTex") ||
            symbol.starts_with("_glCopyTex") || symbol.starts_with("_glGenerateMipmap") ||
            symbol == "_glGetTexImage" || symbol == "_glFinishTextureAPPLE")) {
        const auto target = call.argument(0);
        const bool replace = symbol.starts_with("_glTexStorage") ||
            ((symbol == "_glTexImage2D" || symbol == "_glCompressedTexImage2D") && !call.argument(1));
        return texture(active_texture(*context, target >= gles_abi::cube_positive_x &&
            target <= gles_abi::cube_negative_z ? gles_abi::texture_cube_map : target), replace);
    }
    // Global barriers cover the entire remaining residency table.
    return pending_program_targets_.begin()->first;
}

void OpenGlesHle::await_program_flush(UserlandHleCall& call,
    UserlandHleRegistry::Handler handler, std::optional<TargetKey> target, PublishSource reason)
{
    // Reserve the existing store gate before queue admission as well as GPU
    // execution. A snapshot must not race a new target/name while capacity is
    // unavailable. Only this guest continuation retries its own admission.
    const auto lease = program_wait(call);
    const auto fail = [&](std::uint32_t error) {
        lease->consume();
        fail_program_flush(call, handler, error);
    };
    if (!program_renderer_ || pending_program_targets_.empty())
        return fail(gles_abi::invalid_operation);
    // Successful entries stay in both the batch and the core target table
    // until committed. A failed worker publication has no image to retry.
    const auto commit = [this, reason](ProgramPublications& entries, UserlandHleCall* observer) {
        auto error = gles_abi::no_error;
        std::erase_if(entries, [&](const ProgramPublication& item) {
            const auto it = pending_program_targets_.find(item.key);
            if (it == pending_program_targets_.end()) {
                if (!error)
                    error = gles_abi::invalid_operation;
                return true;
            }
            const auto& binding = it->second.binding;
            bool committed = false;
            bool stale = false;
            try {
                stale = !item.succeeded || !binding_live(binding) ||
                    (item.frame.host_surface && item.frame.host_surface != binding.host_surface) ||
                    (binding.host_surface && !native_target_live(binding));
                if (!stale && item.frame.host_surface) {
                    if (binding.framebuffer_texture)
                        resources_.update_texture_render_target_generation(
                            binding.framebuffer_texture, binding.framebuffer_level);
                    frame_work.published(reason);
                    committed = true;
                } else if (!stale && binding.kind == RenderTargetKind::Framebuffer &&
                           !binding.backing_identifier) {
                    // Private textures need neither a live thread nor guest memory.
                    committed = resources_.commit_texture_render_target(
                        binding.framebuffer_texture, binding.framebuffer_level, item.frame.pixels);
                } else if (!stale && observer) {
                    // Keep the original until guest copyout/presentation succeeds.
                    committed = commit_render_target(*observer, binding, item.frame);
                }
            } catch (const std::bad_alloc&) {
                error = gles_abi::out_of_memory;
            } catch (...) {
                // One failed destination must not skip its siblings.
            }
            if (!committed && !error)
                error = gles_abi::invalid_operation;
            if (!committed && !stale)
                return false;
            if (committed && reason == PublishSource::Evict)
                performance_counters().record_gles_sync(PerfGlesSync::ResidentPublishEvict);
            pending_program_targets_.erase(it);
            return true;
        });
        return error;
    };
    auto& recovery = pending_program_commits(*program_renderer_);
    if (!recovery.empty()) {
        // Retry only the store operation, never the already consumed GPU readback.
        if (const auto error = commit(recovery, &call))
            return fail(error);
        lease->consume();
        return await_graphics_call(call, handler);
    }
    // An untargeted request (for example, fork preparation) covers every
    // resident image. Keep that selection intact across admission retries.
    if (!target) {
        ProgramFlushRetry all { std::move(handler), {} };
        all.keys.reserve(pending_program_targets_.size());
        for (const auto& entry : pending_program_targets_)
            all.keys.push_back(entry.first);
        handler = std::move(all);
    }
    const auto first = target.value_or(pending_program_targets_.begin()->first);
    const auto* retry = handler.target<ProgramFlushRetry>();
    const auto keys = retry ? std::span<const TargetKey> { retry->keys }
                            : std::span<const TargetKey> { &first, 1 };
    struct CommitContext {
        UserlandHleCall* observer {};
        std::uint32_t error {};
    };
    std::shared_ptr<CommitContext> context;
    std::function<void()> complete_core;
    std::shared_ptr<ProgramPublications> batch;
    std::shared_ptr<GlesWorkResult> result;
    std::size_t bytes = 0;
    try {
        batch = std::make_shared<ProgramPublications>();
        batch->reserve(keys.size());
        const bool sharing = program_renderer_->shares_target_with(*renderer_);
        for (const auto key : keys) {
            const auto& entry = pending_program_targets_.at(key);
            const auto& binding = entry.binding;
            std::shared_ptr<void> lifetime;
            if (sharing && binding.host_surface) {
                lifetime = retain_native_target(binding);
                if (!lifetime)
                    return fail(gles_abi::invalid_operation);
            } else {
                const auto pixels = std::uint64_t { entry.size.width } * entry.size.height;
                if (pixels > (result_limit - bytes) / sizeof(std::uint32_t)) {
                    if (batch->empty())
                        return fail(gles_abi::out_of_memory);
                    break; // Re-enter for the remaining CPU frames after credit release.
                }
                bytes += static_cast<std::size_t>(pixels) * sizeof(std::uint32_t);
            }
            batch->push_back({ key, binding.host_surface, std::move(lifetime), {} });
        }
        // Allocate completion state before admission. Only the host batch
        // crosses the FIFO. Cancellation leaves the core observer null.
        context = std::make_shared<CommitContext>();
        complete_core = [this, batch, context, commit, owner = renderer_owner_] {
            if (owner != renderer_owner_ || !program_renderer_) {
                context->error = gles_abi::invalid_operation;
                return;
            }
            context->error = commit(*batch, context->observer);
            if (!batch->empty())
                pending_program_commits(*program_renderer_).swap(*batch);
        };
        result = enqueue_program_publications(*program_renderer_, renderer_, batch, bytes);
    } catch (const std::bad_alloc&) {
        return fail(gles_abi::out_of_memory);
    } catch (const std::exception&) {
        return fail(gles_abi::invalid_operation);
    }
    if (!result) {
        call.suspend_for_host([bytes, batch] {
            for (const auto& item : *batch) {
                const auto writer = item.lifetime ? item.surface->writer() : nullptr;
                if (writer && !writer->ready())
                    return false;
            }
            return gles_host_work_capacity(bytes);
        }, [this, first, reason, handler = std::move(handler)](UserlandHleCall& resumed) {
            await_program_flush(resumed, handler, first, reason);
        });
        return;
    }
    lease->result = result;
    lease->complete_core = std::move(complete_core);
    if (retry) {
        auto resume = std::move(handler.target<ProgramFlushRetry>()->resume);
        handler = std::move(resume);
    }
    try {
        call.suspend_for_host([result] { return result->ready(); },
            [this, result, context, lease, handler = std::move(handler)](UserlandHleCall& resumed) {
                context->observer = &resumed;
                lease->consume();
                context->observer = nullptr;
                try {
                    collect_program_draw_errors();
                } catch (const std::bad_alloc&) {
                    context->error = gles_abi::out_of_memory;
                } catch (...) {
                    if (!context->error)
                        context->error = gles_abi::invalid_operation;
                }
                if (result->succeeded() && !context->error)
                    await_graphics_call(resumed, handler);
                else
                    fail_program_flush(resumed, handler,
                        context->error ? context->error : gles_abi::invalid_operation);
            }, result->ticket());
    } catch (...) {
        // The command is already in the FIFO. If parking the observer fails,
        // the core must still consume its result once the worker finishes.
        lease->cancelled = true;
        throw;
    }
}

void OpenGlesHle::fail_program_flush(UserlandHleCall& call,
    const UserlandHleRegistry::Handler& handler, std::uint32_t error)
{
    set_gl_error(call, error);
    if (call.symbol().starts_with("_IOSurfaceClient") ||
        call.symbol().starts_with("_CoreSurfaceClientBuffer") ||
        call.symbol() == "_IOMobileFramebufferSwapEnd") {
        // Never export, lock or present stale backing bytes after a failed publish.
        call.set_return(call.symbol().ends_with("CreateMachPort") ||
            call.symbol().find("GetBaseAddress") != std::string_view::npos ? 0U : 0xe00002bcU);
        return;
    }
    if (call.symbol() == "_glDeleteProgram" ||
        call.symbol() == "_gliDeleteObject" || call.symbol() == "_glFinish" ||
        call.symbol() == "_glFlush" || reads_framebuffer(call.symbol()) ||
        call.symbol() == "_glGetTexImage" ||
        call.symbol() == "_glCopyTextureLevelsAPPLE" ||
        call.symbol() == "_glTexSubImage3D" ||
        call.symbol() == "_glCompressedTexSubImage3D" ||
        call.symbol() == "_glTexSubImage2D" ||
        call.symbol() == "_glCompressedTexSubImage2D" ||
        call.symbol() == "_glDrawArrays" ||
        call.symbol() == "_glDrawElements" || es3_draw(call.symbol()) ||
        es3_framebuffer_access(call.symbol()) || is_draw_texture(call.symbol()))
        return;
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
    submit_renderer_async(call, binding->key, finish, renderer_lifetime_,
        [this, binding = *binding, owner = renderer_owner_, finish](
            UserlandHleCall& resumed, bool succeeded) {
            if (!succeeded || owner != renderer_owner_ || !binding_live(binding))
                set_gl_error(resumed, gles_abi::invalid_operation);
            else if (finish)
                gpu_.finished = gpu_.submitted;
        });
}

void OpenGlesHle::submit_renderer_async(UserlandHleCall& call,
    GlesRenderTargetKey key, bool finish, std::shared_ptr<void> lifetime,
    std::function<void(UserlandHleCall&, bool)> completed)
{
    submit_host_work_async(call, 0,
        [renderer = renderer_, key, finish, lifetime](DisplayFrame&) {
            if (!finish)
                return renderer->flush(key);
            // A global finish must cover earlier FBOs even when the current
            // target has no backing allocation in the renderer.
            GlesRenderer::FenceProbe probe;
            return renderer->insert_fence(key, probe) && (!probe || probe(true));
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
                          ? enqueue_gles_surface_write(write_target, execute)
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
    // A successful compositor submit drains the same Vulkan command stream.
    // Only the idle executor can certify that no later work intervened.
    if (GlesCopyAssist::compositor_covers_flush(*renderer_)) {
        performance_counters().record_gles_sync(PerfGlesSync::CoveredElided);
        finish(call, true);
        return;
    }
    submit_renderer_async(call, key, false,
        std::move(lifetime), std::move(finish));
}


} // namespace ilemu
