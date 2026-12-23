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
#include <cmath>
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

std::optional<std::uint32_t> GlesDepth24Attachment::quantize(float depth)
{
    if (!std::isfinite(depth))
        return std::nullopt;
    return static_cast<std::uint32_t>(std::lround(
        static_cast<double>(std::clamp(depth, 0.0F, 1.0F)) * maximum_sample));
}

bool GlesAttachmentClear::execute() const
{
    if (depth && !(region ? depth->clear_region(depth_value, *region) : depth->clear(depth_value)))
        return false;
    return !stencil || (region ? stencil->clear_stencil_region(stencil_value, stencil_mask, *region)
                               : stencil->clear_stencil(stencil_value, stencil_mask));
}

template <class T>
void GlesAttachmentPixels<T>::prepare(std::uint32_t width, std::uint32_t height,
    const std::shared_ptr<const std::vector<Clear>>& clears)
{
    const auto size = static_cast<std::size_t>(width) * height;
    if (pixels.size() != size) {
        pixels.assign(size, std::is_same_v<T, float> ? T { 1 } : T { });
        generation = 0;
    }
    if (!clears)
        return;
    for (const auto& clear : *clears) {
        if (clear.generation <= generation)
            continue;
        const auto [x, y, w, h] =
            clear.scissor.value_or(std::array<std::int32_t, 4> { 0, 0,
                static_cast<std::int32_t>(width),
                static_cast<std::int32_t>(height) });
        const auto left = std::max(x, 0), bottom = std::max(y, 0);
        const auto right =
            std::min<std::int64_t>(std::int64_t { x } + w, width);
        const auto top = std::min<std::int64_t>(std::int64_t { y } + h, height);
        for (auto row = bottom; row < top && right > left; ++row) {
            auto* begin =
                pixels.data() + static_cast<std::size_t>(row) * width + left;
            if constexpr (std::is_same_v<T, float>)
                std::fill_n(
                    begin, right - left, std::clamp(clear.value, 0.0F, 1.0F));
            else {
                for (auto* pixel = begin; pixel != begin + (right - left);
                    ++pixel)
                    *pixel = static_cast<T>(
                        (*pixel & ~clear.mask) | (clear.value & clear.mask));
            }
        }
        generation = clear.generation;
    }
}

template struct GlesAttachmentPixels<float>;
template struct GlesAttachmentPixels<std::uint8_t>;

namespace {

    template <class T> struct ReferenceBuffer {
        GlesAttachmentPixels<T> storage;
        std::uint64_t owner { };
    };



    bool valid_region(HostRectangle area, std::uint32_t width, std::uint32_t height)
    {
        return area.x >= 0 && area.y >= 0 && area.width <= width && area.height <= height &&
            static_cast<std::uint32_t>(area.x) <= width - area.width &&
            static_cast<std::uint32_t>(area.y) <= height - area.height;
    }

    class ReferenceDepth24 final : public GlesDepth24Attachment {
    public:
        ReferenceDepth24(std::uint32_t width, std::uint32_t height)
            : width_(width)
            , height_(height)
            , samples_(static_cast<std::size_t>(width) * height)
        {
        }

        bool clear(float depth) override
        {
            return clear_region(depth, { 0, 0, width_, height_ });
        }

        bool clear_region(float depth, HostRectangle area) override
        {
            const auto sample = quantize(depth);
            if (!sample || !valid_region(area, width_, height_))
                return false;
            const std::lock_guard lock { mutex_ };
            for (std::uint32_t y = 0; y < area.height; ++y) {
                const auto row = (static_cast<std::size_t>(area.y) + y) * width_;
                std::fill_n(samples_.data() + row + area.x, area.width, *sample);
            }
            initialized_ = true;
            return true;
        }

        std::optional<float> read(std::uint32_t x, std::uint32_t y) override
        {
            const std::lock_guard lock { mutex_ };
            if (!initialized_ || x >= width_ || y >= height_)
                return std::nullopt;
            return normalized(samples_[static_cast<std::size_t>(y) * width_ + x]);
        }

    private:
        std::uint32_t width_, height_;
        std::vector<std::uint32_t> samples_;
        std::mutex mutex_;
        bool initialized_ { };
    };

    class ReferenceStencil8 final : public GlesStencil8Attachment {
    public:
        ReferenceStencil8(std::uint32_t width, std::uint32_t height)
            : width_(width)
            , height_(height)
            , samples_(static_cast<std::size_t>(width) * height)
        {
        }

