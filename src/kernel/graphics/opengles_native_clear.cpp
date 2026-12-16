// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/opengles_hle.hpp"

#include "foundation/address_space.hpp"
#include "graphics/gles_rasterizer.hpp"
#include "graphics/surface_store.hpp"

#include <algorithm>
#include <new>
#include <stdexcept>
#include <utility>

namespace ilemu {

bool OpenGlesHle::complete_combined_clear(const ContextState& context, std::uint32_t mask,
    std::uint32_t width, std::uint32_t height) const
{
    return complete_color_clear(context, mask, width, height) &&
        (!(mask & gles_abi::depth_buffer_bit) || context.depth_mask) &&
        (!(mask & gles_abi::stencil_buffer_bit) || (context.stencil_mask & 255U) == 255U);
}

bool OpenGlesHle::complete_color_clear(const ContextState& context, std::uint32_t mask,
    std::uint32_t width, std::uint32_t height) const
{
    using namespace gles_abi;
    if (!width || !height ||
        !(mask & color_buffer_bit) ||
        (mask & ~(color_buffer_bit | depth_buffer_bit | stencil_buffer_bit)) ||
        !std::ranges::all_of(context.color_mask, [](bool enabled) { return enabled; }))
        return false;
    if (!context.enabled_capabilities.contains(scissor_test))
        return true;
    const auto box = context.raster_box(context.scissor_box);
    return box[0] <= 0 && box[1] <= 0 &&
           static_cast<std::int64_t>(box[0]) + box[2] >= width &&
           static_cast<std::int64_t>(box[1]) + box[3] >= height;
}

void OpenGlesHle::commit_full_clear(const RenderTargetBinding& binding)
{
    if (binding.framebuffer_texture && binding_live(binding) && native_target_live(binding))
        resources_.texture(binding.framebuffer_texture)->levels.at(0).publication_failed = false;
}

void OpenGlesHle::defer_clear(UserlandHleCall& call, const RenderTargetBinding& binding,
    const ContextState& context, std::uint32_t argb)
{
    auto* target = pending_target(binding.key);
    if (!target)
        target = &pending_targets_.emplace_back();
    const auto size = binding.host_surface->descriptor();
    target->binding = binding;
    const auto fb = context.framebuffers.find(context.bound_framebuffer);
    target->binding.stencil_attachment = fb != context.framebuffers.end() &&
                                        fb->second.stencil_renderbuffer != 0;
    target->frame.pixels.clear();
    target->frame.width = size.width;
    target->frame.height = size.height;
    target->issuer = { context_handle(call), context.identity };
    target->last_used = ++target_use_sequence_;
    target->stamp = binding.host_surface->write_stamp();
    target->resident = false;
    target->clear = GlesProgramDraw::Clear { argb };
    performance_counters().record_gles_sync(PerfGlesSync::DeferredClear);
}

struct OpenGlesHle::NativeClear {
    struct Work {
        std::shared_ptr<void> credit, lifetime;
        std::shared_ptr<GlesRenderer> renderer;
        std::shared_ptr<HostSurface> target, source;
        std::shared_ptr<void> source_lifetime;
        bool flip { };
        HostRectangle rectangle;
        DisplayFrame frame;
        GlesRenderTargetKey key;
        std::array<bool, 4> color_mask { true, true, true, true };
        std::optional<std::array<std::int32_t, 4>> scissor;
        bool inverted { };
        std::uint32_t color { };
        bool filled { }, fallback_ready { };

        bool full_overwrite() const
        {
            if (!target || source)
                return false;
            const auto extent = target->descriptor();
            return rectangle == HostRectangle { 0, 0, extent.width, extent.height };
        }

