// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/mobile_framebuffer_hle.hpp"
#include "mobile_framebuffer_composition.hpp"

#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "foundation/userland_hle.hpp"
#include "graphics/camera_scanout.hpp"
#include "graphics/display.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "graphics/mobile_framebuffer_abi.hpp"
#include "graphics/surface_store.hpp"
#include "kernel/graphics_call_lease.hpp"

#include <algorithm>
#include <array>
#include <boost/container/small_vector.hpp>
#include <boost/container/static_vector.hpp>
#include <cmath>
#include <limits>
#include <span>
#include <string>
#include <utility>

namespace ilemu {

struct MobileFramebufferHle::NativeSubmission {
    using Damage = boost::container::small_vector<HostRectangle, 2>;
    struct Work {
        // Only this host-owned packet crosses the queue. Credit outlives inputs.
        std::shared_ptr<void> credit;
        std::shared_ptr<GlesRenderer> renderer;
        std::unique_ptr<CommandEncoder> assisted_encoder;
        std::shared_ptr<HostSurfacePresentationLease> target_lease, previous_lease;
        std::shared_ptr<HostSurface> target, previous;
        struct Copy {
            std::shared_ptr<HostSurface> source;
            std::shared_ptr<SurfaceTransportLease> transport;
            HostRectangle source_rectangle, destination_rectangle, clip;
            HostRotation rotation;
            std::optional<std::array<HostTexturedVertex, 6>> triangles;
        };
        boost::container::small_vector<Copy, 2> clipped_copies;

        std::span<const Copy> copy_list() const
        {
            return { clipped_copies.data(), clipped_copies.size() };
        }
        Damage damage;
        std::uint32_t background { };
        bool single_panel_layer { };
        bool capture_overlay { };

        bool opaque_panel(const HostRectangle& full) const
        {
            const auto copies = copy_list();
            if (copies.empty())
                return false;
            const auto& layer = copies.front();
            return !layer.triangles && panel_layer_mode(*layer.source, full, layer.source_rectangle,
                layer.destination_rectangle, layer.rotation, background, single_panel_layer,
                target_lease->camera != nullptr) == HostCompositeMode::Copy;
        }

        bool prepare_assist(const HostRectangle& full)
        {
            const auto copies = copy_list();
            if (copies.empty() || copies.size() > 3 || target_lease->camera)
                return false;
            auto encoder = renderer->create_command_encoder();
            if (!encoder)
                return false;
            if (opaque_panel(full)) {
                if (!encoder->can_assist_draw(copies.front().source.get(), *target,
                        HostCompositeMode::Copy, false))
                    return false;
            } else {
                // A synchronized panel may already be resident after readback.
                // The encoder rejects uploads for scanout blends. For groups
                // also rule out a CPU alpha scan of the base during execute().
                if (previous || damage.size() != 1 || damage.front() != full)
                    return false;
                for (const auto& copy : copies)
                    if (copy.triangles || (!single_panel_layer && !copy.source->generations().gpu_newer()) ||
                        !encoder->can_assist_draw(copy.source.get(), *target,
                            HostCompositeMode::PremultipliedSourceOver, false))
                        return false;
            }
            // assist_copy owns this job exclusively through execute().
            assisted_encoder = std::move(encoder);
            return true;
        }