        bool clear_stencil(std::uint8_t value, std::uint8_t mask) override
        {
            return clear_stencil_region(value, mask, { 0, 0, width_, height_ });
        }

        bool clear_stencil_region(std::uint8_t value, std::uint8_t mask, HostRectangle area) override
        {
            if (!valid_region(area, width_, height_))
                return false;
            if (!mask)
                return true;
            const std::lock_guard lock { mutex_ };
            for (std::uint32_t y = 0; y < area.height; ++y) {
                const auto row = (static_cast<std::size_t>(area.y) + y) * width_;
                auto* samples = samples_.data() + row + area.x;
                for (std::uint32_t x = 0; x < area.width; ++x)
                    samples[x] = static_cast<std::uint8_t>((samples[x] & ~mask) | (value & mask));
            }
            initialized_ = true;
            return true;
        }

        std::optional<std::uint8_t> read_stencil(std::uint32_t x, std::uint32_t y) override
        {
            const std::lock_guard lock { mutex_ };
            if (!initialized_ || x >= width_ || y >= height_)
                return std::nullopt;
            return samples_[static_cast<std::size_t>(y) * width_ + x];
        }

    private:
        std::uint32_t width_, height_;
        std::vector<std::uint8_t> samples_;
        std::mutex mutex_;
        bool initialized_ { };
    };

    bool valid_reference_attachment_extent(std::uint32_t width, std::uint32_t height)
    {
        return width != 0 && height != 0 && width <= 4096 && height <= 4096;
    }

    // Standalone core tests do not install a host adapter. The application
    // always installs one, including a failing factory in non-Vulkan builds.
    class ReferenceGlesRenderer final : public GlesRenderer {
    public:
        bool supports_depth24() const noexcept override { return true; }
        bool supports_stencil8() const noexcept override { return true; }
        bool supports_depth24_stencil8() const noexcept override { return true; }

        std::shared_ptr<GlesDepth24Attachment> create_depth24(
            std::uint32_t width, std::uint32_t height) override
        {
            return make_reference_depth24(width, height);
        }

        std::shared_ptr<GlesStencil8Attachment> create_stencil8(
            std::uint32_t width, std::uint32_t height) override
        {
            return make_reference_stencil8(width, height);
        }

        GlesDepthStencilAttachment create_depth24_stencil8(
            std::uint32_t width, std::uint32_t height) override
        {
            return { create_depth24(width, height), create_stencil8(width, height) };
        }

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
                auto& storage = state.depth.storage ? *state.depth.storage
                                                    : entry->second.storage;
                storage.prepare(frame.width, frame.height, state.depth.clears);
                depth = storage.pixels;
            }
            if (use_stencil) {
                const auto [entry, inserted] =
                    stencil_buffers_.try_emplace(state.stencil_identity);
                if (inserted)
                    discard_expired_depth();
                entry->second.owner = state.resource_owner;
                auto& storage = state.stencil_storage ? *state.stencil_storage
                                                      : entry->second.storage;
                auto clears = state.stencil_clears;
                if (!clears && state.stencil_generation)
                    clears = std::make_shared<std::vector<GlesStencilClear>>(
                        1, GlesStencilClear { state.stencil_generation,
                               state.stencil_clear, state.stencil_clear_mask,
                               state.stencil_clear_scissor });
                storage.prepare(frame.width, frame.height, clears);
                stencil = storage.pixels;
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
        std::map<std::weak_ptr<const void>, ReferenceBuffer<std::uint8_t>,
            std::owner_less<>>
            stencil_buffers_;
        std::map<std::weak_ptr<const void>, ReferenceBuffer<float>,
            std::owner_less<>>
            depth_buffers_;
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

std::shared_ptr<GlesDepth24Attachment> make_reference_depth24(std::uint32_t width, std::uint32_t height)
{
    return valid_reference_attachment_extent(width, height)
        ? std::make_shared<ReferenceDepth24>(width, height) : nullptr;
}

std::shared_ptr<GlesStencil8Attachment> make_reference_stencil8(std::uint32_t width, std::uint32_t height)
{
    return valid_reference_attachment_extent(width, height)
        ? std::make_shared<ReferenceStencil8>(width, height) : nullptr;
}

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
