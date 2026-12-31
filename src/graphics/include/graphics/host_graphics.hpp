// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Define host surface storage, synchronization and accelerated
// drawing contracts.

#pragma once

#include <chrono>
#include <compare>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

#include "graphics/display.hpp"
#include "foundation/performance.hpp"

namespace ilemu {

struct HostSurfaceKey {
    std::uint64_t owner { };
    std::uint64_t surface { };

    auto operator<=>(const HostSurfaceKey&) const = default;
};

struct HostSurfaceDescriptor {
    std::uint32_t width { };
    std::uint32_t height { };
    std::uint32_t bytes_per_row { };
    std::uint32_t pixel_format { };
    PerfSurfaceKind kind { PerfSurfaceKind::Unknown };
};

struct HostRectangle {
    std::int32_t x { };
    std::int32_t y { };
    std::uint32_t width { };
    std::uint32_t height { };

    bool operator==(const HostRectangle&) const = default;
};

struct HostPoint {
    float x { };
    float y { };
};

struct HostTexturedVertex {
    HostPoint position { };
    HostPoint texture { };
    // Homogeneous W used for projective texture interpolation.  A value of
    // one preserves the affine behavior of the original MBX2D path.
    float perspective { 1.0F };
};

enum class HostCompositeMode : std::uint8_t {
    Copy,
    SourceOver,
    PremultipliedSourceOver,
    ConstantAlphaCrossfade,
};

enum class HostFilter : std::uint8_t {
    Nearest,
    Linear,
};

enum class HostRotation : std::uint8_t {
    Identity,
    Clockwise90,
    Rotate180,
    Clockwise270,
    FlipVertical,
};

struct CameraScanout;
class GlesWorkCompletion;
class HostSurface;

class HostSurfacePresentationLease {
public:
    ~HostSurfacePresentationLease();
    // Set only during preparation, before handing this lease to the panel.
    std::shared_ptr<const CameraScanout> camera;

private:
    friend std::shared_ptr<HostSurfacePresentationLease>
    make_host_surface_presentation_lease(std::shared_ptr<HostSurface> surface,
        std::shared_ptr<void> native_lifetime);
    HostSurfacePresentationLease(std::shared_ptr<HostSurface> surface,
        std::shared_ptr<void> native_lifetime);

    // Retire the renderer owner after releasing the content lease and surface.
    std::shared_ptr<void> native_lifetime_;
    std::shared_ptr<HostSurface> surface_;
};

// Cross-frontend surface identity. The CPU and GPU generations describe which
// representation is authoritative; a backend owns the native image for key().
class HostSurface {
public:
    class CpuMapping {
    public:
        CpuMapping(CpuMapping&& other) noexcept;
        CpuMapping& operator=(CpuMapping&&) = delete;
        ~CpuMapping();

        [[nodiscard]] DisplayFrame& frame();
        [[nodiscard]] const DisplayFrame& frame() const;
        // Read the pixel generation under the mapping's existing surface lock.
        [[nodiscard]] std::uint64_t generation() const
        {
            return surface_->cpu_generation_;
        }
        [[nodiscard]] std::uint64_t gpu_generation() const
        {
            return surface_->gpu_generation_;
        }
        [[nodiscard]] bool needs_full_readback() const
        {
            return surface_->cpu_shadow_released_;
        }
        // Narrows a write mapping to the pixels actually modified. Omitting
        // this keeps the conservative full-surface damage used by callers
        // that expose the raw mapping to arbitrary software.
        void set_damage(HostRectangle damage) { damage_ = damage; }

    private:
        friend class HostSurface;
        friend class SurfaceStore;
        // Publish while the mapping still excludes other writers. A caller
        // recording a matching guest image must use this exact generation.
        [[nodiscard]] std::uint64_t commit_write()
        {
            if (write_) {
                write_ = false;
                surface_->mark_cpu_write_locked(damage_);
            }
            return generation();
        }
        void cancel_unmodified_write() { write_ = false; }

        CpuMapping(HostSurface& surface, bool write);

        HostSurface* surface_ { };
        std::unique_lock<std::mutex> lock_;
        bool write_ { };
        std::optional<HostRectangle> damage_;
    };

    HostSurface(HostSurfaceKey key, HostSurfaceDescriptor descriptor,
        std::span<const std::uint32_t> initial_pixels = { });

