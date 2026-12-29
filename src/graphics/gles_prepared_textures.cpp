// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "graphics/frame_work_counters.hpp"
#include "graphics/gles_prepared_textures.hpp"
#include "graphics/program_target_cache.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "graphics/surface_store.hpp"
#include "graphics/gles_work_completion.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace ilemu {
namespace {
    bool shareable(const GlesResourceStore::Texture& texture, std::uint32_t index,
        const GlesResourceStore::TextureLevel& level)
    {
        return (texture.target == gles_abi::texture_2d ||
                   texture.target == gles_abi::texture_rectangle_apple) &&
               !index && texture.levels.size() == 1 && !level.texels && level.width && level.height &&
               (level.internal_format == gles_abi::rgba ||
                   level.internal_format == gles_abi::bgra_apple || level.internal_format == 0x8058U);
    }

    bool resident(const GlesProgramDraw* draw, std::uint32_t name)
    {
        if (draw && name)
            for (std::size_t i = 0; i < draw->resident_sample_targets.size(); ++i)
                if (draw->textures[i] == name && draw->resident_sample_targets[i] != GlesRenderTargetKey{})
                    return true;
        return false;
    }
}

std::size_t GlesPreparedTextures::payload_bytes(const GlesResourceStore& source,
    std::span<const std::uint32_t> names, std::size_t limit, const GlesProgramDraw* draw)
{
    std::size_t bytes = 0;
    const auto add = [&](std::size_t size, std::size_t count = 1) {
        if (count > (limit - bytes) / size)
            throw std::length_error {
                "GLES texture preparation exceeds budget"
            };
        bytes += size * count;
    };
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (!names[i])
            continue;
        const auto preceding = names.first(i);
        if (std::find(preceding.begin(), preceding.end(), names[i]) !=
            preceding.end())
            continue;
        const auto* texture = source.texture(names[i]);
        if (!texture)
            continue;
        if (resident(draw, names[i])) {
            add(sizeof(*texture) + 4 * sizeof(void*));
            continue;
        }
        bytes += source.texture_snapshot_bytes(names.subspan(i, 1), limit - bytes);
        for (const auto& [level, image] : texture->levels) {
            static_cast<void>(level);
            if (!image.host_surface)
                continue;
            // Include the transport lease/control block as well as the vector
            // entry.
            add(sizeof(Source) + 8U * sizeof(void*));
            // Account even a currently cached surface: a concurrent native
            // producer can change its generation before the snapshot below.
            // Retained capture plus temporary readback, in addition to argb.
            const auto pixels =
                static_cast<std::uint64_t>(image.width) * image.height;
            if (pixels > limit / (2U * sizeof(std::uint32_t)))
                throw std::length_error {
                    "GLES texture readback exceeds budget"
                };
            add(2U * sizeof(std::uint32_t), static_cast<std::size_t>(pixels));
        }
    }
    return bytes;
}

GlesPreparedTextures::GlesPreparedTextures(const GlesResourceStore& source,
    std::span<const std::uint32_t> names, const SurfaceStore& surfaces,
    const GlesProgramDraw* draw)
    : textures_ { source.snapshot_textures(names) }
{
    const auto sampled = std::span { textures_.frozen_ }.first(textures_.frozen_count_);
    std::size_t count = 0;
    for (auto& texture : sampled) {
        if (resident(draw, texture->name)) {
            // The ordered EGL queue owns the resident image. Retaining its
            // native backing here would force a fork on the next write.
            auto params = std::make_shared<GlesResourceStore::Texture>();
            static_cast<GlesResourceStore::TextureParameters&>(*params) = *texture;
            params->name = texture->name;
            params->target = texture->target;
            params->crop_rect = texture->crop_rect;
            texture = std::move(params);
            continue;
        }
        for (const auto& entry : texture->levels)
            count += entry.second.host_surface != nullptr;
    }
    if (!count)
        return;
    for (const auto& texture : sampled)
        for (const auto& [level, image] : texture->levels) {
            const auto name = texture->name;
            if (!image.host_surface)
                continue;
            const auto generation = image.host_surface->pixel_generation();
            const auto writer = image.host_surface->writer();
            if ((!writer || writer->succeeded()) &&
                image.pixel_count() ==
                    static_cast<std::size_t>(image.width) * image.height &&
                image.argb_generation == generation)
                continue;
            if (sources_.empty())
                sources_.reserve(count);
            Source input { name, level, image.revision, image.native_lifetime,
                { }, { } };
            if (image.surface_id) {
                input.transport =
                    surfaces.acquire_transport_lease(*image.surface_id, image.host_surface.get());
                if (!input.transport)
                    throw std::invalid_argument { "stale GLES shared texture" };
            } else if (!input.native_lifetime) {
                throw std::invalid_argument { "unowned GLES native texture" };
            }
            input.readback.surface = image.host_surface;
            sources_.push_back(std::move(input));
        }
}

bool ProgramSample::current(const HostSurface* surface, std::uint64_t cpu_now,
    std::uint64_t gpu_now) const
{
    return image && image->surface().get() == surface && cpu == cpu_now &&
        gpu == gpu_now && gpu > cpu;
}

