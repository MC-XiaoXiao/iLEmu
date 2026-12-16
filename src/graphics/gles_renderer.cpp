// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Define the renderer backend boundary and select available GLES
// rendering implementations.

#include "graphics/gles_renderer.hpp"
#include "graphics/gles_program_renderer.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "graphics/display.hpp"

namespace ilemu {
namespace {

    struct ReferenceDepthBuffer {
        std::vector<float> pixels;
        std::uint64_t owner { };
        std::uint64_t clear_generation { };
        std::uint32_t width { };
        std::uint32_t height { };

        void prepare(const DisplayFrame& frame, const GlesRasterDepth& state)
        {
            if (width != frame.width || height != frame.height) {
                pixels.assign(frame.pixels.size(), 1.0F);
                width = frame.width;
                height = frame.height;
                clear_generation = 0;
            }
            if (!state.clears)
                return;
            for (const auto& clear : *state.clears) {
                if (clear.generation <= clear_generation)
                    continue;
                const auto value = std::clamp(clear.value, 0.0F, 1.0F);
                if (!clear.scissor) {
                    std::fill(pixels.begin(), pixels.end(), value);
                } else {
                    const auto& [x, y, w, h] = *clear.scissor;
                    const auto bound = [](std::int64_t offset,
                                           std::uint32_t size) {
                        return static_cast<std::uint32_t>(
                            std::clamp<std::int64_t>(offset, 0, size));
                    };
                    const auto left = bound(x, width);
                    const auto bottom = bound(y, height);
                    const auto right = bound(std::int64_t { x } + w, width);
                    const auto top = bound(std::int64_t { y } + h, height);
                    if (right > left) {
                        for (auto row = bottom; row < top; ++row) {
                            const auto begin = pixels.data() +
                                static_cast<std::size_t>(row) * width + left;
                            std::fill_n(begin, right - left, value);
                        }
                    }
                }
                clear_generation = clear.generation;
            }
        }
    };

    struct ReferenceStencilBuffer {
        std::vector<std::uint8_t> pixels;
        std::uint64_t owner { }, generation { };

        void prepare(const DisplayFrame& frame, const GlesRasterState& state)
        {
            if (pixels.size() != frame.pixels.size()) {
                pixels.assign(frame.pixels.size(), 0);
                generation = 0;
            }
            if (generation == state.stencil_generation)
                return;
            generation = state.stencil_generation;
            const auto box = state.stencil_clear_scissor.value_or(
                std::array<std::int32_t, 4> { 0, 0,
                    static_cast<std::int32_t>(frame.width),
                    static_cast<std::int32_t>(frame.height) });
            const auto right = std::min<std::int64_t>(
                std::int64_t { box[0] } + box[2], frame.width);
            const auto top = std::min<std::int64_t>(
                std::int64_t { box[1] } + box[3], frame.height);
            const auto mask = state.stencil_clear_mask;
            for (auto y = std::max(box[1], 0); y < top; ++y) {
                for (auto x = std::max(box[0], 0); x < right; ++x) {
                    auto& pixel =
                        pixels[static_cast<std::size_t>(y) * frame.width +
                               static_cast<std::size_t>(x)];
                    pixel = static_cast<std::uint8_t>(
                        (pixel & ~mask) | (state.stencil_clear & mask));
                }
            }
        }
    };