    [[nodiscard]] HostSurfaceKey key() const { return key_; }
    [[nodiscard]] HostSurfaceDescriptor descriptor() const
    {
        return descriptor_;
    }
    // Exact host work dependency, independent of CPU/GPU pixel generations.
    [[nodiscard]] std::shared_ptr<const GlesWorkCompletion> writer() const;
    // The serial core records an accepted FIFO read before yielding to another
    // guest. Legacy core writers must await this observer before mutation.
    [[nodiscard]] std::shared_ptr<const GlesWorkCompletion> reader() const;
    void record_read(std::shared_ptr<const GlesWorkCompletion> completion);
    // Queue admission only: no GPU/guest work while this short lock is held.
    // A previous failed write quarantines the image. Only an exact FIFO
    // successor can be admitted while its predecessor is pending.
    [[nodiscard]] bool begin_write(
        std::shared_ptr<const GlesWorkCompletion> completion,
        std::shared_ptr<const GlesWorkCompletion>& previous,
        const std::shared_ptr<const GlesWorkCompletion>& predecessor = { });
    void abandon_write(const std::shared_ptr<const GlesWorkCompletion>& completion,
        std::shared_ptr<const GlesWorkCompletion> previous);
    // A queued reader ignores writers admitted after its own FIFO position.
    // Outside that FIFO, zero means all currently accepted writers matter.
    [[nodiscard]] bool work_succeeded(std::uint64_t through = 0) const;
    struct Generations {
        std::uint64_t cpu, gpu;
        [[nodiscard]] bool gpu_newer() const { return gpu > cpu; }
    };
    // Compare both representations under one surface lock.
    [[nodiscard]] Generations generations() const;
    [[nodiscard]] bool initial_zero_fill() const;
    [[nodiscard]] std::uint64_t cpu_generation() const;
    [[nodiscard]] std::uint64_t gpu_generation() const;
    [[nodiscard]] std::uint64_t pixel_generation() const;
    [[nodiscard]] bool presentation_leased() const;
    // Published by the render FIFO only after a successful shared-target
    // flush. Any later writer revokes the region before it can be reused.
    void set_camera_scanout(std::shared_ptr<const CameraScanout> camera);
    [[nodiscard]] std::shared_ptr<const CameraScanout> camera_scanout() const;
    void mark_scanout_presentation();
    [[nodiscard]] std::uint64_t scanout_presentation_sequence() const;
    [[nodiscard]] CpuMapping map_cpu(
        bool write, PerfCpuMapReason reason = PerfCpuMapReason::Internal);
    // No driver work: return empty if a GPU readback is needed. The check and
    // mapping share the same lock, so later GPU writes cannot race a CPU merge.
    [[nodiscard]] std::optional<CpuMapping> try_map_current_cpu(
        bool write, PerfCpuMapReason reason = PerfCpuMapReason::Internal);
    struct CpuSnapshot {
        DisplayFrame frame;
        std::uint64_t cpu_generation, gpu_generation;
        bool needs_full_readback {};
    };
    // Copies host-owned pixels while locked; callers must release the lock
    // before driver/GPU work. A stale snapshot never overwrites newer pixels.
    [[nodiscard]] CpuSnapshot snapshot_cpu(PerfCpuMapReason reason) const;
    [[nodiscard]] bool commit_cpu_readback(const CpuSnapshot& snapshot);
    void replace_cpu(std::span<const std::uint32_t> pixels);
    void replace_cpu(std::vector<std::uint32_t>&& pixels);
    // Publish a full CPU image with immutable pixels for an asynchronous consumer.
    [[nodiscard]] std::shared_ptr<const DisplayFrame> replace_cpu_retained(
        std::vector<std::uint32_t>&& pixels);
    // Consume a readback baseline and keep a complete immutable image for
    // future draws. A still-borrowed baseline stays immutable via COW.
    // Prepare the new host image before publishing guest pixels. The publisher
    // can lock guest pages, but must not call into this surface or a driver.
    [[nodiscard]] std::shared_ptr<const DisplayFrame> replace_cpu_retained_region(
        HostRectangle rectangle, std::span<const std::uint32_t> pixels,
        std::shared_ptr<const DisplayFrame> baseline,
        const std::function<bool()>& publish_guest,
        std::optional<std::uint32_t> solid = std::nullopt);
    void replace_cpu_region(
        HostRectangle rectangle, std::span<const std::uint32_t> pixels);
    [[nodiscard]] std::optional<HostRectangle> cpu_damage() const;
    [[nodiscard]] std::vector<HostRectangle> cpu_damage_rectangles() const;
    // Returns all retained pixel damage newer than generation. If the caller
    // is older than the bounded history, the conservative full surface is
    // returned.
    [[nodiscard]] std::vector<HostRectangle> damage_since(
        std::uint64_t generation) const;
    // Called after queueing a native image write and after a completed
    // GPU-to-CPU transfer, respectively.
    [[nodiscard]] std::uint64_t mark_gpu_write();
    [[nodiscard]] std::uint64_t mark_gpu_write(HostRectangle damage);
    [[nodiscard]] std::uint64_t mark_gpu_write(
        std::span<const HostRectangle> damage);
    [[nodiscard]] bool opaque_alpha() const;
    void mark_cpu_synchronized(std::uint64_t gpu_generation);
    void mark_gpu_synchronized(std::uint64_t cpu_generation);

private:
    friend class HostSurfacePresentationLease;
    struct DamageRecord {
        std::uint64_t generation { };
        std::vector<HostRectangle> rectangles;
    };

