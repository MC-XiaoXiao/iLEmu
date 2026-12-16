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
    boost::container::small_vector<std::uint64_t, 2> referenced;
    if (!draw.indices.empty()) {
        if (draw.maximum_index < draw.minimum_index)
            return false;
        first = draw.minimum_index;
        vertex_count = static_cast<std::uint32_t>(draw.maximum_index) - first + 1U;
        for (auto& index : draw.indices) {
            if (index < first || index > draw.maximum_index)
                return false;
            index = static_cast<std::uint16_t>(index - first);
        }
    }
    const auto used = [&](std::uint32_t index) {
        return referenced.empty() ||
            (referenced[index / 64U] & (std::uint64_t { 1 } << (index % 64U)));
    };
    draw.attributes.reserve(draw.state->attributes.size());
    const auto& arrays = context.vertex_arrays().generic_arrays;
    for (const auto& [name, location] : draw.state->attributes) {
        static_cast<void>(name);
        if (location >= context.current_generic_attributes.size())
            return false;
        auto& attribute = draw.attributes.emplace_back();
        attribute.location = location;
        attribute.value = context.current_generic_attributes[location];
        const auto found = arrays.find(location);
        if (found == arrays.end() || !found->second.enabled)
            continue;
        const auto& array = found->second;
        const auto component_size =
            array.type == gles_abi::float_type || array.type == gles_abi::fixed
                ? 4U
            : array.type == gles_abi::short_type ||
                    array.type == gles_abi::unsigned_short
                ? 2U
            : array.type == gles_abi::byte ||
                    array.type == gles_abi::unsigned_byte
                ? 1U
                : 0U;
        if (!component_size || !array.size || array.size > 4U)
            return false;
        const auto element_size = array.size * component_size;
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
    if (pending_program_target_ &&
        program_renderer_->target_failed(pending_program_target_->binding.key))
        pending_program_target_.reset();
}

bool OpenGlesHle::program_draw_needs_flush(const RenderTargetBinding& binding,
    std::span<const std::uint32_t> textures) const
{
    if (!pending_program_target_)
        return false;
    const auto& pending = pending_program_target_->binding;
    if (pending.key != binding.key || pending.host_surface != binding.host_surface ||
        pending.inverted_vertical != binding.inverted_vertical ||
        pending.stencil_attachment != binding.stencil_attachment)
        return true;
    for (const auto name : textures) {
        if (name == 0U)
            continue;
        if (name == pending.framebuffer_texture)
            return true;
        if (!pending.backing_identifier)
            continue;
        if (const auto* texture = resources_.texture(name))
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
    GlesProgramDraw&& draw, std::uint32_t mode,
    const GlesRasterState& state, bool indexed)
{
    collect_program_draw_errors();
    if (pending_program_target_)
        frame.pixels.clear();
    std::shared_ptr<GlesProgramWorker::PreparedDraw> prepared;
    std::size_t bytes = 0;
    try {
        prepared = program_renderer_->prepare_draw(frame, binding.key, std::move(draw),
            mode, state, context_handle(call), bytes,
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
    if (!pending_program_target_) {
        const auto handle = context_handle(call);
        pending_program_target_ = PendingProgramTarget { binding,
            DisplayFrame { dimensions.width, dimensions.height, 0, { } },
            { handle, contexts_.at(handle).identity } };
    }
    release_admission();
}

} // namespace ilemu