void ProgramSampleCache::put(std::shared_ptr<GlesProgramTarget> image,
    std::uint64_t cpu_now, std::uint64_t gpu_now, bool inverted)
{
    if (!image || !image->surface() || gpu_now <= cpu_now)
        return;
    const auto* surface = image->surface().get();
    Slot* victim = nullptr;
    for (auto& slot : slots_) {
        if (slot.sample.image && slot.sample.image->surface().get() == surface) {
            slot.sample = { std::move(image), cpu_now, gpu_now, inverted };
            slot.stamp = ++clock_;
            return;
        }
        if (!slot.sample.image) {
            if (!victim || victim->sample.image)
                victim = &slot;
        } else if (!victim || (victim->sample.image && slot.stamp < victim->stamp)) {
            victim = &slot;
        }
    }
    if (victim)
        *victim = { { std::move(image), cpu_now, gpu_now, inverted }, ++clock_ };
}

void ProgramSampleCache::erase(const HostSurface* surface)
{
    if (!surface)
        return;
    for (auto& slot : slots_) {
        if (slot.sample.image && slot.sample.image->surface().get() == surface)
            slot = {};
    }
}

bool GlesPreparedTextures::can_share_all(const GlesProgramDraw& draw) const
{
    for (const auto& input : sources_) {
        const auto& texture = *std::as_const(textures_).texture(input.name);
        const auto& level = texture.levels.at(input.level);
        const auto& surface = input.readback.surface;
        const auto descriptor = surface->descriptor();
        if (!shareable(texture, input.level, level) || descriptor.width != level.width ||
            descriptor.height != level.height || !surface->generations().gpu_newer() ||
            std::find(draw.textures.begin(), draw.textures.begin() + gles_abi::programmable_texture_unit_count,
                input.name) == draw.textures.begin() + gles_abi::programmable_texture_unit_count)
            return false;
    }
    return true;
}

bool GlesPreparedTextures::gpu_inputs_only(const GlesProgramDraw& draw) const
{
    return can_share_all(draw) && std::ranges::all_of(sources_, [](const auto& input) {
        return input.readback.surface->work_succeeded();
    });
}

void GlesPreparedTextures::record_reads(
    const std::shared_ptr<const GlesWorkCompletion>& completion) const
{
    for (const auto& input : sources_)
        input.readback.surface->record_read(completion);
}

bool GlesPreparedTextures::capture(
    const std::shared_ptr<GlesRenderer>& renderer,
    GlesProgramDraw* shared_draw, ProgramSampleCache* cache,
    GlesPrivateTargetReuse* fused, HostSurfaceKey destination)
{
    if (shared_draw && !sources_.empty() &&
        renderer->program_target_api() != GlesProgramTarget::Api::None) {
        const bool fd = renderer->program_target_api() == GlesProgramTarget::Api::ExternalMemoryFd;
        constexpr auto units = gles_abi::programmable_texture_unit_count;
        std::array<GlesRenderer::ProgramCapture, units> batch {};
        std::array<HostSurface::Generations, units> versions {};
        std::array<std::size_t, units> misses {};
        std::size_t count = 0;
        for (auto& input : sources_) {
            const auto& texture = *std::as_const(textures_).texture(input.name);
            const auto& level = texture.levels.at(input.level);
            const auto& surface = input.readback.surface;
            const auto gens = surface->generations();
            if (!shareable(texture, input.level, level) || !gens.gpu_newer())
                continue;
            // One FD allocation has one immutable GL texture. Aliases with
            // different texture state need independent storage for this draw.
            if (fd && std::ranges::any_of(sources_, [&](const auto& other) {
                    return other.sampled && other.readback.surface == surface &&
                        static_cast<const GlesResourceStore::TextureParameters&>(texture) !=
                            *std::as_const(textures_).texture(other.name);
                }))
                continue;
            const auto descriptor = surface->descriptor();
            if (!surface->work_succeeded(gles_executing_work_sequence()) ||
                descriptor.width != level.width || descriptor.height != level.height)
                return false;

            bool inverted = true;
            auto image = cache ? cache->find(surface.get(), gens.cpu, gens.gpu, &inverted) : nullptr;
            // Only a fused command can borrow a published FD attachment:
            // no other draw can change it between this check and sampling.
            // Never put a writable attachment in the immutable sample cache.
            bool borrowed = false;
            if (!image && fd && fused && surface->key() != destination &&
                !texture.base_level && texture.swizzle == GlesResourceStore::TextureParameters{}.swizzle &&
                (texture.min_filter == gles_abi::nearest || texture.min_filter == gles_abi::linear)) {
                // Resident binding uses the attachment's own row order and
                // caches any required flip by write generation.
                image = fused->reusable_private_target(*renderer, *surface, std::nullopt);
                borrowed = image != nullptr;
            }
            std::size_t index = 0;
            if (!image) {
                // Aliases in the same draw share an immutable capture.
                while (index < count && batch[index].surface != surface)
                    ++index;
            }
            for (std::size_t unit = 0; unit < units; ++unit) {
                if (shared_draw->textures[unit] != input.name)
                    continue;
                if (image) {
                    shared_draw->sampled_images[unit] = image;
                    if (borrowed)
                        shared_draw->resident_sample_targets[unit] = surface->key();
                    shared_draw->flip_sample_rows[unit] = !inverted;
                } else {
                    if (index == count) {
                        batch[count].surface = surface;
                        versions[count++] = gens;
                    }
                    misses[unit] = index + 1;
                }
                input.sampled = true;
            }
            if (image && input.sampled)
                ++frame_work.sampled_hits;
        }
        if (count) {
            renderer->capture_program_samples(std::span { batch }.first(count));
            for (std::size_t i = 0; i < count; ++i)
                if (cache && batch[i].image)
                    cache->put(batch[i].image, versions[i].cpu, versions[i].gpu);
            for (std::size_t unit = 0; unit < units; ++unit) {
                if (!misses[unit])
                    continue;
                const auto& image = batch[misses[unit] - 1].image;
                shared_draw->sampled_images[unit] = image;
                shared_draw->flip_sample_rows[unit] = false;
                if (!image)
                    for (auto& input : sources_)
                        if (input.name == shared_draw->textures[unit])
                            input.sampled = false;
            }
        }
    }
    for (auto& input : sources_) {
        if (input.sampled)
            continue;
        input.readback.renderer = renderer;
        if (!input.readback.capture(PerfCpuMapReason::SoftwareFallback))
            return false;
        const auto& image =
            std::as_const(textures_).texture(input.name)->levels.at(input.level);
        const auto& frame = input.readback.snapshot.frame;
        if (frame.width != image.width || frame.height != image.height ||
            frame.pixels.size() !=
                static_cast<std::size_t>(image.width) * image.height)
            return false;
    }
    return true;
}

