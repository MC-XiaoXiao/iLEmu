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
#include <iterator>
#include <limits>
#include <new>
#include <stdexcept>

namespace ilemu {

bool OpenGlesHle::prepare_program_attributes(UserlandHleCall& call,
    const ContextState& context, std::uint32_t first,
    GlesProgramDraw& draw) const
{
    auto vertex_count = draw.vertex_count;
    // Avoid touching unmapped holes in live client arrays. Keep the
    // common sparse index ranges inline, with a spill for larger meshes.
    bool sparse_mask = false;
    std::array<std::uint64_t, 8> sparse;
    std::vector<bool> referenced;
    const auto rebase = [&]<class Index>(std::vector<Index>& indices) {
        if (indices.empty())
            return true;
        // decode() already scanned and bounded this immutable client index
        // payload while validating its vertex snapshot. VBOs still need the
        // normal scan because no client range was certified for them.
        if (guest_draw_ && guest_draw_->indexed_vertices && !guest_draw_->indices.empty()) {
            first = guest_draw_->first;
            vertex_count = guest_draw_->indexed_vertices;
            if (first)
                for (auto& index : indices)
                    index = static_cast<Index>(index - first);
            return true;
        }
        // Four consecutive vertices in any triangle order need no sparse
        // mask. Check every index, including the full 32-bit upper bound.
        if (indices.size() == 6) {
            const auto low = static_cast<std::uint32_t>(*std::min_element(indices.begin(), indices.end()));
            unsigned mask = 0;
            for (auto index : indices) {
                const auto offset = static_cast<std::uint32_t>(index) - low;
                if (offset >= 4) {
                    mask = 0;
                    break;
                }
                mask |= 1U << offset;
            }
            if (mask == 15) {
                first = low;
                vertex_count = 4;
                if (low)
                    for (auto& index : indices)
                        index = static_cast<Index>(index - low);
                return true;
            }
        }
        const auto [minimum, maximum] = std::ranges::minmax_element(indices);
        first = *minimum;
        const auto range = static_cast<std::uint64_t>(*maximum) - first + 1U;
        if (range > gles_abi::maximum_resource_bytes)
            return false;
        vertex_count = static_cast<std::uint32_t>(range);
        // VBO snapshots copy a contiguous range. Sparse masks are used
        // only to avoid touching unreferenced live client addresses.
        const bool live_client = !guest_draw_ && std::ranges::any_of(
            context.vertex_arrays().generic_arrays, [](const auto& entry) {
                return entry.second.enabled && !entry.second.buffer && !entry.second.divisor;
            });
        if (!live_client) {
            if (first)
                for (auto& index : indices)
                    index = static_cast<Index>(index - first);
            return true;
        }
        if (range > sparse.size() * 64) {
            referenced.resize(vertex_count);
            for (auto& index : indices) {
                index = static_cast<Index>(index - first);
                referenced[index] = true;
            }
            return true;
        }
        // Initialize only the used words, and only for live client reads.
        const auto words = (vertex_count + 63U) / 64U;
        std::fill_n(sparse.begin(), words, 0);
        for (auto& index : indices) {
            index = static_cast<Index>(index - first);
            sparse[index / 64] |= std::uint64_t { 1 } << (index % 64);
        }
        unsigned used = 0;
        for (unsigned i = 0; i < words; ++i)
            used += static_cast<unsigned>(std::popcount(sparse[i]));
        sparse_mask = used != vertex_count;
        return true;
    };
    if ((!draw.indices.empty() && !draw.indices_u32.empty()) ||
        !rebase(draw.indices) || !rebase(draw.indices_u32))
        return false;
    // An empty mask means every element in the rebased range is used.
    if (!referenced.empty() &&
        referenced.size() <= draw.indices.size() + draw.indices_u32.size() &&
        std::find(referenced.begin(), referenced.end(), false) == referenced.end())
        referenced.clear();
    const auto& arrays = context.vertex_arrays().generic_arrays;
    // Only live client arrays read guest memory. Keep sparse and interleaved
    // reads in one snapshot, without interrupting carriers for VBOs or replay.
    std::optional<AddressSpace::ExclusiveAccess> client_access;
    std::array<std::byte, 2048> interleaved;
    std::uint64_t cached_begin {}, cached_end {};
    const GlesResourceStore::Buffer* vertex_buffer = nullptr;
    draw.attributes.reserve(draw.state->attributes.size());
    auto next_array = arrays.begin();
    for (const auto& [name, location] : draw.state->attributes) {
        static_cast<void>(name);
        if (location >= context.current_generic_attributes.size())
            return false;
        auto& attribute = draw.attributes.emplace_back();
        attribute.location = location;
        // Consecutive attribute locations are common in CA's quads. Walk
        // those declarations once, retaining lookup for sparse/reflected order.
        const auto found = next_array != arrays.end() && next_array->first == location
            ? next_array : arrays.find(location);
        if (found != arrays.end())
            next_array = std::next(found);
        if (found == arrays.end() || !found->second.enabled) {
            attribute.value = context.current_generic_attributes[location];
            const auto& current = context.current_integers[location];
            attribute.integer = current.integer;
            attribute.unsigned_int = current.unsigned_int;
            attribute.uvalue = current.words;
            attribute.ivalue = std::bit_cast<std::array<std::int32_t, 4>>(current.words);
            continue;
        }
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
            if (!vertex_buffer || vertex_buffer->name != array.buffer)
                vertex_buffer = resources_.buffer(array.buffer);
            if (!vertex_buffer || vertex_buffer->mapped_address != 0 ||
                start > vertex_buffer->bytes.size() ||
                extent > vertex_buffer->bytes.size() - start)
                return false;
            attribute.stride = stride;
            attribute.buffer = std::span { vertex_buffer->bytes }.subspan(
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
            if (!client_access && !call.memory().owns_exclusive_access())
                client_access.emplace(call.memory());
            const bool dense = (!sparse_mask && referenced.empty()) || array.divisor;
            if (dense && stride == element_size) {
                // Adjacent position and UV arrays often share a guest page.
                // Copy their exact union once under this draw's exclusion.
                // Never read a gap, a disabled field or an unused vertex.
                if (count == 4 && arrays.size() == 2 && draw.state->attributes.size() == 2 &&
                    !array.divisor && !cached_end) {
                    const auto& other = found == arrays.begin() ? *std::next(found) : *arrays.begin();
                    const auto& a = other.second;
                    const auto width = gles_vertex_width(a.type, a.size);
                    const auto address = std::uint64_t { a.pointer } + std::uint64_t { base } * width;
                    const auto other_end = address + count * width;
                    if (a.enabled && !a.buffer && !a.divisor && width && (!a.stride || a.stride == width) &&
                        (address == start + extent || other_end == start) &&
                        other_end <= (std::uint64_t { 1 } << 32U) &&
                        std::ranges::any_of(draw.state->attributes,
                            [&](const auto& entry) { return entry.second == other.first; })) {
                        const auto begin = std::min(address, start);
                        const auto end = std::max(other_end, start + extent);
                        if (end - begin <= interleaved.size() &&
                            call.memory().copy_out(static_cast<std::uint32_t>(begin),
                                std::span { interleaved }.first(end - begin))) {
                            cached_begin = begin;
                            cached_end = end;
                        }
                    }
                }
                if (start >= cached_begin && start + extent <= cached_end) {
                    std::memcpy(client.data(), interleaved.data() + (start - cached_begin), client.size());
                    continue;
                }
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
            const auto used = [&](std::uint32_t index) {
                return dense || (sparse_mask
                    ? (sparse[index / 64] & (std::uint64_t { 1 } << (index % 64))) != 0
                    : referenced[index]);
            };
            for (std::uint32_t index = 0; index < count;) {
                const auto begin = index++;
                if (!used(begin))
                    continue;
                // Adjacent referenced indices form one checked read. Never
                // bridge a hole in a sparse client array or stride padding.
                if (stride == element_size)
                    while (index < count && used(index))
                        ++index;
                const auto out = client.subspan(
                    static_cast<std::size_t>(begin) * element_size,
                    static_cast<std::size_t>(index - begin) * element_size);
                if (!call.memory().copy_out(static_cast<std::uint32_t>(
                        start + static_cast<std::uint64_t>(begin) * stride), out))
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
        auto& guest = *guest_;
        const bool drained = drain_guest_records(memory, nullptr);
        // The GLI table is process-wide, even when QuartzCore replaces its
        // render thread. Retire a quiescent producer without detaching the
        // installed table. The next context-first call must claim it anew.
        const AddressSpace::ExclusiveAccess access { memory };
        if (drained && guest.gli && guest.mapping.valid() && guest.header_guard.valid() &&
            guest.records.empty() && guest.waiting.expired() && !guest.pending.ready &&
            memory.read32(guest.data + 12) == 0U &&
            memory.read32(guest.data + 16) == guest.host_read_offset &&
            memory.write32(guest.data + 8, 0) && memory.write32(guest.data + 24, 0)) {
            guest.last_header_valid_ = false;
            guest.owner_context = guest.owner_host_context = guest.owner_tls = guest.owner_stack_page = 0;
            guest.index_pages = {};
            guest.vertex_pages = {};
            guest.last_guarded_pages_.clear();
            memory.guard_readable_pages(guest.mapping, guest.data + 24, {});
        } else {
            guest.disarm(memory);
        }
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
    const GlesResourceStore::Texture* texture, const GlesResourceStore::Sampler* sampler,
    PublishSource* reason) const
{
    const auto reject = [&](PublishSource why) {
        if (reason)
            *reason = why;
        return false;
    };
    const auto& src = entry.binding;
    if (!texture || (texture->target != gles_abi::texture_2d &&
                        texture->target != gles_abi::texture_rectangle_apple))
        return reject(PublishSource::Target);
    const auto level = texture->levels.find(0);
    if (src.framebuffer_level || level == texture->levels.end() || texture->base_level)
        return reject(PublishSource::Level);
    const auto& image = level->second;
    if (image.host_surface != src.host_surface || image.surface_id != src.backing_identifier)
        return reject(PublishSource::Stale);
    if (image.host_surface) {
        const auto versions = image.host_surface->generations();
        if (versions.cpu > entry.surface_cpu_gen || versions.gpu > image.host_generation)
            return reject(PublishSource::Stale);
    }
    if (image.texels || image.width != entry.size.width || image.height != entry.size.height ||
        (image.internal_format != gles_abi::rgba && image.internal_format != gles_abi::bgra_apple &&
            image.internal_format != 0x8058U))
        return reject(PublishSource::Format);
    // Separate sampler objects are available only on the ES3 worker. The
    // image swizzle remains texture state, shared by all aliases of this key.
    const bool separate = program_renderer_ && program_renderer_->supports_feedback_samples(true);
    if (!separate && texture->swizzle != GlesResourceStore::TextureParameters{}.swizzle)
        return reject(PublishSource::Swizzle);
    const auto filter = sampler ? sampler->min_filter :
        GlesSamplerState::from_parameters(*texture, texture->target == gles_abi::texture_rectangle_apple).min_filter;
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
#if defined(__ANDROID__)
    // A simple opening layer dispatched to the fixed renderer changes the
    // Vulkan revision before the first GLSL layer or blur sampler can reuse
    // it. Start ordinary private texture passes on the same EGL FIFO too.
    // Inspect only existing storage, as for the resident check below.
    const auto start_pass = [&] {
        if (!jit_draws_ || !pending_frame_draws_.empty() || !program_renderer_ ||
            !program_renderer_->initialized() || !program_renderer_->contains(context.current_program) ||
            !program_renderer_->shares_target_with(*renderer_) || program.interface_profile.framebuffer_fetch ||
            (context.bound_framebuffer && !context.framebuffers.contains(context.bound_framebuffer)))
            return false;
        const auto& fb = context.framebuffer_state(context.bound_framebuffer);
        if (!fb.draw_buffers[0] || std::any_of(fb.draw_buffers.begin() + 1, fb.draw_buffers.end(),
                [](auto slot) { return slot != 0; }))
            return false;
        const auto* level = context.bound_framebuffer ? current_framebuffer_level(context) : nullptr;
        const auto& color = fb.color_attachments[0];
        if (level && !level->surface_id && !color.renderbuffer && !color.image_level() &&
            !level->texels && (level->internal_format == gles_abi::rgba ||
                level->internal_format == gles_abi::bgra_apple || level->internal_format == 0x8058U)) {
            const auto* texture = std::as_const(resources_).texture(color.texture);
            if (texture && texture->target == gles_abi::texture_2d &&
                (!level->host_surface || (!level->host_surface->presentation_leased() &&
                    level->host_surface->work_succeeded())))
                return true;
        }
        const auto* pixmap = context.bound_framebuffer ? nullptr : current_pixmap_surface(call);
        const auto id = level ? level->surface_id : pixmap ? pixmap->backing_identifier : std::nullopt;
        if (!id)
            return false;
        const auto backing = surface_store_->layer_source(*id);
        if (!backing || backing->provenance.client_memory)
            return false;
        const auto& surface = backing->surface;
        if (!surface || (level && level->host_surface != surface) ||
            pending_program_targets_.contains(surface->key()) ||
            surface->descriptor().kind != PerfSurfaceKind::CoreSurface ||
            !surface->scanout_presentation_sequence() || surface->presentation_leased() ||
            !surface->work_succeeded())
            return false;
        return backing->provenance.publication_sequence == surface->key().surface;
    };
#else
    constexpr auto start_pass = [] { return false; };
#endif
    // A new eligible attachment has no alias to resolve to choose this
    // path. The draw still validates all aliases before encoding samples.
    if (start_pass())
        return true;
    if (pending_program_targets_.empty())
        return false;
    // Inspect attachments without resolving a writable target (which can
    // allocate storage or break a fork-shared image's copy-on-write).
    if (!context.bound_framebuffer) {
        const auto issuer = threads_.find(draw_issuer(call));
        if (issuer != threads_.end() &&
            pending_program_targets_.contains(render_target_key(issuer->second.draw_surface)))
            return true;
    } else if (auto fb = context.framebuffers.find(context.bound_framebuffer);
               fb != context.framebuffers.end()) {
        for (auto i = 0U; i < fb->second.draw_buffers.size(); ++i) {
            const auto& color = fb->second.color_attachments[i];
            if (!fb->second.draw_buffers[i] || !color.texture)
                continue;
            // The usual continuation already has an exact native key.
            // Keep the alias search for replaced or CPU-backed attachments.
            if (const auto* image = framebuffer_level(context, context.bound_framebuffer, i);
                image && image->host_surface) {
                const auto it = pending_program_targets_.find(image->host_surface->key());
                if (it != pending_program_targets_.end() &&
                    it->second.binding.framebuffer_level == color.image_level() &&
                    samples_target(it->second.binding, color.texture))
                    return true;
            }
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
    const auto first = pending_program_targets_.begin();
    const auto dest = first->first == binding.key ? first : pending_program_targets_.find(binding.key);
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
    if (dest != pending_program_targets_.end() && pending_program_targets_.size() == 1 &&
        !dest->second.binding.backing_identifier) {
        // A private destination has no transport aliases. Only explicit
        // feedback on the very same texture can require publication.
        const auto texture = dest->second.binding.framebuffer_texture;
        if (!texture || std::ranges::find(bindings, texture) == bindings.end())
            return {};
        if (reason)
            *reason = PublishSource::Self;
        return binding.key;
    }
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
            if (!texture)
                texture = resources_.texture(name);
            if (!direct_sample(entry, texture, draw.samplers[unit] ? &*draw.samplers[unit] : nullptr, reason))
                return key;
            for (std::size_t other = 0; other < unit; ++other) {
                if (draw.resident_sample_targets[other] != key || bindings[other] == name)
                    continue;
                const auto* previous = resources_.texture(bindings[other]);
                if (!previous || previous->swizzle != texture->swizzle ||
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
    if (dest == pending_program_targets_.end()) {
        bool full = pending_program_targets_.size() >= max_resident_program_targets;
#if defined(__ANDROID__)
        // Charge the incoming color image too. ProgramFlushRetry temporarily
        // removes selected victims, so recomputing here accounts for each one
        // exactly once, including mandatory source publications.
        if (!full) {
            auto remaining = resident_program_pixel_budget;
            const auto charge = [&](const auto& size) {
                const auto pixels = std::uint64_t { size.width } * size.height;
                if (pixels > remaining)
                    return false;
                remaining -= pixels;
                return true;
            };
            if (binding.host_surface)
                full = !charge(binding.host_surface->descriptor());
            else if (binding.display_surface)
                full = !charge(*binding.display_surface);
            else if (binding.pixmap_surface)
                full = !charge(*binding.pixmap_surface);
            else if (display_)
                full = !charge(display_->geometry());
            for (const auto& [key, resident] : pending_program_targets_) {
                if (full || !charge(resident.size)) {
                    full = true;
                    break;
                }
            }
        }
#endif
        if (!full)
            return {};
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
        // Byte pressure can leave only sampled inputs. Publish the oldest
        // before retrying the draw through the ordinary texture path.
        if (victim == pending_program_targets_.end())
            victim = std::ranges::min_element(pending_program_targets_, {},
                [](const auto& entry) { return entry.second.last_used; });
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
    const auto sampled_units = std::min(draw.texture_bindings().size(), draw.resident_sample_targets.size());
    for (const auto key : std::span { draw.resident_sample_targets }.first(sampled_units)) {
        if (key == TargetKey{})
            continue;
        if (auto source = pending_program_targets_.find(key); source != pending_program_targets_.end())
            source->second.last_used = ++program_target_clock_;
    }
    const bool first = pending_program_targets_.empty() ||
        (pending_program_targets_.begin()->first != binding.key && !pending_program_targets_.contains(binding.key));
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
    auto complete = [this, binding, dimensions, prepared, lease](UserlandHleCall& resumed) {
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
    };
    if (result->ready()) {
        // Drop the local result credit before admitting the draw.
        result.reset();
        return complete(call);
    }
    call.suspend_for_host([result] { return result->ready(); }, std::move(complete), result->ticket());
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
    // Admission cannot re-enter the serial core. Reserve the node in
    // place and roll it back on rejection, including exceptional exits.
    auto it = pending_program_targets_.end();
    bool inserted = false;
    const auto rollback = [&] {
        if (inserted)
            pending_program_targets_.erase(it);
    };
    try {
        it = pending_program_targets_.begin();
        if (it == pending_program_targets_.end() || it->first != binding.key) {
            const auto entry = pending_program_targets_.try_emplace(binding.key);
            it = entry.first;
            inserted = entry.second;
        }
        if (inserted && binding.host_surface)
            it->second.surface_cpu_gen = binding.host_surface->cpu_generation();
        result = program_renderer_->enqueue_draw(prepared);
    } catch (const std::bad_alloc&) {
        rollback();
        release_admission();
        set_gl_error(call, gles_abi::out_of_memory);
        return;
    } catch (const std::exception&) {
        rollback();
        release_admission();
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    } catch (...) {
        rollback();
        release_admission();
        throw;
    }
    if (!result) {
        rollback();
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
    const auto* writer = current_context(call);
    if ((!guest_draw_ || guest_draw_->arguments.empty()) && call.symbol() == "_glClear") {
        // As with enqueue_clear, a first clear advances only the timeline.
        gpu_.submit(binding.key);
        performance_counters().record_gles_sync(PerfGlesSync::DeferredClear);
    } else {
        if (writer && writer->active_queries.empty())
            gpu_.submit(binding.key);
        else
            record_submitted_draw(call, binding.key);
        performance_counters().record_draw();
    }
    auto& resident = it->second;
    if (!resident.first_submission) {
        resident.first_submission = gpu_.submitted;
        if (writer)
            resident.writer_group = writer->sharegroup->identity;
    } else if (!writer || writer->sharegroup->identity != resident.writer_group) {
        resident.writer_group.reset(); // Mixed writers require conservative publication.
    }
    // The map key fixes the physical image, but a different attachment
    // or IOSurface alias can name it. Avoid shared_ptr traffic only on an
    // exact continuation of the same framebuffer binding.
    const auto& prior = resident.binding;
    if (inserted || binding.kind != RenderTargetKind::Framebuffer || prior.kind != binding.kind ||
        prior.framebuffer_texture != binding.framebuffer_texture || prior.framebuffer_level != binding.framebuffer_level ||
        prior.host_surface != binding.host_surface || prior.backing_identifier != binding.backing_identifier ||
        prior.inverted_vertical != binding.inverted_vertical || prior.premultiplied != binding.premultiplied)
        resident.binding = binding;
    resident.size = dimensions;
    resident.last_used = ++program_target_clock_;
    // An individual legal attachment can exceed the entire residency
    // budget. It must still render, but cannot stay deferred between draws.
    std::optional<TargetKey> oversized;
#if defined(__ANDROID__)
    if (std::uint64_t { dimensions.width } * dimensions.height > resident_program_pixel_budget)
        oversized = binding.key;
#endif
    if (GlesProgramWorker::color_outputs(prepared).empty()) {
        release_admission();
        if (oversized)
            await_program_flush(call, [](UserlandHleCall&) {}, oversized, PublishSource::Evict);
        return;
    }
    // Unlike the deferred primary target, the other outputs have no cached
    // host FBO. Publish them together before another guest call can sample
    // an attachment or change its binding.
    const auto lease = program_wait(call);
    lease->result = result;
    call.suspend_for_host([result] { return result->ready(); },
        [this, prepared, result, lease, oversized, owner = renderer_owner_](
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
            if (oversized)
                await_program_flush(resumed, [](UserlandHleCall&) {}, oversized, PublishSource::Evict);
        },
        result->ticket());
}

} // namespace ilemu
