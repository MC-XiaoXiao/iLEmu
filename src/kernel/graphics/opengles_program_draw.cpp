// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "foundation/userland_hle.hpp"
#include "graphics/surface_store.hpp"
#include "kernel/opengles_hle.hpp"

#include "graphics/gles_vertex_format.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <new>
#include <stdexcept>

namespace ilemu {

bool OpenGlesHle::prepare_program_attributes(UserlandHleCall& call,
    const ContextState& context, std::uint32_t first,
    GlesProgramDraw& draw) const
{
    auto vertex_count = draw.vertex_count;
    std::vector<bool> referenced;
    const auto rebase = [&]<class Index>(std::vector<Index>& indices) {
        if (indices.empty())
            return true;
        const auto [minimum, maximum] = std::ranges::minmax_element(indices);
        first = *minimum;
        const auto range = static_cast<std::uint64_t>(*maximum) - first + 1U;
        if (range > gles_abi::maximum_resource_bytes)
            return false;
        vertex_count = static_cast<std::uint32_t>(range);
        if (!guest_draw_)
            referenced.resize(vertex_count);
        for (auto& index : indices) {
            index = static_cast<Index>(index - first);
            if (!guest_draw_)
                referenced[index] = true;
        }
        return true;
    };
    if (!rebase(draw.indices) || !rebase(draw.indices_u32))
        return false;
    // An empty mask means every element in the rebased range is used.
    if (!referenced.empty() &&
        referenced.size() <= draw.indices.size() + draw.indices_u32.size() &&
        std::find(referenced.begin(), referenced.end(), false) == referenced.end())
        referenced.clear();
    const auto& arrays = context.vertex_arrays().generic_arrays;
    draw.attributes.reserve(draw.state->attributes.size());
    for (const auto& [name, location] : draw.state->attributes) {
        static_cast<void>(name);
        if (location >= context.current_generic_attributes.size())
            return false;
        auto& attribute = draw.attributes.emplace_back();
        attribute.location = location;
        attribute.value = context.current_generic_attributes[location];
        const auto& current = context.current_integers[location];
        attribute.integer = current.integer;
        attribute.unsigned_int = current.unsigned_int;
        attribute.uvalue = current.words;
        attribute.ivalue =
            std::bit_cast<std::array<std::int32_t, 4>>(current.words);
        const auto found = arrays.find(location);
        if (found == arrays.end() || !found->second.enabled)
            continue;
        const auto& array = found->second;
        attribute.integer = array.integer;
        attribute.divisor = array.divisor;
        const auto count = array.divisor
                               ? 1U + (draw.instance_count - 1U) / array.divisor
                               : vertex_count;
        const auto base = array.divisor ? 0U : first;
        const auto element_size = gles_vertex_width(array.type, array.size);
        if (!element_size || array.size > 4U)
            return false;
        const auto stride = array.stride ? array.stride : element_size;
        const auto start = static_cast<std::uint64_t>(array.pointer) +
                           static_cast<std::uint64_t>(base) * stride;
        const auto extent =
            static_cast<std::uint64_t>(count - 1U) * stride + element_size;
        if (count > gles_abi::maximum_resource_bytes / element_size)
            return false;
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
        } else if (guest_draw_) {
            // Replay has validated and packed all referenced client vertices.
            // Borrow them until prepare_draw snapshots the worker packet, just
            // like a VBO. No per-vertex lookup or temporary client allocation.
            attribute.stride = element_size;
            attribute.buffer = guest_draw_->vertex(
                array, base, element_size, count);
            if (attribute.buffer.empty())
                return false;
        } else {
            if (start > std::numeric_limits<std::uint32_t>::max() ||
                extent > (std::uint64_t { 1 } << 32U) - start)
                return false;
            attribute.stride = element_size;
            attribute.client.resize(
                static_cast<std::size_t>(count) * element_size);
            if (referenced.empty() && stride == element_size) {
                if (!call.memory().copy_out(
                        static_cast<std::uint32_t>(start), attribute.client))
                    return false;
                continue;
            }
            // Read only referenced vertices. Sparse client arrays can cross
            // unmapped gaps, and padding need not be readable guest memory.
            for (std::uint32_t index = 0; index < count; ++index) {
                if (!array.divisor && !referenced.empty() && !referenced[index])
                    continue;
                const auto out = std::span { attribute.client }.subspan(
                    static_cast<std::size_t>(index) * element_size, element_size);
                if (!call.memory().copy_out(static_cast<std::uint32_t>(
                        start + static_cast<std::uint64_t>(index) * stride), out))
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
        static_cast<void>(drain_guest_records(memory, nullptr));
        guest_->disarm(memory);
    }
    cancel_frame_draw(processor);
    // Cancel only the observer. Accepted host work retains its snapshots and
    // host resource references through execution; late results have no copyout.
    if (sync_lease_ && sync_lease_->owner == processor)
        sync_lease_->cancelled = true;
    if (program_renderer_)
        program_renderer_->retire_issuer(processor);
    threads_.erase(processor);
}

void OpenGlesHle::collect_program_draw_errors()
{
    if (!program_renderer_)
        return;
    for (const auto issuer : program_renderer_->collect_errors()) {
        auto& error = threads_[issuer].gl_error;
        if (error == gles_abi::no_error)
            error = gles_abi::invalid_operation;
    }
}

bool OpenGlesHle::program_draw_needs_flush(const RenderTargetBinding& binding,
    std::span<const std::uint32_t> textures) const
{
    if (!pending_program_target_)
        return false;
    const auto& pending = pending_program_target_->binding;
    if (pending.key != binding.key)
        return true;
    for (const auto name : textures) {
        if (name == 0U)
            continue;
        if (name == pending.framebuffer_texture)
            return true;
        const auto* texture = resources_.texture(name);
        if (texture && pending.backing_identifier)
            for (const auto& [level, image] : texture->levels) {
                static_cast<void>(level);
                if (image.surface_id == pending.backing_identifier)
                    return true;
            }
    }
    return false;
}

void OpenGlesHle::execute_program_draw(UserlandHleCall& call,
    const RenderTargetBinding& binding, DisplayFrame frame,
    const GlesProgramDraw& draw, std::uint32_t mode,
    const GlesRasterState& state, bool indexed)
{
    if (pending_program_target_) {
        frame.pixels.clear();
    }
    collect_program_draw_errors();
    std::shared_ptr<GlesProgramWorker::PreparedDraw> prepared;
    std::size_t bytes = 0;
    try {
        prepared = program_renderer_->prepare_draw(frame, binding.key, draw,
            mode, state, draw_issuer(call), bytes,
            !pending_program_target_, binding.host_surface != nullptr,
            *surface_store_);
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
        if (renderer_ && program_renderer_->can_fuse_inputs(
                             prepared, *renderer_, binding.host_surface)) {
            submit_program_draw(
                call, binding, dimensions, std::move(prepared), true);
            return;
        }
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
        result->ticket());
}

void OpenGlesHle::submit_program_draw(UserlandHleCall& call,
    const RenderTargetBinding& binding, DisplayGeometry dimensions,
    std::shared_ptr<GlesProgramWorker::PreparedDraw> prepared, bool fused)
{
    const auto release_admission = [&] {
        if (sync_lease_ && !sync_lease_->consumed &&
            sync_lease_->owner == draw_issuer(call))
            sync_lease_->consume();
    };
    if (!program_renderer_ || !binding_live(binding)) {
        release_admission();
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    std::shared_ptr<GlesWorkResult> result;
    try {
        result = fused ? program_renderer_->enqueue_fused_draw(
                             prepared, renderer_, binding.host_surface)
                       : program_renderer_->enqueue_draw(prepared);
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
            [this, binding, dimensions, prepared, fused](
                UserlandHleCall& resumed) {
                submit_program_draw(
                    resumed, binding, dimensions, prepared, fused);
            });
        return;
    }
    record_submitted_draw(call, binding.key);
    performance_counters().record_draw();
    if (!pending_program_target_)
        pending_program_target_ = PendingProgramTarget { binding,
            DisplayFrame { dimensions.width, dimensions.height, 0, { } } };
    if (GlesProgramWorker::color_outputs(prepared).empty()) {
        release_admission();
        return;
    }
    // Unlike the deferred primary target, the other outputs have no cached
    // host FBO. Publish them together before another guest call can sample
    // an attachment or change its binding.
    const auto lease = program_wait(call);
    lease->result = result;
    call.suspend_for_host([result] { return result->ready(); },
        [this, prepared, result, lease, owner = renderer_owner_](
            UserlandHleCall& resumed) {
            lease->consume();
            auto* context = current_context(resumed);
            if (!context || owner != renderer_owner_ || !result->succeeded())
                return set_gl_error(resumed, gles_abi::invalid_operation);
            for (const auto& output :
                GlesProgramWorker::color_outputs(prepared)) {
                const auto target = resolve_render_target(resumed, *context,
                    false, context->bound_framebuffer, output.slot);
                if (!target || target->host_surface != output.surface ||
                    !native_target_live(*target) ||
                    !commit_render_target(
                        resumed, *target, std::move(*output.frame)))
                    return set_gl_error(resumed, gles_abi::invalid_operation);
            }
        },
        result->ticket());
}

} // namespace ilemu