void GlesPreparedTextures::complete_worker_fallback()
{
    if (completed_)
        return;
    // A CPU writer can win after admission. Materialize only the packet's
    // private COW copy. Zero forces an upload without allocating a live
    // revision, publishing CPU state, or acknowledging native damage here.
    for (auto& input : sources_) {
        if (input.sampled)
            continue;
        auto& image = textures_.texture(input.name)->levels.at(input.level);
        auto& snapshot = input.readback.snapshot;
        image.set_pixels(std::move(snapshot.frame.pixels));
        image.host_generation = std::max(snapshot.cpu_generation, snapshot.gpu_generation);
        image.argb_generation = image.host_generation;
        image.revision = 0;
    }
    // record_reads() can still be walking the leases on the serial owner.
    completed_ = true;
}

void GlesPreparedTextures::complete(GlesResourceStore& revisions)
{
    if (completed_)
        return;
    for (auto& input : sources_) {
        if (input.sampled) {
            // The immutable GPU capture owns this draw. Retire a superseded
            // IOSurface shadow only on the serial owner, through the COW gate.
            const auto* live = std::as_const(revisions).texture(input.name);
            if (live) {
                const auto level = live->levels.find(input.level);
                if (level != live->levels.end() && level->second.surface_id.value_or(0) &&
                    level->second.revision == input.revision && level->second.pixel_count() &&
                    level->second.host_surface == input.readback.surface &&
                    input.readback.surface->generations().gpu_newer())
                    revisions.texture(input.name)->levels.at(input.level).drop_pixel_cache();
            }
            continue;
        }
        auto& image = textures_.texture(input.name)->levels.at(input.level);
        if (image.revision != input.revision)
            throw std::logic_error { "GLES frozen texture identity changed" };
        // Allocate from the live monotonic namespace, never the packet's
        // fresh store. EGL uses this revision to invalidate uploaded pixels.
        const auto revision = revisions.allocate_texture_revision();
        auto& captured = input.readback;
        const auto generation = std::max(
            captured.snapshot.cpu_generation, captured.snapshot.gpu_generation);
        if (captured.surface->commit_cpu_readback(captured.snapshot)) {
            captured.renderer->acknowledge_readback(
                captured.surface->key(), captured.stamp);
            // Preserve the existing logical CPU cache only if it still names
            // this exact image/revision. The second capture-frame budget also
            // bounds this copy; the worker's temporary has already gone away.
            auto* live = revisions.texture(input.name);
            if (live) {
                const auto level = live->levels.find(input.level);
                if (level != live->levels.end() &&
                    level->second.revision == input.revision &&
                    level->second.host_surface == captured.surface) {
                    level->second.set_pixels(captured.snapshot.frame.pixels);
                    level->second.host_generation = generation;
                    level->second.argb_generation = generation;
                    level->second.revision = revision;
                }
            }
        }
        image.set_pixels(std::move(captured.snapshot.frame.pixels));
        image.host_generation = generation;
        image.argb_generation = image.host_generation;
        image.revision = revision;
    }
    completed_ = true;
    // Pixels or independent GPU snapshots now own all draw inputs.
    // Release the original native/transport leases on the core.
    sources_.clear();
}
} // namespace ilemu