    // Standalone core tests do not install a host adapter. The application
    // always installs one, including a failing factory in non-Vulkan builds.
    class ReferenceGlesRenderer final : public GlesRenderer {
    public:
        bool draw(DisplayFrame& frame, GlesRenderTargetKey target,
            std::span<const GlesRasterVertex> vertices, std::uint32_t mode,
            const GlesRasterState& state) override
        {
            static_cast<void>(target);
            const bool use_depth = state.depth.attachment && state.depth.test;
            const bool use_stencil =
                state.stencil_identity && state.stencil_test;
            if (!use_depth && !use_stencil)
                return GlesSoftwareRasterizer::draw(frame, vertices, mode, state);
            if (frame.width == 0 || frame.height == 0 ||
                frame.pixels.size() !=
                    static_cast<std::size_t>(frame.width) * frame.height) {
                return false;
            }
            std::lock_guard lock { depth_mutex_ };
            std::span<float> depth;
            std::span<std::uint8_t> stencil;
            if (use_depth) {
                const auto [entry, inserted] =
                    depth_buffers_.try_emplace(state.depth.attachment);
                if (inserted)
                    discard_expired_depth();
                entry->second.owner = state.resource_owner;
                entry->second.prepare(frame, state.depth);
                depth = entry->second.pixels;
            }
            if (use_stencil) {
                const auto [entry, inserted] =
                    stencil_buffers_.try_emplace(state.stencil_identity);
                if (inserted)
                    discard_expired_depth();
                entry->second.owner = state.resource_owner;
                entry->second.prepare(frame, state);
                stencil = entry->second.pixels;
            }
            return GlesSoftwareRasterizer::draw(
                frame, vertices, mode, state, depth, stencil);
        }

        bool synchronize(DisplayFrame& frame, GlesRenderTargetKey target,
            std::optional<HostRectangle>* readback_damage,
            ReadbackStamp* stamp) override
        {
            static_cast<void>(target);
            if (stamp)
                *stamp = { };
            if (readback_damage != nullptr) {
                *readback_damage =
                    HostRectangle { 0, 0, frame.width, frame.height };
            }
            return true;
        }

        bool flush(GlesRenderTargetKey target) override
        {
            static_cast<void>(target);
            return true;
        }

        bool finish(GlesRenderTargetKey target) override
        {
            static_cast<void>(target);
            return true;
        }

        void invalidate(GlesRenderTargetKey target) override
        {
            static_cast<void>(target);
        }

        bool release(std::span<const GlesRenderTargetKey> targets) override
        {
            static_cast<void>(targets);
            std::lock_guard lock { depth_mutex_ };
            discard_expired_depth();
            return true;
        }

        bool release_owner(std::uint64_t owner) override
        {
            std::lock_guard lock { depth_mutex_ };
            std::erase_if(stencil_buffers_, [owner](const auto& entry) {
                return entry.first.expired() || entry.second.owner == owner;
            });
            std::erase_if(depth_buffers_, [owner](const auto& entry) {
                return entry.first.expired() || entry.second.owner == owner;
            });
            return true;
        }

        [[nodiscard]] std::string_view name() const override
        {
            return "iLEmu GLES 1.1 reference";
        }

        [[nodiscard]] bool accelerated() const override { return false; }
        [[nodiscard]] bool software_fallback_allowed() const override
        {
            return false;
        }
        [[nodiscard]] PerfFallbackReason failure_reason() const override
        {
            return PerfFallbackReason::None;
        }

    private:
        void discard_expired_depth()
        {
            std::erase_if(stencil_buffers_,
                [](const auto& entry) { return entry.first.expired(); });
            std::erase_if(depth_buffers_,
                [](const auto& entry) { return entry.first.expired(); });
        }

        // Color invalidation and attachment rebinding leave renderbuffer
        // contents intact. Weak identity keeps deleted storage reclaimable.
        std::mutex depth_mutex_;
        std::map<std::weak_ptr<const void>, ReferenceStencilBuffer,
            std::owner_less<>>
            stencil_buffers_;
        std::map<std::weak_ptr<const void>, ReferenceDepthBuffer,
            std::owner_less<>> depth_buffers_;
    };

    struct SharedRendererState {
        std::mutex mutex;
        GlesAcceleratedFactory accelerated_factory { };
        GlesBackend backend { GlesBackend::Auto };
        std::filesystem::path pipeline_cache;
        VulkanPresenterConfiguration presenter;
        std::shared_ptr<GlesRenderer>* renderer { };
    };

