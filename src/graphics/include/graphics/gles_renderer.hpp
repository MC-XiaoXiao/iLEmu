// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Define the renderer backend boundary and select available GLES
// rendering implementations.

#pragma once

#include <compare>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "foundation/performance.hpp"
#include "graphics/gles_program_target.hpp"
#include "graphics/gles_rasterizer.hpp"
#include "graphics/host_graphics.hpp"

namespace ilemu {

struct DisplayFrame;

enum class GlesBackend : std::uint8_t {
    Auto,
    Software,
    Vulkan,
};

enum class GlesDeviceSelection : std::uint8_t {
    PreferHardware,
    SoftwareOnly,
};

using GlesRenderTargetKey = HostSurfaceKey;

class GlesDepth24Attachment {
public:
    static constexpr std::uint32_t maximum_sample = 0x00ffffff;

    [[nodiscard]] static std::optional<std::uint32_t> quantize(float depth);
    [[nodiscard]] static constexpr float normalized(std::uint32_t sample)
    {
        return static_cast<float>(static_cast<double>(sample) / maximum_sample);
    }

    virtual ~GlesDepth24Attachment() = default;
    [[nodiscard]] virtual bool clear(float depth) = 0;
    [[nodiscard]] virtual bool clear_region(float, HostRectangle) { return false; }
    [[nodiscard]] virtual std::optional<float> read(std::uint32_t x, std::uint32_t y) = 0;
};

class GlesStencil8Attachment {
public:
    virtual ~GlesStencil8Attachment() = default;
    [[nodiscard]] virtual bool clear_stencil(std::uint8_t value, std::uint8_t mask) = 0;
    [[nodiscard]] virtual bool clear_stencil_region(std::uint8_t, std::uint8_t, HostRectangle)
    {
        return false;
    }
    [[nodiscard]] virtual std::optional<std::uint8_t> read_stencil(
        std::uint32_t x, std::uint32_t y) = 0;
};

struct GlesDepthStencilAttachment {
    std::shared_ptr<GlesDepth24Attachment> depth;
    std::shared_ptr<GlesStencil8Attachment> stencil;
};

// Standalone attachment operations, captured before dispatch. The rectangle
// is already clipped and transformed to the attachment's host row order.
struct GlesAttachmentClear : GlesDepthStencilAttachment {
    std::optional<HostRectangle> region;
    float depth_value {};
    std::uint8_t stencil_value {}, stencil_mask {};
    [[nodiscard]] bool execute() const;
};

[[nodiscard]] std::shared_ptr<GlesDepth24Attachment> make_reference_depth24(
    std::uint32_t width, std::uint32_t height);
[[nodiscard]] std::shared_ptr<GlesStencil8Attachment> make_reference_stencil8(
    std::uint32_t width, std::uint32_t height);

// Host-side renderer boundary for the guest GLES state model. Backends consume
// already decoded GLES vertices and fixed-function state; they do not depend on
// EGL, CoreSurface, LayerKit, or any guest process details.
class GlesRenderer : public HostGraphicsDevice,
                     public std::enable_shared_from_this<GlesRenderer> {
public:
    struct ReadbackStamp {
        // Zero renderer means no native pixels were materialized.
        std::uint64_t renderer { }, target { }, revision { };
    };
    virtual ~GlesRenderer() = default;

    [[nodiscard]] virtual GlesProgramTarget::Api program_target_api() const
    {
        return GlesProgramTarget::Api::None;
    }
    [[nodiscard]] virtual GlesProgramTarget::Identity
    program_target_identity() const
    {
        return { program_target_api(), { } };
    }
    enum class ProgramTargetLoad { Sample, Preserve, Overwrite };
    // Called on the shared render worker, at the same FIFO boundary as a CPU
    // readback. The snapshot preserves subsequent writes to the source surface.
    [[nodiscard]] virtual std::shared_ptr<GlesProgramTarget>
    capture_program_target(
        std::shared_ptr<HostSurface>, bool /* inverted_vertical */,
        ProgramTargetLoad = ProgramTargetLoad::Sample)
    {
        return { };
    }

    struct ProgramCapture {
        std::shared_ptr<HostSurface> surface;
        std::shared_ptr<GlesProgramTarget> image;
    };
    // Independent, row-preserving snapshots. A backend can share one fence
    // across the batch. Null images retain the CPU readback fallback.
    virtual void capture_program_samples(std::span<ProgramCapture> batch)
    {
        for (auto& item : batch)
            item.image = capture_program_target(item.surface, true);
    }

    [[nodiscard]] std::shared_ptr<HostSurface> create_surface(
        HostSurfaceKey key, HostSurfaceDescriptor descriptor,
        std::span<const std::uint32_t> initial_pixels = { }) override;
    [[nodiscard]] std::unique_ptr<CommandEncoder>
    create_command_encoder() override;
    [[nodiscard]] bool map_cpu(HostSurface& surface, bool read,
        PerfCpuMapReason reason = PerfCpuMapReason::GpuReadback,
        std::optional<HostRectangle>* readback_damage = nullptr) override;
    // Materialize into owned output, without holding HostSurface's lock over
    // GPU work. Cache publication may lose a generation race; output remains
    // the actual captured readback rather than a newer CPU cache substitute.
    [[nodiscard]] bool read_surface(HostSurface& surface, DisplayFrame& output,
        PerfCpuMapReason reason = PerfCpuMapReason::GpuReadback,
        bool* cache_committed = nullptr,
        std::optional<HostRectangle>* readback_damage = nullptr);
    [[nodiscard]] HostNativeImage native_image(
        const HostSurface& surface) const override;
    using HostGraphicsDevice::present;
    [[nodiscard]] PresentResult present(
        const std::shared_ptr<HostSurface>& surface) override;
    [[nodiscard]] bool native_presentation_available() const override;
    [[nodiscard]] bool refresh_presentation_surface() override;

    [[nodiscard]] virtual bool draw(DisplayFrame& frame,
        GlesRenderTargetKey target, std::span<const GlesRasterVertex> vertices,
        std::uint32_t mode, const GlesRasterState& state) = 0;
    // Makes recorded work visible to the host queue without waiting for it.
    [[nodiscard]] virtual bool flush(GlesRenderTargetKey target) = 0;
    // Capture the exact submission in FIFO order. A successful empty probe
    // means completion was synchronous. Polls never wait, blocking calls run
    // only on the render worker. The caller retains the renderer until release.
    using FenceProbe = std::function<bool(bool wait)>;
    [[nodiscard]] virtual bool insert_fence(GlesRenderTargetKey target,
        FenceProbe& /* probe */)
    {
        return finish(target);
    }
    // Waits for recorded work without materializing the target on the CPU.
    [[nodiscard]] virtual bool finish(GlesRenderTargetKey target) = 0;
    // Materializes GPU-resident draws in a host-endian CPU frame at an
    // explicit CPU-map/readback boundary. An immediately visible backend may
    // implement this as a no-op.
    [[nodiscard]] virtual bool synchronize(DisplayFrame& frame,
        GlesRenderTargetKey target,
        std::optional<HostRectangle>* readback_damage = nullptr,
        ReadbackStamp* stamp = nullptr) = 0;
    // A stamped read keeps dirty state until its corresponding CPU cache
    // commit succeeds. Backends reject acknowledgement of a replaced target
    // or newer native write, including reuse with identical damage bounds.
    virtual void acknowledge_readback(
        GlesRenderTargetKey, const ReadbackStamp&)
    {
    }
    // Backends with partial readback serialize CPU-baseline capture with their
    // dirty-state capture. No surface mapping may stay locked over GPU work.
    [[nodiscard]] virtual bool capture_readback(HostSurface& surface,
        HostSurface::CpuSnapshot& snapshot, ReadbackStamp& stamp,
        PerfCpuMapReason reason,
        std::optional<HostRectangle>* readback_damage);
    // Marks a CPU-side clear or another writer as authoritative for the target.
    virtual void invalidate(GlesRenderTargetKey target) = 0;
    // Detaches a lifecycle batch behind one backend submission boundary.
    // Native backends retain its storage until that submission completes.
    // Guest-facing stores already know the complete retiring set.
    virtual bool release(std::span<const GlesRenderTargetKey> targets) = 0;
    // Drops every process-local target and sampled texture associated with an
    // OpenGLES resource owner. The renderer is shared across guest processes,
    // so retiring only render targets would otherwise leave per-process
    // texture cache entries resident until the global LRU budget is reached.
    // False retains ownership/quarantine credit until renderer shutdown.
    [[nodiscard]] virtual bool release_owner(std::uint64_t owner) = 0;
    [[nodiscard]] virtual std::string_view name() const = 0;
    [[nodiscard]] virtual bool accelerated() const = 0;
    // Native queue rendering also works with a CPU Vulkan ICD. Keep physical
    // hardware reporting separate from the host rendering capability above.
    [[nodiscard]] virtual bool hardware_accelerated() const
    {
        return accelerated();
    }
    [[nodiscard]] virtual bool software_fallback_allowed() const = 0;
    [[nodiscard]] virtual PerfFallbackReason failure_reason() const = 0;
    // Approximate live host allocation footprint owned by this renderer. The
    // value is for the unified host-resource view; zero is valid for software
    // backends that do not retain a separate allocation pool.
    [[nodiscard]] virtual std::uint64_t resource_bytes() const noexcept
    {
        return 0;
    }
    [[nodiscard]] virtual bool supports_depth24() const noexcept { return false; }
    [[nodiscard]] virtual std::shared_ptr<GlesDepth24Attachment> create_depth24(
        std::uint32_t, std::uint32_t)
    {
        return {};
    }
    [[nodiscard]] virtual bool supports_stencil8() const noexcept { return false; }
    [[nodiscard]] virtual bool supports_depth24_stencil8() const noexcept { return false; }
    [[nodiscard]] virtual std::shared_ptr<GlesStencil8Attachment> create_stencil8(
        std::uint32_t, std::uint32_t)
    {
        return {};
    }
    [[nodiscard]] virtual GlesDepthStencilAttachment create_depth24_stencil8(
        std::uint32_t, std::uint32_t)
    {
        return {};
    }
};

struct VulkanPresenterConfiguration {
    std::vector<std::string> instance_extensions;
    std::function<std::uintptr_t(std::uintptr_t)> create_surface;
    std::function<std::pair<std::uint32_t, std::uint32_t>()> drawable_size;
};

using GlesAcceleratedFactory = std::unique_ptr<GlesRenderer> (*)(
    const std::filesystem::path&, const VulkanPresenterConfiguration*,
    GlesDeviceSelection, std::string*) noexcept;

// A host adapter supplies the native backend before renderer creation. The
// standalone core retains a reference rasterizer for tests without a host;
// an installed host factory never falls back to that implementation.
void configure_gles_accelerated_factory(GlesAcceleratedFactory factory);

// A renderer owns host-wide Vulkan device/queue state and is shared by all
// guest processes. Per-process EGL/GLES resources remain in OpenGlesHle.
// Configure the host policy before the first renderer is requested.
void configure_gles_backend(GlesBackend backend);
// Allocates a host-wide namespace for process-local renderer resources.
// Owner zero remains reserved for shared CoreSurface targets.
[[nodiscard]] std::uint64_t allocate_gles_renderer_owner();
// The command-line host points this at its writable data partition before the
// first renderer is created. Empty disables persistent Vulkan pipeline data.
void configure_gles_pipeline_cache(std::filesystem::path path);
// Configures an optional host window before Vulkan instance/device creation.
// The callback boundary keeps SDL and native-window types out of the renderer.
void configure_gles_vulkan_presenter(
    VulkanPresenterConfiguration configuration);
[[nodiscard]] std::string_view gles_backend_name(GlesBackend backend);
[[nodiscard]] std::shared_ptr<GlesRenderer> shared_gles_renderer();
// Releases a shared CoreSurface target only when the renderer is still alive;
// unlike shared_gles_renderer(), this never creates a backend during teardown.
void release_gles_render_targets(std::span<const GlesRenderTargetKey> targets);
// Release the host renderer while its graphics driver is still initialized.
// The command-line host calls this after all guest runtimes have unwound.
void shutdown_gles_renderer();

} // namespace ilemu
