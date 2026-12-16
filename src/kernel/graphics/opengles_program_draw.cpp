// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "foundation/userland_hle.hpp"
#include "graphics/surface_store.hpp"
#include "kernel/opengles_hle.hpp"

#include <algorithm>
#include <limits>
#include <new>
#include <stdexcept>

namespace ilemu {

bool OpenGlesHle::prepare_program_attributes(UserlandHleCall& call,
    const ContextState& context, std::uint32_t first,
    GlesProgramDraw& draw) const
{
    auto vertex_count = draw.vertex_count;
    // The largest possible range is 65536 (unsigned short indices).
    auto& referenced = referenced_vertices_;
    referenced.clear();
    if (!draw.indices.empty()) {
        if (draw.maximum_index < draw.minimum_index)
            return false;
        first = draw.minimum_index;
        vertex_count = static_cast<std::uint32_t>(draw.maximum_index) - first + 1U;
        // Both freshly decoded and cached ranges have already been scanned.
        if (first)
            for (auto& index : draw.indices)
                index = static_cast<std::uint16_t>(index - first);
    }
    const auto used = [&](std::uint32_t index) {
        return referenced.empty() ||
            (referenced[index / 64U] & (std::uint64_t { 1 } << (index % 64U)));
    };
    auto& cache = context.draw_cache;
    if (cache.arrays != context.array_revision ||
        cache.attribute_program != draw.program ||
        cache.layout != draw.state->layout_revision) {
        cache.arrays = 0;
        cache.attributes.clear();
        const auto& arrays = context.vertex_arrays().generic_arrays;
        for (const auto& [name, location] : draw.state->attributes) {
            static_cast<void>(name);
            if (location >= context.current_generic_attributes.size())
                return false;
            const auto found = arrays.find(location);
            if (found == arrays.end() || !found->second.enabled) {
                cache.attributes.push_back({ location, {}, 0 });
                continue;
            }
            const auto& array = found->second;
            const auto component_size =
                array.type == gles_abi::float_type || array.type == gles_abi::fixed ? 4U
                : array.type == gles_abi::short_type || array.type == gles_abi::unsigned_short ? 2U
                : array.type == gles_abi::byte || array.type == gles_abi::unsigned_byte ? 1U : 0U;
            if (!component_size || !array.size || array.size > 4U)
                return false;
            cache.attributes.push_back({ location, array, array.size * component_size });
        }
        cache.attribute_program = draw.program;
        cache.arrays = context.array_revision;
        cache.layout = draw.state->layout_revision;
    }
    draw.attributes.resize(cache.attributes.size());
    std::size_t slot = 0;
    for (const auto& [location, array, element_size] : cache.attributes) {
        auto& attribute = draw.attributes[slot++];
        attribute.location = location;
        attribute.value = context.current_generic_attributes[location];
        if (!array.enabled)
            continue;
        const auto stride = array.stride ? array.stride : element_size;
        const auto start = static_cast<std::uint64_t>(array.pointer) +
                           static_cast<std::uint64_t>(first) * stride;
        const auto extent =
            static_cast<std::uint64_t>(vertex_count - 1U) * stride +
            element_size;
        attribute.size = array.size;
        attribute.type = array.type;
        attribute.normalized = array.normalized;
        if (array.buffer) {
            const auto* buffer = resources_.buffer(array.buffer);
            if (!buffer || buffer->mapped_address != 0 ||
                start > buffer->bytes.size() ||
                extent > buffer->bytes.size() - start)
                return false;
            attribute.stride = stride;
            attribute.buffer = std::span { buffer->bytes }.subspan(
                static_cast<std::size_t>(start),
                static_cast<std::size_t>(extent));
        } else {
            if (start > std::numeric_limits<std::uint32_t>::max() ||
                extent > (std::uint64_t { 1 } << 32U) - start)
                return false;
            attribute.client.resize(
                static_cast<std::size_t>(vertex_count) * element_size);
            if (draw.indices.empty() && stride == element_size) {
                if (!call.memory().copy_out(static_cast<std::uint32_t>(start),
                        attribute.client))
                    return false;
                continue;
            }
            // VBO-only draws never need the sparse client-memory bitmap.
            if (!draw.indices.empty() && referenced.empty()) {
                referenced.resize((vertex_count + 63U) / 64U, 0);
                for (const auto index : draw.indices)
                    referenced[index / 64U] |= std::uint64_t { 1 } << (index % 64U);
            }
            // Read only referenced vertices. Sparse client arrays can cross
            // unmapped gaps, and padding need not be readable guest memory.
            for (std::uint32_t next = 0; next < vertex_count;) {
                const auto index = next++;
                if (!used(index))
                    continue;
                if (stride == element_size) {
                    while (next < vertex_count && used(next))
                        ++next;
                }
                if (!call.memory().copy_out(
                        static_cast<std::uint32_t>(
                            start + static_cast<std::uint64_t>(index) * stride),
                        std::span { attribute.client }.subspan(
                            static_cast<std::size_t>(index) * element_size,
                            static_cast<std::size_t>(next - index) * element_size)))
                    return false;
            }
        }
    }
    return true;
}

void OpenGlesHle::retire_thread(std::size_t processor, AddressSpace& memory)
{
    if (guest_ && guest_->attempted && !guest_->owner_retired &&
        guest_->owner_processor == processor) {
        drain_guest_records(memory, nullptr);
        guest_->disarm(memory);
    }
    cancel_frame_draw(processor);
    // Cancel only the observer. Accepted host work retains its snapshots and
    // host resource references through execution; late results have no copyout.
    if (sync_lease_ && sync_lease_->owner == processor)
        sync_lease_->cancelled = true;
    threads_.erase(processor);
}

void OpenGlesHle::collect_program_draw_errors()
{
    if (!program_renderer_)
        return;
    for (const auto& [issuer, code] : program_renderer_->collect_errors()) {
        const auto context = contexts_.find(static_cast<std::uint32_t>(issuer));
        if (context == contexts_.end())
            continue;
        auto& error = context->second.gl_error;
        if (error == gles_abi::no_error)
            error = code;
    }
    for (std::size_t i = pending_targets_.size(); i != 0; --i) {
        auto& target = pending_targets_[i - 1];
        if (program_renderer_->target_failed(target.binding.key)) {
            if (!target.resident || target.clear) {
                // A clear can precede the failed draw or supersede it while
                // queued. In either case only the failed capture is stale.
                target.resident = false;
                program_renderer_->forget_target(target.binding.key);
            } else {
                forget_target(target.binding.key);
            }
        }
    }
}

OpenGlesHle::PendingProgramTarget* OpenGlesHle::pending_target(GlesRenderTargetKey key)
{
    for (auto& pending : pending_targets_)
        if (pending.binding.key == key)
            return &pending;
    return nullptr;
}

OpenGlesHle::PendingProgramTarget* OpenGlesHle::pending_texture(std::uint32_t name)
{
    if (!name || pending_targets_.empty())
        return nullptr;
    const auto* texture = resources_.texture(name);
    if (!texture)
        return nullptr;
    for (const auto& [level, image] : texture->levels) {
        static_cast<void>(level);
        if (image.host_surface)
            if (auto* pending = pending_target(image.host_surface->key()))
                return pending;
        if (image.surface_id)
            for (auto& pending : pending_targets_)
                if (pending.binding.backing_identifier == image.surface_id)
                    return &pending;
    }
    return nullptr;
}

void OpenGlesHle::forget_target(GlesRenderTargetKey key, bool committed)
{
    if (program_renderer_) {
        const auto* pending = pending_target(key);
        const bool transient = pending &&
            gles_target_bytes(pending->frame.width, pending->frame.height) > gles_target_budget;
        program_renderer_->forget_target(key, committed, transient);
    }
    std::erase_if(pending_targets_, [key](const auto& target) {
        return target.binding.key == key;
    });
}

OpenGlesHle::PendingProgramTarget* OpenGlesHle::eviction_candidate(
    GlesRenderTargetKey key, std::uint32_t width, std::uint32_t height)
{
    auto bytes = gles_target_bytes(width, height);
    PendingProgramTarget* oldest = nullptr;
    std::size_t count = 1;
    for (auto& pending : pending_targets_) {
        if (pending.binding.key == key)
            continue;
        ++count;
        bytes += gles_target_bytes(pending.frame.width, pending.frame.height);
        if (!oldest || pending.last_used < oldest->last_used)
            oldest = &pending;
    }
    if (count <= gles_target_count && bytes <= gles_target_budget)
        return nullptr;
    return oldest;
}

OpenGlesHle::PendingProgramTarget* OpenGlesHle::prepare_resident_samples(
    const RenderTargetBinding& binding, const ContextState& context, GlesProgramDraw& draw)
{
    const auto current = [this](const PendingProgramTarget& pending) {
        const auto& surface = pending.binding.host_surface;
        return pending.frame.pixels.empty() && binding_live(pending.binding) &&
               (!surface || (native_target_live(pending.binding) &&
                   !pending.binding.backing_identifier && pending.stamp.succeeded() &&
                   pending.stamp == surface->write_stamp()));
    };
    if (auto* target = pending_target(binding.key)) {
        const auto& prior = target->binding;
        if (!current(*target) || target->issuer.identity != context.identity ||
            prior.host_surface != binding.host_surface ||
            prior.inverted_vertical != binding.inverted_vertical)
            return target;
    }
    for (std::size_t unit = 0; unit < draw.textures.size(); ++unit) {
        const auto name = draw.textures[unit];
        auto* pending = pending_texture(name);
        if (!pending)
            continue;
        const auto& source = pending->binding;
        const auto& texture = *resources_.texture(name);
        const auto base = texture.levels.find(0U);
        // Only ordinary GL-order, level-zero images have the same sampling
        // layout. Feedback, aliased views and mip chains use a frozen copy.
        if (pending->issuer.identity != context.identity ||
            unit >= gles_abi::programmable_texture_unit_count ||
            source.key == binding.key || source.host_surface == binding.host_surface ||
            (source.backing_identifier && source.backing_identifier == binding.backing_identifier) ||
            !source.inverted_vertical || !current(*pending) ||
            base == texture.levels.end() || base->second.host_surface != source.host_surface ||
            (base->second.surface_id && surface_store_->texture_source(
                *base->second.surface_id).client_written))
            return pending;
        const auto sampler = GlesSamplerState::from_parameters(texture.parameters, false);
        if (texture.levels.size() != 1 && sampler.min_filter != gles_abi::nearest &&
            sampler.min_filter != gles_abi::linear)
            return pending;
        for (const auto& previous : draw.resident_samples)
            if (previous.key == source.key && previous.sampler != sampler)
                return pending;
        if (!pending->resident) {
            // A clear can be sampled before its first draw. Initialize it
            // in this FIFO without capturing either image through the CPU.
            if (!pending->clear || !program_renderer_ || !draw.state)
                return pending;
            try {
                GlesProgramDraw clear;
                clear.program = draw.program;
                clear.state = draw.state;
                clear.clear = *pending->clear;
                clear.stencil_attachment = source.stencil_attachment;
                GlesRasterState raster;
                raster.render_target_inverted_vertical = source.inverted_vertical;
                auto frame = pending->frame;
                frame.host_surface = source.host_surface;
                std::size_t bytes = 0;
                auto packet = program_renderer_->prepare_draw(frame, source.key,
                    std::move(clear), gles_abi::triangles, raster, pending->issuer.handle,
                    bytes, AttachmentInitMode::Clear, true, *surface_store_, renderer_);
                if (!packet || !program_renderer_->enqueue_draw(packet))
                    return pending;
                pending->resident = true;
            } catch (const std::exception&) {
                // No work was admitted. The native fill remains valid.
                return pending;
            }
        }
        draw.resident_samples.push_back({ unit, source.key, sampler });
        draw.textures[unit] = 0; // Omit this unit from CPU snapshots and credits.
        pending->last_used = ++target_use_sequence_;
    }
    return nullptr;
}

void OpenGlesHle::execute_program_draw(UserlandHleCall& call,
    const RenderTargetBinding& binding, DisplayFrame frame,
    GlesProgramDraw&& draw, std::uint32_t mode,
    const GlesRasterState& state, bool indexed)
{
    if (binding.host_surface)
        frame.host_surface = binding.host_surface;
    auto init = AttachmentInitMode::Load;
    if (const auto* pending = pending_target(binding.key)) {
        frame.pixels.clear();
        init = pending->resident ? AttachmentInitMode::Continue : AttachmentInitMode::Clear;
        if (!pending->resident)
            draw.clear = *pending->clear;
    }
    std::shared_ptr<GlesProgramWorker::PreparedDraw> prepared;
    std::size_t bytes = 0;
    try {
        prepared = program_renderer_->prepare_draw(frame, binding.key, std::move(draw),
            mode, state, context_handle(call), bytes,
            init, binding.host_surface != nullptr, *surface_store_, renderer_);
    } catch (const std::bad_alloc&) {
        set_gl_error(call, gles_abi::out_of_memory);
        return;
    } catch (const std::length_error&) {
        set_gl_error(call, gles_abi::out_of_memory);
        return;
    } catch (const std::exception&) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    if (!prepared) {
        // No immutable payload or command was accepted. Release temporary
        // attribute views/frame data on return; preparation may safely restart
        // from frozen scalar ABI after credit becomes available.
        const auto lease = program_wait(call);
        call.suspend_for_host(
            [bytes] { return gles_draw_preparation_capacity(bytes); },
            [this, lease, indexed](UserlandHleCall& resumed) {
                lease->consume();
                this->draw(resumed, indexed);
            });
        return;
    }
    const DisplayGeometry dimensions { frame.width, frame.height };
    if (!program_renderer_->inputs_ready(prepared)) {
        prepare_program_inputs(call, binding, dimensions, std::move(prepared));
        return;
    }
    submit_program_draw(call, binding, dimensions, std::move(prepared));
}

void OpenGlesHle::prepare_program_inputs(UserlandHleCall& call,
    const RenderTargetBinding& binding, DisplayGeometry dimensions,
    std::shared_ptr<GlesProgramWorker::PreparedDraw> prepared)
{
    const auto lease = program_wait(call);
    if (!program_renderer_ || !binding_live(binding)) {
        lease->consume();
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    std::shared_ptr<GlesWorkResult> result;
    try {
        result = program_renderer_->enqueue_input_readback(
            prepared, renderer_, binding.host_surface);
    } catch (const std::bad_alloc&) {
        lease->consume();
        set_gl_error(call, gles_abi::out_of_memory);
        return;
    } catch (...) {
        lease->consume();
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    if (!result) {
        call.suspend_for_host(
            [this, prepared] {
                return !program_renderer_ ||
                       program_renderer_->draw_capacity(prepared);
            },
            [this, binding, dimensions, prepared](UserlandHleCall& resumed) {
                prepare_program_inputs(resumed, binding, dimensions, prepared);
            });
        return;
    }
    lease->result = result;
    call.suspend_for_host([result] { return result->ready(); },
        [this, binding, dimensions, prepared, lease](UserlandHleCall& resumed) {
            if (!program_renderer_ || !binding_live(binding)) {
                lease->consume();
                set_gl_error(resumed, gles_abi::invalid_operation);
                return;
            }
            try {
                program_renderer_->complete_inputs(prepared, resources_);
                lease->result.reset();
            } catch (const std::bad_alloc&) {
                lease->consume();
                set_gl_error(resumed, gles_abi::out_of_memory);
                return;
            } catch (...) {
                lease->consume();
                set_gl_error(resumed, gles_abi::invalid_operation);
                return;
            }
            // Keep the process graphics gate until draw admission. The packet
            // already owns attributes/uniforms/textures; do not replay draw().
            submit_program_draw(resumed, binding, dimensions, prepared);
        },
        result->sequence());
}

void OpenGlesHle::submit_program_draw(UserlandHleCall& call,
    const RenderTargetBinding& binding, DisplayGeometry dimensions,
    std::shared_ptr<GlesProgramWorker::PreparedDraw> prepared)
{
    const auto release_admission = [&] {
        if (sync_lease_ && !sync_lease_->consumed &&
            sync_lease_->owner == call.cpu().processor_id())
            sync_lease_->consume();
    };
    if (!program_renderer_ || !binding_live(binding)) {
        release_admission();
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    std::shared_ptr<GlesWorkResult> result;
    try {
        if (binding.backing_identifier)
            result = program_renderer_->enqueue_draw(prepared, binding.host_surface,
                retain_native_target(binding), renderer_);
        else
            result = program_renderer_->enqueue_draw(prepared);
    } catch (const std::bad_alloc&) {
        release_admission();
        set_gl_error(call, gles_abi::out_of_memory);
        return;
    } catch (const std::exception&) {
        release_admission();
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    if (!result) {
        static_cast<void>(program_wait(call));
        call.suspend_for_host(
            [this, prepared] {
                return !program_renderer_ ||
                       program_renderer_->draw_capacity(prepared);
            },
            [this, binding, dimensions, prepared](UserlandHleCall& resumed) {
                submit_program_draw(resumed, binding, dimensions, prepared);
            });
        return;
    }
    performance_counters().record_draw();
    if (binding.backing_identifier) {
        release_admission();
        const auto lease = program_wait(call);
        lease->result = result;
        lease->complete_core = [this, result, binding] {
            if (result->succeeded() && binding.framebuffer_texture &&
                binding_live(binding) && native_target_live(binding))
                resources_.update_texture_render_target_generation(binding.framebuffer_texture, 0U);
            collect_program_draw_errors();
        };
        call.suspend_for_host([result] { return result->ready(); },
            [lease](UserlandHleCall&) { lease->consume(); }, result->sequence());
        return;
    }
    auto* target = pending_target(binding.key);
    if (!target) {
        const auto handle = context_handle(call);
        target = &pending_targets_.emplace_back();
        target->binding = binding;
        target->frame.width = dimensions.width;
        target->frame.height = dimensions.height;
        target->issuer = { handle, contexts_.at(handle).identity };
        if (binding.host_surface)
            target->stamp = binding.host_surface->write_stamp();
    }
    target->resident = true;
    target->last_used = ++target_use_sequence_;
    if (gles_target_bytes(dimensions.width, dimensions.height) > gles_target_budget) {
        release_admission();
        await_program_flush(call, [](UserlandHleCall&) {}, FlushScope::Context, binding.key);
        return;
    }
    release_admission();
}

} // namespace ilemu