    SharedRendererState& shared_renderer_state()
    {
        static SharedRendererState state;
        return state;
    }

    std::shared_ptr<GlesRenderer> create_renderer(GlesBackend backend,
        const std::filesystem::path& pipeline_cache,
        const VulkanPresenterConfiguration& presenter)
    {
        const auto factory = shared_renderer_state().accelerated_factory;
        if (!factory && backend != GlesBackend::Vulkan) {
            return std::make_shared<ReferenceGlesRenderer>();
        }

        std::string failure { "no host graphics factory was registered" };
        auto renderer = factory
            ? factory(pipeline_cache,
                  presenter.create_surface ? &presenter : nullptr,
                  backend == GlesBackend::Software
                      ? GlesDeviceSelection::SoftwareOnly
                      : GlesDeviceSelection::PreferHardware,
                  &failure)
            : nullptr;
        if (renderer)
            return std::shared_ptr<GlesRenderer> { std::move(renderer) };
        performance_counters().record_fallback(
            PerfFallbackReason::VulkanUnavailable);
        throw std::runtime_error { "Vulkan GLES backend unavailable: " + failure };
    }

    std::shared_ptr<GlesRenderer>& renderer_slot(GlesBackend backend,
        const std::filesystem::path& pipeline_cache,
        const VulkanPresenterConfiguration& presenter)
    {
        // Register this holder's destructor only after create_renderer()
        // returns. Vulkan ICDs may register their own process-lifetime teardown
        // during device creation; the renderer must be destroyed before those
        // callbacks.
        static std::shared_ptr<GlesRenderer> renderer =
            create_renderer(backend, pipeline_cache, presenter);
        return renderer;
    }

} // namespace

std::shared_ptr<HostSurface> GlesRenderer::create_surface(HostSurfaceKey key,
    HostSurfaceDescriptor descriptor,
    std::span<const std::uint32_t> initial_pixels)
{
    return make_host_surface(key, descriptor, initial_pixels);
}

std::unique_ptr<CommandEncoder> GlesRenderer::create_command_encoder()
{
    return make_cpu_command_encoder();
}

bool GlesRenderer::capture_readback(HostSurface& surface,
    HostSurface::CpuSnapshot& snapshot, ReadbackStamp& stamp,
    PerfCpuMapReason reason, std::optional<HostRectangle>* readback_damage)
{
    if (!surface.work_succeeded(gles_executing_work_sequence()))
        return false;
    snapshot = surface.snapshot_cpu(reason);
    return synchronize(snapshot.frame, surface.key(), readback_damage, &stamp);
}

bool GlesRenderer::read_surface(HostSurface& surface, DisplayFrame& output,
    PerfCpuMapReason reason, bool* cache_committed,
    std::optional<HostRectangle>* readback_damage)
{
    if (cache_committed)
        *cache_committed = false;
    if (readback_damage)
        readback_damage->reset();
    // A second reader may publish its cache after our snapshot but before our
    // native check. If that check copies no pixels, our stale CPU snapshot is
    // not a captured GPU result. Retry instead of returning it as successful.
    constexpr unsigned maximum_cache_attempts = 3;
    for (unsigned attempt = 0; attempt < maximum_cache_attempts; ++attempt) {
        HostSurface::CpuSnapshot snapshot { };
        ReadbackStamp stamp;
        if (!capture_readback(surface, snapshot, stamp, reason, readback_damage))
            return false;
        const auto committed = surface.commit_cpu_readback(snapshot);
        // A CPU-current snapshot is already a captured boundary. A later
        // admitted writer can prevent publishing its cache without making
        // those captured pixels stale. GPU-newer unstamped shadows still retry.
        if (!committed && stamp.renderer == 0 &&
            snapshot.gpu_generation > snapshot.cpu_generation)
            continue;
        if (committed)
            acknowledge_readback(surface.key(), stamp);
        if (cache_committed)
            *cache_committed = committed;
        output = std::move(snapshot.frame);
        return true;
    }
    return false;
}

bool GlesRenderer::map_cpu(HostSurface& surface, bool read,
    PerfCpuMapReason reason, std::optional<HostRectangle>* readback_damage)
{
    if (readback_damage)
        readback_damage->reset();
    if (!read)
        return true;
    bool committed = false;
    DisplayFrame output;
    return read_surface(surface, output, reason, &committed, readback_damage) &&
           committed;
}

HostNativeImage GlesRenderer::native_image(const HostSurface& surface) const
{
    static_cast<void>(surface);
    return { };
}

HostGraphicsDevice::PresentResult GlesRenderer::present(
    const std::shared_ptr<HostSurface>& surface)
{
    static_cast<void>(surface);
    return PresentResult::Failed;
}

bool GlesRenderer::native_presentation_available() const { return false; }

bool GlesRenderer::refresh_presentation_surface() { return false; }

void configure_gles_accelerated_factory(GlesAcceleratedFactory factory)
{
    auto& state = shared_renderer_state();
    std::lock_guard lock { state.mutex };
    if (state.renderer != nullptr && *state.renderer &&
        state.accelerated_factory != factory) {
        throw std::logic_error {
            "GLES factory cannot change after renderer initialization"
        };
    }
    state.accelerated_factory = factory;
}

void configure_gles_backend(GlesBackend backend)
{
    auto& state = shared_renderer_state();
    std::lock_guard lock { state.mutex };
    if (state.renderer != nullptr && *state.renderer &&
        state.backend != backend) {
        throw std::logic_error {
            "GLES backend cannot change after renderer initialization"
        };
    }
    state.backend = backend;
}

std::uint64_t allocate_gles_renderer_owner()
{
    static std::atomic<std::uint64_t> next_owner { 1 };
    for (;;) {
        const auto owner = next_owner.fetch_add(1, std::memory_order_relaxed);
        if (owner != 0)
            return owner;
    }
}

void configure_gles_pipeline_cache(std::filesystem::path path)
{
    auto& state = shared_renderer_state();
    std::lock_guard lock { state.mutex };
    if (state.renderer != nullptr && *state.renderer) {
        throw std::logic_error {
            "GLES pipeline cache path cannot change after initialization"
        };
    }
    state.pipeline_cache = std::move(path);
}

void configure_gles_vulkan_presenter(VulkanPresenterConfiguration configuration)
{
    auto& state = shared_renderer_state();
    std::lock_guard lock { state.mutex };
    if (state.renderer != nullptr && *state.renderer) {
        throw std::logic_error {
            "Vulkan presenter cannot change after renderer initialization"
        };
    }
    state.presenter = std::move(configuration);
}

std::string_view gles_backend_name(GlesBackend backend)
{
    switch (backend) {
    case GlesBackend::Auto:
        return "auto";
    case GlesBackend::Software:
        return "software";
    case GlesBackend::Vulkan:
        return "vulkan";
    }
    return "unknown";
}

std::shared_ptr<GlesRenderer> shared_gles_renderer()
{
    auto& state = shared_renderer_state();
    std::lock_guard lock { state.mutex };
    if (state.renderer == nullptr)
        state.renderer = &renderer_slot(
            state.backend, state.pipeline_cache, state.presenter);
    if (!*state.renderer)
        *state.renderer = create_renderer(
            state.backend, state.pipeline_cache, state.presenter);
    return *state.renderer;
}

void release_gles_render_targets(std::span<const GlesRenderTargetKey> targets)
{
    if (targets.empty())
        return;
    auto& state = shared_renderer_state();
    std::lock_guard lock { state.mutex };
    if (state.renderer != nullptr && *state.renderer)
        (*state.renderer)->release(targets);
}

void shutdown_gles_renderer()
{
    shutdown_gles_program_worker();
    auto& state = shared_renderer_state();
    std::lock_guard lock { state.mutex };
    if (state.renderer != nullptr)
        state.renderer->reset();
}

} // namespace ilemu