    [[nodiscard]] const DisplayFrame& current_cpu_frame_locked() const;
    [[nodiscard]] DisplayFrame& mutable_cpu_frame_locked();
    [[nodiscard]] std::size_t pixel_count() const
    {
        return static_cast<std::size_t>(descriptor_.width) * descriptor_.height;
    }
    void ensure_cpu_pixels_locked();
    void mark_cpu_write_locked(
        std::optional<HostRectangle> damage = std::nullopt);
    void record_damage_locked(
        std::uint64_t generation, std::span<const HostRectangle> rectangles);
    void trim_damage_history_locked() noexcept;
    void retain_presentation_lease();
    void release_presentation_lease();

    HostSurfaceKey key_;
    HostSurfaceDescriptor descriptor_;
    mutable std::mutex mutex_;
    DisplayFrame cpu_frame_;
    struct RetainedCpuPublication;
    std::shared_ptr<RetainedCpuPublication> retained_cpu_frame_;
    bool cpu_shadow_released_ {};
    std::shared_ptr<const GlesWorkCompletion> writer_;
    std::shared_ptr<const GlesWorkCompletion> reader_;
    std::shared_ptr<const CameraScanout> camera_scanout_;
    mutable std::uint64_t opaque_alpha_generation_ { 0 };
    mutable bool opaque_alpha_ { false };
    std::uint64_t next_generation_ { 1 };
    std::uint64_t cpu_generation_ { 1 };
    std::uint64_t gpu_generation_ { };
    std::vector<HostRectangle> cpu_damage_;
    std::deque<DamageRecord> damage_history_;
    std::uint64_t discarded_damage_generation_ { };
    std::uint64_t presentation_lease_count_ { };
    std::uint64_t scanout_presentation_sequence_ { };
};

[[nodiscard]] std::shared_ptr<HostSurfacePresentationLease>
make_host_surface_presentation_lease(std::shared_ptr<HostSurface> surface,
    std::shared_ptr<void> native_lifetime = { });

class CommandEncoder {
public:
    virtual ~CommandEncoder() = default;
    // A null source denotes a rectangular fill. Only thread-independent
    // encoders with a ready slot and bounded setup work may opt in.
    [[nodiscard]] virtual bool can_assist_draw(
        const HostSurface*, const HostSurface&, HostCompositeMode, bool /*ordered_quad*/) const
    {
        return false;
    }
    [[nodiscard]] virtual bool fill(
        const std::shared_ptr<HostSurface>& destination,
        HostRectangle rectangle, std::uint32_t argb,
        HostCompositeMode mode = HostCompositeMode::Copy,
        std::uint8_t global_alpha = 0xffU) = 0;
    [[nodiscard]] virtual bool copy(const std::shared_ptr<HostSurface>& source,
        const std::shared_ptr<HostSurface>& destination,
        HostRectangle source_rectangle, HostRectangle destination_rectangle,
        HostCompositeMode mode = HostCompositeMode::Copy,
        std::uint8_t global_alpha = 0xffU,
        HostFilter filter = HostFilter::Nearest,
        HostRotation rotation = HostRotation::Identity,
        std::optional<HostRectangle> clip = std::nullopt) = 0;
    // Four-vertex quads preserve the firmware rasterizer's triangle order:
    // (0, 1, 2) has priority over (0, 2, 3) in their tolerance overlap.
    // The software encoder is the pixel-reference implementation; native
    // backends must apply blending at most once per covered pixel.
    [[nodiscard]] virtual bool fill_quad(const std::shared_ptr<HostSurface>&,
        std::span<const HostPoint>, HostRectangle, std::uint32_t,
        HostCompositeMode, std::uint8_t)
    {
        return false;
    }
    [[nodiscard]] virtual bool copy_quad(const std::shared_ptr<HostSurface>&,
        const std::shared_ptr<HostSurface>&,
        std::span<const HostTexturedVertex>, HostRectangle, HostRectangle,
        HostCompositeMode, std::uint8_t, HostFilter)
    {
        return false;
    }
    // Triangle-list coordinates use the top-left HostSurface pixel space.
    // Backends may decline these optional primitives so the frontend can keep
    // its established software rasterizer as the semantic fallback.
    [[nodiscard]] virtual bool fill_triangles(
        const std::shared_ptr<HostSurface>&, std::span<const HostPoint>,
        HostRectangle, std::uint32_t, HostCompositeMode, std::uint8_t)
    {
        return false;
    }
    [[nodiscard]] virtual bool copy_triangles(
        const std::shared_ptr<HostSurface>&,
        const std::shared_ptr<HostSurface>&,
        std::span<const HostTexturedVertex>, HostRectangle, HostCompositeMode,
        std::uint8_t, HostFilter)
    {
        return false;
    }
    // Submit never implies completion. finish() is the explicit wait point.
    [[nodiscard]] virtual bool submit(
        PerfSubmitReason reason = PerfSubmitReason::Other) = 0;
    [[nodiscard]] virtual bool finish(
        PerfSubmitReason reason = PerfSubmitReason::Other) = 0;
    // Succeed only after observing the same completion as finish(), without
    // recording commands or waiting on an unfinished submission. A decline
    // leaves the full finish operation with the FIFO worker.
    [[nodiscard]] virtual bool try_finish() { return false; }
};

struct HostNativeImage {
    enum class Api : std::uint8_t {
        None,
        Vulkan,
    };

