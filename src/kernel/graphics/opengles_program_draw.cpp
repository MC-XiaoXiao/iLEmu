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
#include "graphics/gles_sampler_state.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>

namespace ilemu {

bool OpenGlesHle::prepare_program_attributes(UserlandHleCall& call,
    const ContextState& context, std::uint32_t first,
    GlesProgramDraw& draw) const
{
    auto vertex_count = draw.vertex_count;
    // Small client meshes fit in one word. Retain the sparse mask for
    // larger ranges so holes never cause extra reads from guest memory.
    std::uint64_t mask = 0;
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
        if (guest_draw_ && !first)
            return true;
        if (!guest_draw_ && range > 64)
            referenced.resize(vertex_count);
        for (auto& index : indices) {
            index = static_cast<Index>(index - first);
            if (!referenced.empty())
                referenced[index] = true;
            else if (!guest_draw_)
                mask |= std::uint64_t { 1 } << index;
        }
        return true;
    };
    if (!rebase(draw.indices) || !rebase(draw.indices_u32))
        return false;
    if (static_cast<std::uint32_t>(std::popcount(mask)) == vertex_count)
        mask = 0;
    // An empty mask means every element in the rebased range is used.
    if (!referenced.empty() &&
        referenced.size() <= draw.indices.size() + draw.indices_u32.size() &&
        std::find(referenced.begin(), referenced.end(), false) == referenced.end())
        referenced.clear();
    const auto& arrays = context.vertex_arrays().generic_arrays;
    std::array<std::byte, 512> interleaved;
    std::uint64_t cached_begin {}, cached_end {};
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
            auto client = draw.append_attribute(attribute,
                static_cast<std::size_t>(count) * element_size);
            const bool dense = (!mask && referenced.empty()) || array.divisor;
            if (dense && stride == element_size) {
                if (!call.memory().copy_out(
                        static_cast<std::uint32_t>(start), client))
                    return false;
                continue;
            }
            // A small interleaved mesh usually has several attributes in
            // each record. Read their union once and pack only the fields.
            if (dense && count > 1 && stride > element_size && extent <= interleaved.size()) {
                if (start < cached_begin || start + extent > cached_end) {
                    auto begin = start, end = start + extent;
                    for (const auto& [slot, other] : arrays) {
                        if (!other.enabled || other.buffer || other.stride != stride ||
                            other.divisor != array.divisor)
                            continue;
                        const auto address = std::uint64_t { other.pointer } + std::uint64_t { base } * stride;
                        const auto width = gles_vertex_width(other.type, other.size);
                        if (!width || address >= start + stride || start >= address + stride)
                            continue;
                        begin = std::min(begin, address);
                        end = std::max(end, address + extent - element_size + width);
                    }
                    cached_begin = cached_end = 0;
                    if (end <= (std::uint64_t { 1 } << 32U) && end - begin <= interleaved.size() &&
                        call.memory().copy_out(static_cast<std::uint32_t>(begin),
                            std::span { interleaved }.first(end - begin))) {
                        cached_begin = begin;
                        cached_end = end;
                    }
                }
                if (start >= cached_begin && start + extent <= cached_end) {
                    const auto* source = interleaved.data() + (start - cached_begin);
                    for (std::size_t i = 0; i < count; ++i)
                        std::memcpy(client.data() + i * element_size, source + i * stride, element_size);
                    continue;
                }
            }
            // A failed bulk read is not a GL error. Sparse arrays and
            // padding can cross unmapped gaps between valid elements.
            for (std::uint32_t index = 0; index < count; ++index) {
                if (!array.divisor && ((mask && !(mask & (std::uint64_t { 1 } << index))) ||
                        (!referenced.empty() && !referenced[index])))
                    continue;
                const auto out = client.subspan(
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
        (!guest_->gli || guest_->owner_context) &&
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

bool OpenGlesHle::samples_target(const RenderTargetBinding& binding, std::uint32_t name) const
{
    if (!name)
        return false;
    if (binding.framebuffer_texture == name)
        return true;
    const auto* texture = binding.backing_identifier ? resources_.texture(name) : nullptr;
    return texture && std::ranges::any_of(texture->levels, [&](const auto& image) {
        return image.second.surface_id == binding.backing_identifier;
    });
}

bool OpenGlesHle::direct_sample(const ResidentProgramTarget& entry,
    std::uint32_t name, const GlesResourceStore::Sampler* sampler, PublishSource* reason) const
{
    const auto reject = [&](PublishSource why) {
        if (reason)
            *reason = why;
        return false;
    };
    const auto& src = entry.binding;
    const auto* texture = resources_.texture(name);
    if (src.host_surface && src.host_surface->cpu_generation() > entry.surface_cpu_gen)
        return reject(PublishSource::Stale);
    if (!texture || (texture->target != gles_abi::texture_2d &&
                        texture->target != gles_abi::texture_rectangle_apple))
        return reject(PublishSource::Target);
    if (src.framebuffer_level || !texture->levels.contains(0) || texture->base_level)
        return reject(PublishSource::Level);
    const auto& image = texture->levels.at(0);
    if (image.host_surface != src.host_surface || image.surface_id != src.backing_identifier ||
        (image.host_surface && image.host_surface->gpu_generation() > image.host_generation))
        return reject(PublishSource::Stale);
    if (image.texels || image.width != entry.size.width || image.height != entry.size.height ||
        (image.internal_format != gles_abi::rgba && image.internal_format != gles_abi::bgra_apple &&
            image.internal_format != 0x8058U))
        return reject(PublishSource::Format);
    // Separate sampler objects are available only on the ES3 worker. The
    // image swizzle remains texture state, shared by all aliases of this key.
    const bool separate = program_renderer_ && program_renderer_->supports_feedback_samples(true);
    if (!separate && texture->swizzle != GlesResourceStore::TextureParameters{}.swizzle)
        return reject(PublishSource::Swizzle);
    const auto state = GlesSamplerState::from_parameters(*texture,
        texture->target == gles_abi::texture_rectangle_apple);
    const auto filter = sampler ? sampler->min_filter : state.min_filter;
    if ((sampler ? sampler->compare_mode : texture->compare_mode) != 0)
        return reject(PublishSource::Filter);
    // Extra defined mips are irrelevant for a non-mip filter. A mip filter
    // is equivalent only when the legal pyramid ends at level zero.
    if (filter == gles_abi::nearest || filter == gles_abi::linear)
        return true;
    return (separate && (!texture->max_level ||
                (texture->immutable_format && texture->immutable_levels == 1) ||
                (image.width == 1 && image.height == 1))) || reject(PublishSource::Filter);
}

bool OpenGlesHle::prefer_program_draw(UserlandHleCall& call,
    const ContextState& context, const GlesProgramState::Program& program)
{
    if (pending_program_targets_.empty())
        return false;
    // Inspect attachments without resolving a writable target (which can
    // allocate storage or break a fork-shared image's copy-on-write).
    if (!context.bound_framebuffer) {
        if (pending_program_targets_.contains(render_target_key(threads_.at(draw_issuer(call)).draw_surface)))
            return true;
    } else if (auto fb = context.framebuffers.find(context.bound_framebuffer);
               fb != context.framebuffers.end()) {
        for (auto i = 0U; i < fb->second.draw_buffers.size(); ++i) {
            const auto& color = fb->second.color_attachments[i];
            if (!fb->second.draw_buffers[i] || !color.texture)
                continue;
            for (const auto& [key, entry] : pending_program_targets_)
                if (entry.binding.framebuffer_level == color.image_level() &&
                    samples_target(entry.binding, color.texture))
                    return true;
            break;
        }
    }
    const auto& sampled = program.sampled_units();
    for (std::size_t unit = 0; unit < sampled.size(); ++unit) {
        if (!sampled[unit])
            continue;
        const auto& bindings = context.texture_units[unit];
        for (const auto name : { context.texture_2d(bindings), bindings.bound_texture_rectangle }) {
            if (!name)
                continue;
            for (const auto& [key, entry] : pending_program_targets_)
                if (samples_target(entry.binding, name))
                    return true;
        }
    }
    return false;
}

std::optional<GlesRenderTargetKey> OpenGlesHle::program_draw_flush(
    const RenderTargetBinding& binding, GlesProgramDraw& draw, PublishSource* reason) const
{
    if (pending_program_targets_.empty())
        return {};
    const auto dest = pending_program_targets_.find(binding.key);
    if (dest != pending_program_targets_.end()) {
        const auto& src = dest->second.binding;
        const bool changed = src.host_surface &&
            src.host_surface->cpu_generation() > dest->second.surface_cpu_gen;
        if (changed || src.inverted_vertical != binding.inverted_vertical) {
            if (reason)
                *reason = changed ? PublishSource::Cpu : PublishSource::InversionMismatch;
            return binding.key;
        }
    }
    // Skip empty units once. An IOSurface alias needs just one texture
    // lookup, independent of how many intermediate FBOs are resident.
    const auto bindings = draw.texture_bindings();
    for (std::size_t unit = 0; unit < bindings.size(); ++unit) {
        const auto name = bindings[unit];
        if (!name)
            continue;
        const GlesResourceStore::Texture* texture = nullptr;
        for (const auto& [key, entry] : pending_program_targets_) {
            const auto& src = entry.binding;
            if (name != src.framebuffer_texture) {
                if (!src.backing_identifier)
                    continue;
                if (!texture)
                    texture = resources_.texture(name);
                if (!texture || std::ranges::none_of(texture->levels, [&](const auto& level) {
                        return level.second.surface_id == src.backing_identifier;
                    }))
                    continue;
            }
            if (key == binding.key || unit >= draw.resident_sample_targets.size()) {
                if (reason)
                    *reason = key == binding.key ? PublishSource::Self : PublishSource::Target;
                return key;
            }
            if (!direct_sample(entry, name, draw.samplers[unit] ? &*draw.samplers[unit] : nullptr, reason))
                return key;
            for (std::size_t other = 0; other < unit; ++other) {
                if (draw.resident_sample_targets[other] != key || bindings[other] == name)
                    continue;
                const auto* previous = resources_.texture(bindings[other]);
                const auto* current = resources_.texture(name);
                if (!previous || !current || previous->swizzle != current->swizzle ||
                    !program_renderer_->supports_feedback_samples(true)) {
                    if (reason)
                        *reason = PublishSource::Swizzle;
                    return key;
                }
            }
            draw.resident_sample_targets[unit] = key;
        }
    }
    // A required source publication above also frees a slot. If the table
    // is still full, preserve the inputs this draw can sample directly.
    if (dest == pending_program_targets_.end() &&
        pending_program_targets_.size() >= max_resident_program_targets) {
        const auto& inputs = draw.resident_sample_targets;
        static_assert(max_resident_program_targets >
            std::tuple_size_v<decltype(draw.resident_sample_targets)>);
        auto victim = pending_program_targets_.end();
        for (auto it = pending_program_targets_.begin(); it != pending_program_targets_.end(); ++it) {
            if (victim != pending_program_targets_.end() && it->second.last_used >= victim->second.last_used)
                continue;
            if (std::ranges::find(inputs, it->first) == inputs.end())
                victim = it;
        }
        if (reason)
            *reason = PublishSource::Evict;
        return victim->first;
    }
    return {};
}

void OpenGlesHle::execute_program_draw(UserlandHleCall& call,
    const RenderTargetBinding& binding, DisplayFrame frame,
    GlesProgramDraw&& draw, std::uint32_t mode,
    const GlesRasterState& state, bool indexed)
{
    // A blur pass can read the same intermediate across many subsequent
    // writes. Count those reads in the eviction LRU while the input keys
    // are still core-owned (the worker can add fused samples after enqueue).
    for (const auto key : draw.resident_sample_targets) {
        if (key == TargetKey{})
            continue;
        if (auto source = pending_program_targets_.find(key); source != pending_program_targets_.end())
            source->second.last_used = ++program_target_clock_;
    }
    const bool first = !pending_program_targets_.contains(binding.key);
    if (!first)
        frame.pixels.clear();
    if (program_renderer_->errors_ready())
        collect_program_draw_errors();
    std::shared_ptr<GlesProgramWorker::PreparedDraw> prepared;
    std::size_t bytes = 0;
    try {
        draw.cache_uniforms = true;
        prepared = program_renderer_->prepare_draw(frame, binding.key, std::move(draw),
            mode, state, draw_issuer(call), bytes,
            first, binding.host_surface != nullptr,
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
    const bool fused = !program_renderer_->inputs_ready(prepared);
    submit_program_draw(call, binding, dimensions, std::move(prepared), fused);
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
            prepared, renderer_, binding.host_surface, true);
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

void OpenGlesHle::submit_program_clear(UserlandHleCall& call, TargetKey key,
    std::array<float, 4> color, std::array<bool, 4> mask,
    bool scissor_enabled, std::array<std::int32_t, 4> box)
{
    auto it = pending_program_targets_.find(key);
    try {
        if (!program_renderer_ || it == pending_program_targets_.end()) {
            set_gl_error(call, gles_abi::invalid_operation);
            return;
        }
        if (!program_renderer_->enqueue_clear(key, color, mask, scissor_enabled, box,
                draw_issuer(call))) {
            // Retry only color admission. Depth and stencil already cleared.
            const auto lease = program_wait(call);
            call.suspend_for_host([] { return gles_host_work_capacity(0); },
                [this, lease, key, color, mask, scissor_enabled, box](UserlandHleCall& resumed) {
                    lease->consume();
                    submit_program_clear(resumed, key, color, mask, scissor_enabled, box);
                });
            return;
        }
        if (const auto* context = current_context(call);
            !context || context->sharegroup->identity != it->second.writer_group)
            it->second.writer_group.reset();
        it->second.last_used = ++program_target_clock_;
        performance_counters().record_gles_sync(PerfGlesSync::DeferredClear);
        // A clear advances the GPU timeline but produces no query primitives.
        gpu_.submit(key);
    } catch (const std::bad_alloc&) {
        set_gl_error(call, gles_abi::out_of_memory);
    } catch (const std::exception&) {
        set_gl_error(call, gles_abi::invalid_operation);
    }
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
    // Defer once. A capacity retry already owns its frozen input decision.
    if (fused && !program_renderer_->defer_shared_inputs(prepared, renderer_, binding.host_surface)) {
        prepare_program_inputs(call, binding, dimensions, std::move(prepared));
        return;
    }
    std::shared_ptr<GlesWorkResult> result;
    // Allocate the map node before FIFO admission. A failed capacity probe
    // must leave no visible entry, and an accepted draw cannot be lost to OOM.
    decltype(pending_program_targets_) fresh;
    auto it = pending_program_targets_.find(binding.key);
    try {
        if (it == pending_program_targets_.end()) {
            auto& entry = fresh[binding.key];
            if (binding.host_surface)
                entry.surface_cpu_gen = binding.host_surface->cpu_generation();
        }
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
    record_submitted_draw(call, binding.key);
    performance_counters().record_draw();
    if (!fresh.empty())
        it = pending_program_targets_.insert(fresh.extract(fresh.begin())).position;
    auto& resident = it->second;
    if (!resident.first_submission) {
        resident.first_submission = gpu_.submitted;
        if (const auto* context = current_context(call))
            resident.writer_group = context->sharegroup->identity;
    } else if (const auto* context = current_context(call);
               !context || context->sharegroup->identity != resident.writer_group) {
        resident.writer_group.reset(); // Mixed writers require conservative publication.
    }
    resident.binding = binding;
    resident.size = dimensions;
    resident.last_used = ++program_target_clock_;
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
