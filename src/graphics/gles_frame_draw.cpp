// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "graphics/gles_frame_draw.hpp"

#include "graphics/display.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "graphics/gles_resources.hpp"
#include "graphics/surface_store.hpp"

#include <algorithm>
#include <array>
#include <stdexcept>
#include <utility>

namespace ilemu {
namespace {
    constexpr std::size_t payload_limit = 64U * 1024U * 1024U;
    // A sampled name can be bound on multiple units. The immutable
    // snapshot, physical ownership and FIFO read registration are per image.
    struct SampledTextures {
        std::array<std::uint32_t, gles_abi::texture_unit_count> names;
        std::size_t count { };

        void collect(const GlesRasterState& raster)
        {
            for (const auto& unit : raster.texture_units) {
                if (unit.enabled && unit.texture &&
                    std::ranges::find(view(), unit.texture) == view().end())
                    names[count++] = unit.texture;
            }
        }

        [[nodiscard]] std::span<const std::uint32_t> view() const
        {
            return std::span { names }.first(count);
        }
    };
}

struct GlesFrameDraw::State {
    // Credit outlives every owned input container.
    std::shared_ptr<void> credit;
    std::shared_ptr<void> native_lifetime;
    std::shared_ptr<HostSurface> source;
    std::shared_ptr<HostSurfacePresentationLease> source_lease;
    DisplayFrame frame;
    HostSurfaceKey target;
    std::vector<GlesRasterVertex> vertices;
    GlesResourceStore textures;
    SampledTextures sampled;
    std::shared_ptr<SurfaceTransportLease> first_transport;
    std::vector<std::shared_ptr<SurfaceTransportLease>> extra_transports;
    GlesRasterState raster;
    std::uint32_t mode { };
    std::size_t result_bytes { };
};

GlesFrameDraw::GlesFrameDraw(std::shared_ptr<State> state)
    : state_ { std::move(state) }
{
}

bool GlesFrameDraw::can_snapshot(const DisplayFrame& frame)
{
    return !frame.read_pixels && frame.width && frame.height &&
           (frame.host_surface
                   ? frame.pixels.empty()
                   : frame.pixels.size() ==
                         static_cast<std::uint64_t>(frame.width) * frame.height);
}

std::optional<GlesFrameDraw> GlesFrameDraw::prepare(const DisplayFrame& frame,
    HostSurfaceKey target, std::vector<GlesRasterVertex>&& vertices,
    std::uint32_t mode, const GlesRasterState& raster,
    const SurfaceStore& surfaces, std::size_t& bytes, bool native_target,
    std::shared_ptr<void> native_lifetime)
{
    if (!can_snapshot(frame) ||
        (native_target &&
            (!frame.host_surface || !native_lifetime ||
                frame.host_surface->key() != target)) ||
        (!native_target && frame.host_surface && !frame.presentation_lease))
        throw std::invalid_argument {
            "GLES draw requires live surface ordering"
        };
    bytes = sizeof(State);
    const auto add = [&](std::size_t size, std::size_t count = 1) {
        if (size && count > (payload_limit - bytes) / size)
            throw std::length_error { "GLES frame draw exceeds 64 MiB" };
        bytes += size * count;
    };
    const auto pixels = frame.host_surface && !native_target
                            ? static_cast<std::uint64_t>(frame.width) *
                                  frame.height
                            : frame.pixels.size();
    add(sizeof(std::uint32_t), pixels);
    add(sizeof(GlesRasterVertex), vertices.capacity());
    SampledTextures sampled { };
    if (raster.resources)
        sampled.collect(raster);
    const auto names = sampled.view();
    const bool has_textures = !names.empty();
    // Input image ownership and reader ordering are independent of whether
    // the destination is a native surface or an owned CPU result frame.
    constexpr auto content = GlesResourceStore::TextureSnapshot::NativeImages;
    std::size_t transports = 0;
    if (has_textures)
        add(1, raster.resources->texture_snapshot_bytes(
                   names, payload_limit, content));
    if (has_textures)
        for (const auto name : names) {
            const auto* texture = raster.resources->texture(name);
            if (!texture)
                continue;
            for (const auto& [level, image] : texture->levels) {
                static_cast<void>(level);
                if (image.surface_id) {
                    add(sizeof(std::shared_ptr<SurfaceTransportLease>) +
                        8U * sizeof(void*));
                    ++transports;
                }
            }
        }
    auto credit = reserve_gles_host_preparation(bytes);
    if (!credit)
        return { };
    auto state = std::make_shared<State>();
    state->credit = std::move(credit);
    state->native_lifetime = std::move(native_lifetime);
    state->sampled = sampled;
    if (transports > 1)
        state->extra_transports.reserve(transports - 1);
    // No reader callback or guest-owned view crosses the queue. Native
    // Destinations retain their owner; display input retains its content lease.
    state->frame = DisplayFrame { frame.width, frame.height, 0, frame.pixels,
        native_target ? frame.host_surface : nullptr };
    if (!native_target) {
        state->source = frame.host_surface;
        state->source_lease = frame.presentation_lease;
    }
    state->target = target;
    state->vertices = std::move(vertices);
    if (has_textures) {
        state->textures = raster.resources->snapshot_textures(names, content);
        for (const auto name : names) {
            const auto* texture = state->textures.texture(name);
            if (!texture)
                continue;
            for (const auto& [level, image] : texture->levels) {
                static_cast<void>(level);
                if (!image.host_surface)
                    continue;
                if (image.surface_id) {
                    auto transport = surfaces.acquire_transport_lease(
                        *image.surface_id, image.host_surface.get());
                    if (!transport)
                        throw std::invalid_argument {
                            "stale GLES frame source" };
                    if (!state->first_transport)
                        state->first_transport = std::move(transport);
                    else
                        state->extra_transports.push_back(std::move(transport));
                } else if (!image.native_lifetime) {
                    throw std::invalid_argument {
                        "unowned GLES frame source" };
                }
            }
        }
    }
    state->raster = raster;
    state->raster.resources = &state->textures;
    state->mode = mode;
    state->result_bytes = native_target ? 0U : pixels * sizeof(std::uint32_t);
    return GlesFrameDraw { std::move(state) };
}

bool GlesFrameDraw::capacity() const
{
    if (result_)
        return true;
    const auto writer = state_->frame.host_surface
                            ? state_->frame.host_surface->writer() : nullptr;
    return (!writer || writer->ready()) &&
           gles_host_work_capacity(state_->result_bytes);
}

std::shared_ptr<GlesWorkResult> GlesFrameDraw::enqueue(
    std::shared_ptr<GlesRenderer> renderer,
    std::shared_ptr<const GlesWorkCompletion> predecessor)
{
    if (result_)
        return result_;
    if (!renderer)
        throw std::invalid_argument { "GLES frame renderer is unavailable" };
    auto execute =
        [state = state_, renderer = std::move(renderer)](DisplayFrame& frame) {
            if (state->frame.host_surface) {
                // This path has no software fallback or CPU output. Publish
                // actual native writes even if the guest observer exits; only
                // host-owned surface metadata is touched by this worker.
                if (!renderer->accelerated() ||
                    renderer->software_fallback_allowed() ||
                    !renderer->draw(state->frame, state->target, state->vertices,
                        state->mode, state->raster))
                    return false;
                static_cast<void>(state->frame.host_surface->mark_gpu_write());
                return true;
            }
            if (state->source) {
                if (!renderer->read_surface(*state->source, frame))
                    return false;
            } else {
                frame = std::move(state->frame);
            }
            renderer->invalidate(state->target);
            return renderer->draw(frame, state->target, state->vertices,
                       state->mode, state->raster) &&
                   renderer->synchronize(frame, state->target);
        };
    result_ = state_->frame.host_surface
                  ? enqueue_gles_surface_write(
                        state_->frame.host_surface, std::move(execute),
                        std::move(predecessor))
                  : enqueue_gles_host_work(
                        state_->result_bytes, std::move(execute));
    if (result_) {
        if (state_->source)
            state_->source->record_read(result_->completion());
        // All guest publication is serial on the core. No later producer can
        // enter between acceptance and this registration. One FIFO executes
        // every accepted reader, so the newest ready reader covers earlier ones.
        for (const auto name : state_->sampled.view()) {
            const auto* texture = state_->textures.texture(name);
            if (!texture)
                continue;
            for (const auto& [level, image] : texture->levels) {
                static_cast<void>(level);
                if (image.host_surface)
                    image.host_surface->record_read(result_->completion());
            }
        }
    }
    return result_;
}

void GlesFrameDraw::recycle_vertices(
    std::vector<GlesRasterVertex>& scratch, std::size_t limit)
{
    // The FIFO publishes ready after its final access to the input span.
    if (result_ && result_->ready() && state_->vertices.capacity() <= limit &&
        state_->vertices.capacity() > scratch.capacity()) {
        state_->vertices.clear();
        scratch.swap(state_->vertices);
    }
}

bool GlesFrameDraw::complete()
{
    if (!result_ || !result_->ready())
        return false;
    // Result publication follows the worker's last access to this field.
    // The store still owns the image; retirement itself remains worker-owned.
    state_->native_lifetime.reset();
    state_->textures.reset();
    state_->first_transport.reset();
    state_->extra_transports.clear();
    return result_->succeeded();
}

} // namespace ilemu