        bool execute(DisplayFrame& output)
        {
            if (!target) {
                DisplayFrame pixels;
                if (frame.host_surface) {
                    if (!renderer->read_surface(*frame.host_surface, pixels))
                        return false;
                } else {
                    pixels = std::move(frame);
                }
                if (!renderer->synchronize(pixels, key))
                    return false;
                clear_gles_frame(pixels, color, color_mask, scissor, inverted);
                renderer->invalidate(key);
                output = std::move(pixels);
                return true;
            }
            const auto encoder = renderer->create_command_encoder();
            if (encoder)
                target->begin_mutation();
            if (source) {
                // Linear filtering at the center of each 2x2 sample block
                // averages all four channels without fragment blending.
                auto input = rectangle;
                if (flip)
                    input.y = static_cast<std::int32_t>(
                        target->descriptor().height - rectangle.height) - input.y;
                input.x *= 2;
                input.y *= 2;
                input.width *= 2;
                input.height *= 2;
                filled = encoder && encoder->copy(source, target, input,
                    rectangle, HostCompositeMode::Copy, 0xff, HostFilter::Linear,
                    flip ? HostRotation::FlipVertical : HostRotation::Identity);
                return filled;
            }
            filled = encoder && encoder->fill(target, rectangle, color);
            if (!filled) {
                // Preserve the existing CPU fallback without a driver call
                // from its core writeback. A stale CPU shadow still fails.
                renderer->invalidate(target->key());
                fallback_ready = true;
            }
            return filled;
        }
    };
    std::shared_ptr<Work> work;
    RenderTargetBinding binding;
    std::uint64_t owner { };
    AddressSpace::MappingObservation mapping;
    std::uint32_t base { }, size { };
    std::size_t result_bytes { };
    std::shared_ptr<const GlesWorkCompletion> previous_writer;
    std::shared_ptr<GlesWorkResult> result;
    std::shared_ptr<SyncLease> lease;
};

void OpenGlesHle::clear_frame_async(UserlandHleCall& call,
    const RenderTargetBinding& binding, std::uint32_t color,
    std::array<bool, 4> color_mask,
    std::optional<std::array<std::int32_t, 4>> scissor)
try {
    constexpr std::size_t limit = 64U * 1024U * 1024U;
    const auto geometry =
        binding.display_surface
            ? DisplayGeometry { binding.display_surface->width,
                  binding.display_surface->height }
        : binding.pixmap_surface
            ? DisplayGeometry { binding.pixmap_surface->width,
                  binding.pixmap_surface->height }
        : display_ ? display_->geometry()
                   : DisplayGeometry { };
    const auto count =
        static_cast<std::uint64_t>(geometry.width) * geometry.height;
    constexpr auto metadata = sizeof(NativeClear) + sizeof(NativeClear::Work);
    if (!count)
        return set_gl_error(call, gles_abi::invalid_operation);
    if (count > (limit - metadata) / sizeof(std::uint32_t))
        return set_gl_error(call, gles_abi::out_of_memory);
    const auto bytes = metadata + static_cast<std::size_t>(count) * 4U;
    auto credit = reserve_gles_host_preparation(bytes);
    if (!credit) {
        const auto lease = program_wait(call);
        call.suspend_for_host(
            [bytes] { return gles_host_preparation_capacity(bytes); },
            [this, lease, binding, owner = renderer_owner_, color, color_mask,
                scissor](UserlandHleCall& resumed) {
                lease->consume();
                if (owner != renderer_owner_ || !binding_live(binding)) {
                    set_gl_error(resumed, gles_abi::invalid_operation);
                    return;
                }
                clear_frame_async(resumed, binding, color, color_mask, scissor);
            });
        return;
    }
    auto frame = !binding.display_surface && !binding.pixmap_surface && display_
                     ? std::optional { display_->capture_frame() }
                     : render_target(call, binding);
    if (!frame)
        return set_gl_error(call, gles_abi::invalid_operation);
    auto pending = std::make_shared<NativeClear>();
    pending->work = std::make_shared<NativeClear::Work>();
    auto& work = *pending->work;
    work.credit = std::move(credit);
    work.lifetime = renderer_lifetime_;
    work.renderer = renderer_;
    work.frame = std::move(*frame);
    work.key = binding.key;
    work.color = color;
    work.color_mask = color_mask;
    work.scissor = scissor;
    work.inverted = binding.inverted_vertical;
    pending->binding = binding;
    pending->owner = renderer_owner_;
    pending->result_bytes = static_cast<std::size_t>(count) * 4U;
    pending->lease = program_wait(call);
    await_native_clear(call, std::move(pending));
} catch (const std::bad_alloc&) {
    set_gl_error(call, gles_abi::out_of_memory);
} catch (const std::length_error&) {
    set_gl_error(call, gles_abi::out_of_memory);
} catch (const std::invalid_argument&) {
    set_gl_error(call, gles_abi::invalid_operation);
}

void OpenGlesHle::write_native_async(UserlandHleCall& call,
    const RenderTargetBinding& binding, HostRectangle rectangle,
    std::uint32_t color, const RenderTargetBinding* source)
try {
    auto pending = std::make_shared<NativeClear>();
    pending->work = std::make_shared<NativeClear::Work>();
    const auto work = pending->work;
    pending->binding = binding;
    pending->owner = renderer_owner_;
    work->renderer = renderer_;
    work->target = binding.host_surface;
    work->rectangle = rectangle;
    work->color = color;
    if (source) {
        work->source = source->host_surface;
        work->source_lifetime = retain_native_target(*source);
        if (!work->source_lifetime)
            return set_gl_error(call, gles_abi::invalid_operation);
        work->flip = source->inverted_vertical != binding.inverted_vertical;
    }
    if (binding.backing_identifier) {
        work->lifetime = surface_store_->acquire_transport_lease(
            *binding.backing_identifier);
        const auto backing = surface_store_->find(*binding.backing_identifier);
        if (!backing)
            return set_gl_error(call, gles_abi::invalid_operation);
        pending->base = backing->base;
        pending->size = backing->allocation_size;
        pending->mapping = call.memory().observe_mapping(
            pending->base, pending->size);
    } else {
        work->lifetime = resources_.texture(binding.framebuffer_texture)
                             ->levels.at(0U).native_lifetime;
    }
    if (!work->lifetime)
        return set_gl_error(call, gles_abi::invalid_operation);
    auto complete = [this, work, binding, owner = pending->owner] {
        if (work->filled && owner == renderer_owner_ && binding_live(binding) &&
            binding.framebuffer_texture && native_target_live(binding)) {
            resources_.update_texture_render_target_generation(
                binding.framebuffer_texture, 0U);
            if (work->full_overwrite()) {
                forget_target(binding.key);
                commit_full_clear(binding);
            }
        }
        // Do not make the next private writable lookup COW solely because
        // this completed call still holds its temporary native owner.
        work->source_lifetime.reset();
        work->lifetime.reset();
    };
    pending->lease = program_wait(call);
    pending->lease->complete_core = std::move(complete);
    await_native_clear(call, std::move(pending));
} catch (const std::bad_alloc&) {
    set_gl_error(call, gles_abi::out_of_memory);
} catch (const std::invalid_argument&) {
    set_gl_error(call, gles_abi::invalid_operation);
}

void OpenGlesHle::await_native_clear(
    UserlandHleCall& call, std::shared_ptr<NativeClear> pending)
try {
    if (pending->owner != renderer_owner_ || !binding_live(pending->binding)) {
        pending->lease->cancelled = true;
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const auto work = pending->work;
    if (!pending->result) {
        constexpr auto bytes = sizeof(NativeClear) + sizeof(NativeClear::Work);
        if (!work->credit) {
            work->credit = reserve_gles_host_preparation(bytes);
            if (!work->credit) {
                call.suspend_for_host(
                    [] { return gles_host_preparation_capacity(bytes); },
                    [this, pending](UserlandHleCall& resumed) {
                        await_native_clear(resumed, pending);
                    });
                return;
            }
        }
        const auto source = work->source ? work->source : work->frame.host_surface;
        auto execute = [work](DisplayFrame& output) {
            return work->execute(output);
        };
        if (work->target) {
            pending->previous_writer = work->target->writer();
            pending->result =
                enqueue_gles_surface_write(work->target, std::move(execute),
                    {}, {}, nullptr, work->full_overwrite(), true);
        } else {
            pending->result = enqueue_gles_host_work(
                pending->result_bytes, std::move(execute));
        }
        if (!pending->result) {
            call.suspend_for_host(
                [target = work->target, bytes = pending->result_bytes] {
                    const auto writer = target ? target->writer() : nullptr;
                    return (!writer || writer->ready()) &&
                           gles_host_work_capacity(bytes);
                },
                [this, pending](UserlandHleCall& resumed) {
                    await_native_clear(resumed, pending);
                });
            return;
        }
        if (source)
            source->record_read(pending->result->completion());
        pending->lease->result = pending->result;
    }
    const auto result = pending->result;
    auto complete = [this, pending](UserlandHleCall& resumed) {
        const auto commit = [&] {
            if (pending->owner != renderer_owner_ ||
                !binding_live(pending->binding))
                return false;
            const auto completed = pending->work;
            if (!completed->target) {
                if (!pending->result->succeeded() ||
                    !commit_render_target(resumed, pending->binding,
                        std::move(pending->result->frame)))
                    return false;
            } else if (!pending->result->succeeded()) {
                if (!completed->fallback_ready)
                    return false;
                if (pending->binding.backing_identifier) {
                    const auto backing = surface_store_->find(
                        *pending->binding.backing_identifier);
                    if (!backing || backing->base != pending->base ||
                        backing->allocation_size != pending->size ||
                        !pending->mapping.valid())
                        return false;
                }
                auto snapshot = completed->target->snapshot_cpu(
                    PerfCpuMapReason::SoftwareFallback);
                if (!completed->full_overwrite() && snapshot.gpu_generation > snapshot.cpu_generation)
                    return false;
                auto& frame = snapshot.frame;
                const auto rectangle = completed->rectangle;
                for (std::uint32_t row = 0; row < rectangle.height; ++row) {
                    const auto begin = frame.pixels.data() +
                        (static_cast<std::size_t>(rectangle.y) + row) *
                            frame.width + static_cast<std::size_t>(rectangle.x);
                    std::fill_n(begin, rectangle.width, completed->color);
                }
                // Keep the failed ticket in place until the CPU commit.
                // Encoder acquisition can also have restored its predecessor.
                const auto writer = completed->target->writer();
                if ((writer != pending->result->completion() && writer != pending->previous_writer) ||
                    !native_target_live(pending->binding) ||
                    !commit_render_target(resumed, pending->binding, std::move(frame)))
                    return false;
                if (completed->full_overwrite()) {
                    forget_target(pending->binding.key);
                    commit_full_clear(pending->binding);
                    if (pending->previous_writer && !pending->previous_writer->succeeded())
                        pending->previous_writer.reset();
                }
                completed->target->abandon_write(writer, std::move(pending->previous_writer));
            }
            return true;
        };
        try {
            if (!commit())
                set_gl_error(resumed, gles_abi::invalid_operation);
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
        std::move(complete), result->sequence());
} catch (const std::bad_alloc&) {
    pending->lease->cancelled = true;
    set_gl_error(call, gles_abi::out_of_memory);
} catch (...) {
    pending->lease->cancelled = true;
    set_gl_error(call, gles_abi::invalid_operation);
}

} // namespace ilemu