    Api api { Api::None };
    std::uintptr_t device { };
    std::uintptr_t image { };
    std::uint32_t layout { };
    HostSurfaceDescriptor descriptor;
    std::uint64_t generation { };
};

class HostMetalDevice;

class HostGraphicsDevice {
public:
    enum class PresentResult : std::uint8_t {
        Queued,
        Skipped,
        Failed,
    };

    virtual ~HostGraphicsDevice() = default;
    virtual std::shared_ptr<HostMetalDevice> metal_device() { return {}; }
    [[nodiscard]] virtual std::shared_ptr<HostSurface> create_surface(
        HostSurfaceKey key, HostSurfaceDescriptor descriptor,
        std::span<const std::uint32_t> initial_pixels = { }) = 0;
    [[nodiscard]] virtual std::unique_ptr<CommandEncoder>
    create_command_encoder() = 0;
    [[nodiscard]] virtual bool map_cpu(HostSurface& surface, bool read,
        PerfCpuMapReason reason = PerfCpuMapReason::GpuReadback,
        std::optional<HostRectangle>* readback_damage = nullptr) = 0;
    [[nodiscard]] virtual HostNativeImage native_image(
        const HostSurface& surface) const = 0;
    [[nodiscard]] virtual PresentResult present(
        const std::shared_ptr<HostSurface>& surface) = 0;
    [[nodiscard]] virtual PresentResult present(
        const std::shared_ptr<HostSurface>& surface,
        std::chrono::nanoseconds nominal_period)
    {
        static_cast<void>(nominal_period);
        return present(surface);
    }
    [[nodiscard]] virtual bool native_presentation_available() const = 0;
    // Quiesce and release only the native window-presentation objects while
    // retaining render targets and the rest of the graphics device. Frontends
    // call this before replacing a window during software presentation
    // fallback. A backend that still has native presentation state must opt in
    // explicitly rather than allowing its window to be destroyed underneath it.
    [[nodiscard]] virtual bool release_presentation_surface()
    {
        return !native_presentation_available();
    }
    // Rebind a native presentation surface after a host window is recreated.
    // Software backends have no surface to refresh and keep the default no-op.
    [[nodiscard]] virtual bool refresh_presentation_surface() { return false; }
};

[[nodiscard]] std::shared_ptr<HostSurface> make_host_surface(HostSurfaceKey key,
    HostSurfaceDescriptor descriptor,
    std::span<const std::uint32_t> initial_pixels = { });
[[nodiscard]] std::unique_ptr<CommandEncoder> make_cpu_command_encoder();

} // namespace ilemu