        bool execute()
        {
            const GlesWorkTrace trace { "MobileFramebuffer composition" };
            const auto encoder = assisted_encoder ? std::move(assisted_encoder) : renderer->create_command_encoder();
            if (!encoder)
                return false;
            const auto descriptor = target->descriptor();
            const HostRectangle full { 0, 0, descriptor.width,
                descriptor.height };
            // Partial damage clips every ordinary draw. Replace preservation,
            // clears and clipped blending together with one complete overwrite.
            // A GPU-newer surface may have no CPU alpha proof. Every path
            // below consumes any queued import in the compositor submission.
            const auto copies = copy_list();
            if (opaque_panel(full)) {
                return encoder->copy(copies.front().source, target, full, full,
                           HostCompositeMode::Copy, 0xffU, HostFilter::Nearest,
                           HostRotation::Identity) &&
                       encoder->submit(PerfSubmitReason::Compositor);
            }
            const auto& camera = target_lease->camera;
            const bool full_base = !camera && !previous && !copies.empty() &&
                !copies.front().triangles && copies.front().clip == full &&
                copies.front().rotation == HostRotation::Identity &&
                copies.front().source_rectangle == full && copies.front().destination_rectangle == full;
            if (full_base && single_panel_layer && copies.size() == 1 &&
                damage.size() == 1 && damage.front() == full) {
                // Transition the sampled image before starting the clear so
                // a newly imported source doesn't split the tile render pass.
                if (auto* panel = dynamic_cast<ScanoutCommandEncoder*>(encoder.get()))
                    return panel->clear_and_blend_panel(*copies.front().source, *target, background) &&
                           encoder->submit(PerfSubmitReason::Compositor);
            }
            // A fully opaque bottom layer overwrites the entire clear.
            // Partial damage must preserve overlays outside the clip.
            const bool opaque_base = full_base && !single_panel_layer &&
                copies.front().source->opaque_alpha();
            if (previous && !encoder->copy(previous, target, full, full,
                    HostCompositeMode::Copy, 0xffU, HostFilter::Nearest,
                    HostRotation::Identity))
                return false;
            if (opaque_base) {
                if (!encoder->copy(copies.front().source, target, full, full, HostCompositeMode::Copy,
                        0xffU, HostFilter::Nearest, HostRotation::Identity))
                    return false;
            } else {
                for (const auto rectangle : damage)
                    if (!encoder->fill(target, rectangle, background))
                        return false;
            }
            if (capture_overlay && !encoder->fill(camera->overlay, full, 0))
                return false;
            for (const auto& copy : copies.subspan(opaque_base ? 1U : 0U)) {
                // A live camera always has full damage and exactly one
                // bottom video plane. Save the graphics independently so
                // the native panel can resample it between guest swaps.
                const bool graphics = camera && &copy != &copies.front();
                if (graphics && !capture_overlay)
                    continue;
                if (copy.triangles) {
                    if (!encoder->copy_triangles(copy.source, graphics ? camera->overlay : target,
                            *copy.triangles, copy.clip, HostCompositeMode::PremultipliedSourceOver,
                            0xffU, HostFilter::Nearest))
                        return false;
                    continue;
                }
                if (!encoder->copy(copy.source,
                        graphics ? camera->overlay : target,
                        copy.source_rectangle, copy.destination_rectangle,
                        HostCompositeMode::PremultipliedSourceOver, 0xffU,
                        HostFilter::Nearest, copy.rotation, copy.clip))
                    return false;
            }
            if (camera && camera->overlay &&
                !encoder->copy(camera->overlay, target, full, full,
                    HostCompositeMode::PremultipliedSourceOver))
                return false;
            return encoder->submit(PerfSubmitReason::Compositor);
        }
    };
    std::shared_ptr<Work> work;
    std::shared_ptr<GraphicsCallLease> lease;
    std::shared_ptr<GlesWorkResult> result;
    std::shared_ptr<GlesWorkResult> boot_readback;
    std::shared_ptr<DisplayState> display;
    // Keep pending metadata separate until the writer succeeds. Reuse
    // the displayed map nodes on swaps with the same plane indices.
    using Layers = boost::container::static_vector<std::pair<std::uint32_t, SubmittedLayer>,
        mobile_framebuffer_abi::layer_count>;
    Layers layers;
    std::array<std::uint32_t, mobile_framebuffer_abi::layer_count> producers {};
    std::uint64_t owner { };
    bool has_visible_scanout { };
};

MobileFramebufferHle::SubmissionResult
MobileFramebufferHle::submit_host_layers(UserlandHleCall& call)
{
    constexpr bool debug_submission = false;
    if (!display_ || !host_graphics_->accelerated())
        return SubmissionResult::Failed;
    if (!ensure_scanout_surface())
        return SubmissionResult::Failed;
    const HostRectangle full_display { 0, 0, display_->width(), display_->height() };
    const auto valid = [](const Rectangle& r) {
        return std::isfinite(r.x) && std::isfinite(r.y) &&
            std::isfinite(r.width) && std::isfinite(r.height) &&
            r.width > 0 && r.height > 0;
    };
    // Match the software compositor's half-open coverage. Use the original
    // floating point mapping below, even after rounding and viewport clipping.
    const auto coverage = [](const Rectangle& r, std::uint32_t width, std::uint32_t height) {
        const auto edge = [](double v, std::uint32_t limit) {
            return static_cast<std::int32_t>(std::clamp(std::floor(v + 0.5), 0.0, double(limit)));
        };
        const auto x = edge(r.x, width), y = edge(r.y, height);
        return HostRectangle { x, y,
            static_cast<std::uint32_t>(edge(double(r.x) + r.width, width) - x),
            static_cast<std::uint32_t>(edge(double(r.y) + r.height, height) - y) };
    };
    const auto visible = [&](const Rectangle& r) {
        return coverage(r, full_display.width, full_display.height);
    };
    const auto exact = [](const Rectangle& r, HostRectangle bounds) {
        return r.x == double(bounds.x) && r.y == double(bounds.y) &&
               r.width == double(bounds.width) && r.height == double(bounds.height);
    };

    struct PreparedLayer {
        std::uint32_t order { };
        LayerState state;
        std::shared_ptr<HostSurface> source;
        HostRectangle source_rectangle;
        HostRectangle destination_rectangle;
        std::uint64_t generation { };
        HostRotation rotation { };
        bool video { };
        std::optional<std::array<HostTexturedVertex, 6>> triangles;
    };
    // SetLayer accepts only the fixed hardware plane indices. Neither
    // preparing them nor moving a video plane to the bottom needs a heap.
    boost::container::static_vector<PreparedLayer, mobile_framebuffer_abi::layer_count> planes;
    std::array<std::uint32_t, mobile_framebuffer_abi::layer_count> producers {};
    for (const auto& [layer, state] : layers_) {
        if (layer >= producers.size())
            return SubmissionResult::Failed;
        auto backing = surface_store_->layer_source(state.surface_id);
        if (!backing)
            return SubmissionResult::Failed;
        producers[layer] = backing->provenance.producer_process_id;
        const auto allowed = application_surface_allowed(producers[layer], backing->provenance.publication_sequence);
        if (!allowed)
            continue;
        auto effective_state = state;
        apply_application_display(effective_state, producers[layer], backing->width, backing->height);
        const bool video = surface_is_nv12(backing->pixel_format);
        const auto& src = effective_state.source;
        const auto& dst = effective_state.destination;
        if (!valid(src) || !valid(dst) || (!video && backing->pixel_format != surface_pixel_format_bgra &&
                !surface_is_packed_555(backing->pixel_format)))
            return SubmissionResult::Failed;
        const auto destination = exact(dst, full_display) ? full_display : visible(dst);
        // An off-panel layer cannot contribute a pixel. Its old footprint
        // is still damaged below. Defer guest import until it becomes visible.
        if (!destination.width || !destination.height)
            continue;
        auto source = video
            ? surface_store_->video_scanout(call.memory(), state.surface_id)
            : std::move(backing->surface);
        if (debug_submission) {
            std::string message =
                "[mfb-debug] layer pid=" + std::to_string(call.process_id()) +
                " order=" + std::to_string(layer) +
                " id=" + std::to_string(state.surface_id) +
                " allowed=" + (allowed ? "1" : "0") +
                " src=" + std::to_string(state.source.x) + "," +
                std::to_string(state.source.y) + "," +
                std::to_string(state.source.width) + "," +
                std::to_string(state.source.height) +
                " dst=" + std::to_string(state.destination.x) + "," +
                std::to_string(state.destination.y) + "," +
                std::to_string(state.destination.width) + "," +
                std::to_string(state.destination.height);
            if (backing) {
                message += " backing=" + std::to_string(backing->width) +
                           "x" + std::to_string(backing->height) +
                           " pitch=" + std::to_string(backing->bytes_per_row) +
                           " fmt=" + std::to_string(backing->pixel_format) +
                           " producer=" +
                           std::to_string(backing->provenance.producer_process_id) +
                           " publication=" +
                           std::to_string(backing->provenance.publication_sequence);
            } else {
                message += " backing=missing";
            }
            if (source) {
                const auto descriptor = source->descriptor();
                message += " host=" + std::to_string(descriptor.width) + "x" +
                           std::to_string(descriptor.height) +
                           " hostfmt=" + std::to_string(descriptor.pixel_format) +
                           " cpu=" + std::to_string(source->cpu_generation()) +
                           " gpu=" + std::to_string(source->gpu_generation()) +
                           " damage=" +
                           std::to_string(source->cpu_damage_rectangles().size());
            } else {
                message += " host=missing";
            }
            call.output().write(message + "\n");
        }
        // Page-granular guest dirtiness cannot be merged safely into a surface
        // whose complete contents are newer on the GPU. CPU-owned layers still
        // need their direct mapped writes imported before presentation.
        if (!source || source->key() != HostSurfaceKey { 0, backing->provenance.publication_sequence } ||
            !source->work_succeeded())
            return SubmissionResult::Failed;
        const auto generations = source->generations();
        auto generation = std::max(generations.cpu, generations.gpu);
        if (!video && !generations.gpu_newer()) {
            if (surface_store_->try_synchronize_from_guest(
                    call.memory(), effective_state.surface_id) !=
                SurfaceStore::CpuImportResult::Completed)
                return SubmissionResult::Failed;
            generation = source->pixel_generation();
        }
        const HostRectangle bounds { 0, 0, backing->width, backing->height };
        const auto origin = exact(src, bounds) ? bounds : coverage(src, backing->width, backing->height);
        // Test the original extents before clipping. A scaled quarter turn
        // preserves the transposed aspect ratio (allow half a pixel of rounding).
        auto rotation = HostRotation::Identity;
        if (src.width != src.height && dst.width != dst.height &&
            (src.width > src.height) != (dst.width > dst.height) &&
            std::abs(double(src.width) * dst.width - double(src.height) * dst.height) <=
                0.5 * std::max(src.width, src.height)) {
            if ((state.flags & 3U) == 1U)
                rotation = HostRotation::Clockwise90;
            else if ((state.flags & 3U) == 3U)
                rotation = HostRotation::Clockwise270;
        }
        PreparedLayer prepared { layer, effective_state, std::move(source), origin, destination,
            generation, rotation, video, {} };
        if (!exact(src, origin) || !exact(dst, destination)) {
            // A quarter turn still maps each screen axis independently.
            // Check only visible pixel centers, and only when an endpoint
            // changed. Nearest sampling clamps at the backing's outer texels.
            const auto axis = [](double first, std::uint32_t count, std::uint32_t limit,
                                  const auto& map) -> std::optional<std::array<float, 2>> {
                const double start = map(first), end = map(first + count);
                const std::array endpoints { float(start), float(end) };
                const double a = endpoints[0], b = endpoints[1];
                if (!limit || !std::isfinite(a) || !std::isfinite(b))
                    return {};
                if (a != start || b != end) {
                    const auto texel = [limit](double coordinate) {
                        return std::floor(std::clamp(coordinate, 0.0, double(limit - 1)));
                    };
                    for (std::uint32_t i = 0; i < count; ++i) {
                        const double offset = i + 0.5;
                        const double sample = (a * (count - offset) + b * offset) / count;
                        if (texel(sample) != texel(map(first + offset)))
                            return {};
                    }
                }
                return endpoints;
            };
            const bool rotated = rotation != HostRotation::Identity;
            const auto horizontal = axis(destination.x, destination.width,
                rotated ? backing->height : backing->width, [&](double x) {
                    const auto u = (x - dst.x) / dst.width;
                    return rotated ? src.y + (rotation == HostRotation::Clockwise90 ? 1 - u : u) * src.height
                                   : src.x + u * src.width;
                });
            const auto vertical = axis(destination.y, destination.height,
                rotated ? backing->width : backing->height, [&](double y) {
                    const auto v = (y - dst.y) / dst.height;
                    return rotated ? src.x + (rotation == HostRotation::Clockwise270 ? 1 - v : v) * src.width
                                   : src.y + v * src.height;
                });
            if (!horizontal || !vertical)
                return SubmissionResult::Failed;
            const auto vertex = [&](unsigned column, unsigned row) {
                const auto x = double(destination.x) + column * destination.width;
                const auto y = double(destination.y) + row * destination.height;
                const auto u = (*horizontal)[column], v = (*vertical)[row];
                return HostTexturedVertex { { float(x), float(y) },
                    { rotated ? v : u, rotated ? u : v } };
            };
            const auto a = vertex(0, 0), b = vertex(1, 0);
            const auto c = vertex(0, 1), d = vertex(1, 1);
            prepared.triangles = std::array { a, b, c, c, b, d };
        }
        if (video)
            planes.insert(std::find_if(planes.begin(), planes.end(),
                [](const PreparedLayer& other) { return !other.video; }), std::move(prepared));
        else
            planes.push_back(std::move(prepared));
    }
    const std::span prepared_layers { planes.data(), planes.size() };
    const auto* panel = prepared_layers.size() == 1 ? &prepared_layers.front() : nullptr;

    if (debug_submission) {
        call.output().write(
            "[mfb-debug] submit pid=" + std::to_string(call.process_id()) +
            " layers=" + std::to_string(layers_.size()) +
            " prepared=" + std::to_string(prepared_layers.size()) +
            " scanout-valid=" + (scanout_contents_valid_ ? "1" : "0") +
            " background=" + std::to_string(background_argb_) + "\n");
    }

    const auto right = [](const HostRectangle& rectangle) {
        return static_cast<std::int64_t>(rectangle.x) + rectangle.width;
    };
    const auto bottom = [](const HostRectangle& rectangle) {
        return static_cast<std::int64_t>(rectangle.y) + rectangle.height;
    };
    const auto intersection = [&](const HostRectangle& left,
                                  const HostRectangle& right_rectangle)
        -> std::optional<HostRectangle> {
        const auto x = std::max(left.x, right_rectangle.x);
        const auto y = std::max(left.y, right_rectangle.y);
        const auto x_end = std::min(right(left), right(right_rectangle));
        const auto y_end = std::min(bottom(left), bottom(right_rectangle));
        if (x_end <= x || y_end <= y)
            return std::nullopt;
        return HostRectangle { x, y, static_cast<std::uint32_t>(x_end - x),
            static_cast<std::uint32_t>(y_end - y) };
    };
    std::array<const PreparedLayer*, mobile_framebuffer_abi::layer_count> by_order {};
    for (const auto& layer : prepared_layers) {
        by_order[layer.order] = &layer;
        layer.source->mark_scanout_presentation();
    }

    NativeSubmission::Damage damage;
    const auto fully_damaged = [&] { return damage.size() == 1 && damage.front() == full_display; };
    const auto add_damage = [&](HostRectangle rectangle) {
        if (fully_damaged())
            return;
        if (rectangle == full_display) {
            damage.assign(1, full_display);
            return;
        }
        const auto clipped = intersection(rectangle, full_display);
        if (!clipped)
            return;
        rectangle = *clipped;
        for (std::size_t index = 0; index < damage.size();) {
            const auto touches =
                static_cast<std::int64_t>(rectangle.x) <=
                    right(damage[index]) &&
                static_cast<std::int64_t>(damage[index].x) <=
                    right(rectangle) &&
                static_cast<std::int64_t>(rectangle.y) <=
                    bottom(damage[index]) &&
                static_cast<std::int64_t>(damage[index].y) <= bottom(rectangle);
            if (!touches) {
                ++index;
                continue;
            }
            const auto x = std::min(rectangle.x, damage[index].x);
            const auto y = std::min(rectangle.y, damage[index].y);
            const auto x_end = std::max(right(rectangle), right(damage[index]));
            const auto y_end =
                std::max(bottom(rectangle), bottom(damage[index]));
            rectangle = { x, y, static_cast<std::uint32_t>(x_end - x),
                static_cast<std::uint32_t>(y_end - y) };
            damage.erase(damage.begin() + static_cast<std::ptrdiff_t>(index));
            index = 0;
        }
        damage.push_back(rectangle);
        // Keep command growth bounded if a pathological producer updates many
        // isolated regions in one SwapEnd. The fallback remains a conservative
        // union, not a layer-driven full-screen expansion.
        constexpr std::size_t maximum_damage_rectangles = 32;
        if (damage.size() > maximum_damage_rectangles) {
            auto merged = damage.front();
            for (std::size_t index = 1; index < damage.size(); ++index) {
                const auto x = std::min(merged.x, damage[index].x);
                const auto y = std::min(merged.y, damage[index].y);
                const auto x_end =
                    std::max(right(merged), right(damage[index]));
                const auto y_end =
                    std::max(bottom(merged), bottom(damage[index]));
                merged = { x, y, static_cast<std::uint32_t>(x_end - x),
                    static_cast<std::uint32_t>(y_end - y) };
            }
            damage.assign(1, merged);
        }
    };
    const auto propagate_source_damage =
        [&](HostRectangle source_damage, HostRectangle source_rectangle,
            HostRectangle destination_rectangle)
        -> std::optional<HostRectangle> {
        const auto affected = intersection(source_damage, source_rectangle);
        if (!affected)
            return std::nullopt;
        if (source_rectangle == destination_rectangle)
            return affected;
        if (*affected == source_rectangle)
            return destination_rectangle;
        const auto relative_left =
            static_cast<std::uint64_t>(affected->x - source_rectangle.x);
        const auto relative_top =
            static_cast<std::uint64_t>(affected->y - source_rectangle.y);
        const auto relative_right =
            static_cast<std::uint64_t>(right(*affected) - source_rectangle.x);
        const auto relative_bottom =
            static_cast<std::uint64_t>(bottom(*affected) - source_rectangle.y);
        const auto scale_floor =
            [](std::uint64_t value, std::uint32_t destination,
                std::uint32_t source) { return value * destination / source; };
        const auto scale_ceil = [](std::uint64_t value,
                                    std::uint32_t destination,
                                    std::uint32_t source) {
            return (value * destination + source - 1U) / source;
        };
        const auto x =
            static_cast<std::int64_t>(destination_rectangle.x) +
            static_cast<std::int64_t>(scale_floor(relative_left,
                destination_rectangle.width, source_rectangle.width));
        const auto y =
            static_cast<std::int64_t>(destination_rectangle.y) +
            static_cast<std::int64_t>(scale_floor(relative_top,
                destination_rectangle.height, source_rectangle.height));
        const auto x_end =
            static_cast<std::int64_t>(destination_rectangle.x) +
            static_cast<std::int64_t>(scale_ceil(relative_right,
                destination_rectangle.width, source_rectangle.width));
        const auto y_end =
            static_cast<std::int64_t>(destination_rectangle.y) +
            static_cast<std::int64_t>(scale_ceil(relative_bottom,
                destination_rectangle.height, source_rectangle.height));
        if (x_end <= x || y_end <= y ||
            x < std::numeric_limits<std::int32_t>::min() ||
            y < std::numeric_limits<std::int32_t>::min() ||
            x > std::numeric_limits<std::int32_t>::max() ||
            y > std::numeric_limits<std::int32_t>::max()) {
            return std::nullopt;
        }
        return HostRectangle { static_cast<std::int32_t>(x),
            static_cast<std::int32_t>(y), static_cast<std::uint32_t>(x_end - x),
            static_cast<std::uint32_t>(y_end - y) };
    };
    // Rotating the full-screen scanout buffer already damages every pixel.
    // No previous footprint or source damage can enlarge that region.
    const auto replaced_panel = [&] {
        if (!panel || panel->destination_rectangle != full_display)
            return false;
        const auto old = submitted_layers_.find(panel->order);
        return old == submitted_layers_.end() || old->second.state != panel->state ||
               old->second.surface_key != panel->source->key();
    };
    if (!scanout_contents_valid_ || submitted_background_argb_ != background_argb_ ||
        replaced_panel()) {
        add_damage(full_display);
    } else {
        for (const auto& [order, submitted] : submitted_layers_) {
            if (fully_damaged())
                break;
            const auto* current = order < by_order.size() ? by_order[order] : nullptr;
            if (!current) {
                add_damage(visible(submitted.state.destination));
                continue;
            }
            if (current->state != submitted.state ||
                current->source->key() != submitted.surface_key) {
                add_damage(visible(submitted.state.destination));
                add_damage(current->destination_rectangle);
            } else if (current->generation != submitted.generation) {
                if (current->triangles || current->rotation != HostRotation::Identity) {
                    add_damage(current->destination_rectangle);
                    continue;
                }
                const auto source_damage =
                    current->source->damage_since(submitted.generation);
                for (const auto rectangle : source_damage) {
                    if (fully_damaged())
                        break;
                    if (const auto transformed = propagate_source_damage(
                            rectangle, current->source_rectangle,
                            current->destination_rectangle)) {
                        add_damage(*transformed);
                    }
                }
            }
        }
        for (const auto& current : prepared_layers) {
            if (fully_damaged())
                break;
            if (!submitted_layers_.contains(current.order))
                add_damage(current.destination_rectangle);
        }
    }

    if (debug_submission) {
        call.output().write(
            "[mfb-debug] damage pid=" + std::to_string(call.process_id()) +
            " rects=" + std::to_string(damage.size()) +
            " submitted=" + std::to_string(submitted_layers_.size()) + "\n");
    }

    if (damage.empty()) {
        // Retain unchanged nodes for every visible plane, including
        // overlays. Clip removal can leave an old, off-panel entry.
        std::erase_if(submitted_layers_, [&](const auto& entry) {
            return entry.first >= by_order.size() || !by_order[entry.first];
        });
        for (const auto& layer : prepared_layers)
            submitted_layers_.insert_or_assign(layer.order,
                SubmittedLayer { layer.state, layer.source->key(), layer.generation });
        if (display_->showing_boot_logo())
            return SubmissionResult::Retained;
        publish_native_scanout(call);
        return SubmissionResult::Submitted;
    }
    std::optional<CameraPreview> preview;
#if defined(__ANDROID__)
    if (!prepared_layers.empty() && prepared_layers.front().video && !prepared_layers.front().triangles &&
        prepared_layers.front().rotation != HostRotation::FlipVertical &&
        (prepared_layers.size() == 1 || !prepared_layers[1].video) &&
        host_graphics_->native_presentation_available()) {
        preview = surface_store_->camera_preview(
            prepared_layers.front().state.surface_id);
        if (preview && !preview->lease.expired())
            damage.assign(1, full_display);
        else
            preview.reset();
    }
#endif
    const auto copy_capacity = prepared_layers.size() * damage.size();
    const auto check_boot_handoff = display_->showing_boot_logo();
    const auto scanout_bytes = check_boot_handoff
        ? display_->geometry().pixel_count() * sizeof(std::uint32_t)
        : 0U;
    const auto bytes = sizeof(NativeSubmission) + sizeof(NativeSubmission::Work) +
                       scanout_bytes +
                       (copy_capacity > 2 ? copy_capacity : 0) * sizeof(NativeSubmission::Work::Copy) +
                       damage.capacity() * sizeof(HostRectangle);
    auto credit = reserve_gles_host_preparation(bytes);
    const auto retry = [this, lease = sync_lease_](UserlandHleCall& resumed) {
        lease->consume();
        submit_layers(resumed);
    };
    if (!credit) {
        call.suspend_for_host(
            [bytes] { return gles_host_preparation_capacity(bytes); }, retry);
        return SubmissionResult::Pending;
    }
    auto pending = std::make_shared<NativeSubmission>();
    pending->work = std::make_shared<NativeSubmission::Work>();
    const auto& work = pending->work;
    pending->lease = sync_lease_;
    pending->display = display_;
    pending->owner = composition_owner_;
    pending->producers = producers;
    work->credit = std::move(credit);
    work->renderer = host_graphics_;
    work->target = acquire_composition_surface();
    if (!work->target)
        return SubmissionResult::Failed;
    work->target_lease = make_host_surface_presentation_lease(
        work->target, composition_lifetime_);
#if defined(__ANDROID__)
    if (prepared_layers.size() == 1 && !prepared_layers.front().video) {
        const auto& layer = prepared_layers.front();
        if (!layer.triangles && layer.rotation == HostRotation::Identity &&
            layer.source_rectangle == full_display &&
            layer.destination_rectangle == full_display) {
            const auto camera = layer.source->camera_scanout();
            if (camera && !camera->preview.lease.expired()) {
                work->target_lease->camera = camera;
                damage.assign(1, full_display);
            }
        }
    }
#endif
    if (preview) {
        const auto& video = prepared_layers.front();
        const auto size = video.source->descriptor();
        auto camera = std::make_shared<CameraScanout>(
            CameraScanout { *preview, size.width, size.height,
                video.source_rectangle, video.destination_rectangle,
                video.rotation, background_argb_, { }, { } });
        const auto previous = scanout_lease_ ? scanout_lease_->camera : nullptr;
        // Reuse the frozen controls only while every graphics plane still
        // has the same identity, geometry and content generation.
        const bool unchanged =
            previous && previous->overlay &&
            submitted_layers_.size() == prepared_layers.size() &&
            std::all_of(prepared_layers.begin() + 1, prepared_layers.end(),
                [&](const PreparedLayer& layer) {
                    const auto it = submitted_layers_.find(layer.order);
                    return it != submitted_layers_.end() &&
                           it->second.state == layer.state &&
                           it->second.surface_key == layer.source->key() &&
                           it->second.generation == layer.generation;
                });
        if (unchanged) {
            camera->overlay = previous->overlay;
            camera->overlay_lease = previous->overlay_lease;
        } else {
            camera->overlay = acquire_composition_surface();
            if (!camera->overlay)
                return SubmissionResult::Failed;
            camera->overlay_lease = make_host_surface_presentation_lease(
                camera->overlay, composition_lifetime_);
            work->capture_overlay = true;
        }
        work->target_lease->camera = std::move(camera);
    }
    // Full damage starts by clearing every pixel. Only partial updates
    // need to preserve the previously published scanout.
    if (scanout_contents_valid_ && !fully_damaged()) {
        work->previous = scanout_surface_;
        work->previous_lease = scanout_lease_;
    }
    work->single_panel_layer = prepared_layers.size() == 1;
    work->background = background_argb_;
    work->damage = std::move(damage);
    work->clipped_copies.reserve(copy_capacity);
    for (const auto& layer : prepared_layers) {
        // SetLayer pins this publication until the layer changes. Hand the
        // packet its own reference before allowing the next swap to replace it.
        const auto held = layer_surface_leases_.find(layer.order);
        const bool pinned = held != layer_surface_leases_.end() && held->second;
        const auto acquired = pinned ? nullptr : surface_store_->acquire_transport_lease(layer.state.surface_id);
        const auto& transport = pinned ? held->second : acquired;
        if (!transport)
            return SubmissionResult::Failed;
        pending->layers.emplace_back(
            layer.order, SubmittedLayer { layer.state, layer.source->key(),
                             layer.generation });
        for (const auto rectangle : work->damage) {
            const auto clip = rectangle == full_display ? std::optional { layer.destination_rectangle }
                                                        : intersection(rectangle, layer.destination_rectangle);
            if (clip) {
                work->clipped_copies.emplace_back(layer.source, transport, layer.source_rectangle,
                    layer.destination_rectangle, *clip, layer.rotation, layer.triangles);
            }
        }
    }
    std::function<bool()> can_assist;
    if (GlesCopyAssist::available() && !work->target_lease->camera &&
        (work->single_panel_layer || (!work->previous && work->copy_list().size() <= 3))) {
        can_assist = [work, full_display] {
            return work->prepare_assist(full_display);
        };
    }
    pending->result = enqueue_gles_surface_write(work->target,
        [work](DisplayFrame&) { return work->execute(); }, {}, std::move(can_assist));
    if (!pending->result) {
        // Nothing was accepted. Rebuild live input preparation after capacity
        // returns, rather than retaining a mutable source across admission.
        call.suspend_for_host([] { return gles_host_work_capacity(0); }, retry);
        return SubmissionResult::Pending;
    }
    pending->lease->result = pending->result;
    // Core publication is serialized: no later guest writer can enter between
    // acceptance and these reads. Completion before registration is harmless.
    const auto completion = pending->result->completion();
    // Damage clips for one layer are adjacent and share this exact ticket.
    const HostSurface* previous_source = nullptr;
    for (const auto& copy : work->copy_list()) {
        if (copy.source.get() != previous_source)
            copy.source->record_read(completion);
        previous_source = copy.source.get();
    }
    await_native_layers(call, std::move(pending));
    return SubmissionResult::Pending;
}

void MobileFramebufferHle::await_native_layers(
    UserlandHleCall& call, std::shared_ptr<NativeSubmission> pending)
{
    const auto& result =
        pending->boot_readback ? pending->boot_readback : pending->result;
    auto complete =
        [this, pending = std::move(pending)](UserlandHleCall& resumed) {
            const auto finish = [&](SubmissionResult status) {
                finish_swap(resumed, pending->lease, status);
                // A consumed swap has no cancellation work left. Don't disturb
                // a newer lease installed by a presentation callback.
                if (sync_lease_ == pending->lease && pending->lease->consumed)
                    sync_lease_.reset();
            };
            try {
                const auto& completed = pending->boot_readback ? pending->boot_readback : pending->result;
                bool live = pending->lease == sync_lease_ &&
                            !pending->lease->cancelled && !pending->lease->consumed &&
                            pending->owner == composition_owner_ &&
                            pending->display == display_ &&
                            completed->succeeded() && display_write_allowed(resumed);
                for (const auto& [order, layer] : pending->layers) {
                    // A producer is immutable within one publication. Check
                    // its exact key and current suppression without copying
                    // the backing's plane vector again on completion.
                    live = live && !layer.surface_key.owner &&
                        surface_store_->matches_publication(layer.state.surface_id, layer.surface_key.surface) &&
                        application_surface_allowed(pending->producers[order], layer.surface_key.surface);
                }
                if (!live)
                    return finish(SubmissionResult::Failed);
                // BackBoard's setup swaps can have layers and still be entirely
                // black. Inspect the finished composition while the logo owns
                // the panel. Normal scanout stays on the GPU.
                const auto boot_handoff = display_->showing_boot_logo();
                if (boot_handoff && !pending->boot_readback) {
                    pending->boot_readback = enqueue_gles_host_work(0,
                        [pending](DisplayFrame&) {
                            DisplayFrame scanout;
                            auto& work = *pending->work;
                            if (!work.renderer->read_surface(*work.target,
                                    scanout,
                                    PerfCpuMapReason::DeferredDisplayRead))
                                return false;
                            pending->has_visible_scanout =
                                has_visible_content(scanout.pixels);
                            return true;
                        });
                    if (pending->boot_readback) {
                        pending->lease->result = pending->boot_readback;
                        await_native_layers(resumed, pending);
                    } else {
                        resumed.suspend_for_host(
                            [] { return gles_host_work_capacity(0); },
                            [this, pending](UserlandHleCall& retry) {
                                await_native_layers(retry, pending);
                            });
                    }
                    return;
                }
                // A panel rotation normally changes only the publication.
                // Replace that node directly after all liveness checks.
                if (pending->layers.size() == 1 && submitted_layers_.size() == 1 &&
                    pending->layers.front().first == submitted_layers_.begin()->first) {
                    submitted_layers_.begin()->second = pending->layers.front().second;
                } else {
                    // Allocate any new nodes before changing the published state.
                    // Plane order may differ from map order for video overlays.
                    decltype(submitted_layers_) additions;
                    for (const auto& [order, layer] : pending->layers)
                        if (!submitted_layers_.contains(order))
                            additions.emplace(order, layer);
                    submitted_layers_.merge(additions);
                    for (const auto& [order, layer] : pending->layers)
                        submitted_layers_.at(order) = layer;
                    if (submitted_layers_.size() != pending->layers.size())
                        std::erase_if(submitted_layers_, [&](const auto& entry) {
                            return std::none_of(pending->layers.begin(), pending->layers.end(),
                                [&](const auto& layer) { return layer.first == entry.first; });
                        });
                }
                scanout_surface_ = pending->work->target;
                scanout_lease_ = pending->work->target_lease;
                submitted_background_argb_ = pending->work->background;
                scanout_contents_valid_ = true;
                const auto publish =
                    !boot_handoff || pending->has_visible_scanout;
                if (publish)
                    publish_native_scanout(resumed);
                finish(publish ? SubmissionResult::Submitted : SubmissionResult::Retained);
            } catch (...) {
                finish(SubmissionResult::Failed);
            }
        };
    // Submission and reader registration can race a very short copy.
    // Even an already-ready ticket must run all publication checks above.
    if (result->ready())
        return complete(call);
    call.suspend_for_host([result] { return result->ready(); }, std::move(complete), result->ticket());
}

void MobileFramebufferHle::publish_native_scanout(UserlandHleCall& call)
{
    display_->replace_surface(
        scanout_surface_,
        [graphics = host_graphics_, scanout = scanout_surface_] {
            if (!graphics->map_cpu(
                    *scanout, true, PerfCpuMapReason::DeferredDisplayRead))
                return std::vector<std::uint32_t> { };
            auto mapping = scanout->map_cpu(
                false, PerfCpuMapReason::DeferredDisplayRead);
            return mapping.frame().pixels;
        },
        call.process_id(),
        [scanout = scanout_surface_] { return scanout->pixel_generation(); }, scanout_lease_);
}

} // namespace ilemu
