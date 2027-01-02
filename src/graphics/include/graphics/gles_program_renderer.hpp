// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "graphics/gles_work_completion.hpp"

#include "graphics/gles_program_state.hpp"
#include "graphics/gles_sampler_state.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/gles_resources.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ilemu {
class SurfaceStore;
class GlesResourceStore;

// Optional Perfetto sections for the work hidden inside inclusive frame
// counters. The desktop build and untraced Android runs emit no events.
class GlesWorkTrace {
public:
#if defined(__ANDROID__)
    explicit GlesWorkTrace(const char* name);
    ~GlesWorkTrace();
    GlesWorkTrace(const GlesWorkTrace&) = delete;
    GlesWorkTrace& operator=(const GlesWorkTrace&) = delete;
private:
    struct State;
    State* state_;
#else
    explicit constexpr GlesWorkTrace(const char*) {}
#endif
};

// Guest memory and object names are decoded before crossing this boundary.
// The host compiler executes GLSL; no host API is exposed to the guest kernel.
struct GlesDeferredTexture {
    virtual ~GlesDeferredTexture() = default;
};

#if defined(__ANDROID__)
// Per acquisition, owned by the render FIFO. Samples retain their physical
// row order. A destination may report a final, full RGBA8 clear to Vulkan.
struct GlesProgramImageState {
    virtual ~GlesProgramImageState() = default;
    // The descriptor is borrowed from the first publication on this FIFO.
    // Only the collecting Vulkan batch may accept a covered sibling.
    virtual bool publish_covered(int) { return false; }
    bool flip_rows {};
    bool sample_initialized {};
    bool import_failed {};
    std::optional<std::uint32_t> solid_color;
};
// The host adapter also accepts legacy AndroidProgramTarget implementations.
GlesProgramImageState* vulkan_program_image_state(GlesProgramTarget&) noexcept;
#endif

struct GlesProgramDraw : GlesFragmentState {
    // A logical query can span packets and worker context switches.
    std::shared_ptr<std::atomic<bool>> samples_passed;
    // Deferred clear. Color uses GL scissor coordinates. Standalone planes
    // carry a separately clipped rectangle in host row order.
    std::optional<std::uint32_t> clear_argb;
    std::shared_ptr<const GlesAttachmentClear> clear_attachments;
    // Snapshot the current color attachment after resolving the FIFO input.
    struct FeedbackSample {
        std::size_t unit;
        GlesSamplerState sampler;
        std::uint32_t width, height;
        bool inverted_vertical;
        std::shared_ptr<const GlesWorkCompletion> producer {};
    };
    std::vector<FeedbackSample> feedback_samples;
    struct DeferredSample {
        std::size_t unit;
        GlesSamplerState sampler;
        // Retain the executor-owned producer until after the texture lease.
        std::shared_ptr<const void> producer;
        std::shared_ptr<GlesDeferredTexture> texture;
        // Same-worker private consumers can acquire their one lease on the
        // FIFO, after this exact deferred producer has executed.
        struct Pending {
            GlesRenderTargetKey key;
            std::shared_ptr<const GlesWorkCompletion> completion;
            std::uint32_t width, height;
            bool inverted;
        };
        std::optional<Pending> pending {};
    };
    std::vector<DeferredSample> deferred_samples;
    // Host-only references. The FIFO resolves the exact publication or
    // captures a synchronized GPU snapshot before issuing the draw.
    struct ResidentSample {
        std::size_t unit;
        std::shared_ptr<GlesRenderer> renderer;
        std::shared_ptr<HostSurface> surface;
        GlesSamplerState sampler;
        bool inverted_vertical;
        std::uint64_t generation;
        std::shared_ptr<void> lifetime;
        std::shared_ptr<const GlesWorkCompletion> producer {};
    };
    std::vector<ResidentSample> resident_samples;
    struct Attribute {
        std::uint32_t location;
        std::uint32_t size { }, type { }, stride { };
        bool normalized { };
        bool integer { };
        std::uint32_t divisor { };
        std::array<std::int32_t, 4> ivalue { 0, 0, 0, 1 };
        std::array<std::uint32_t, 4> uvalue { 0, 0, 0, 1 };
        bool unsigned_int { };
        std::array<float, 4> value { };
        // Preparation-only view. The command publisher snapshots buffer storage
        // before returning; host code never dereferences guest memory.
        std::span<const std::byte> buffer;
        std::size_t offset {}, byte_count {};
    };

    // Offsets survive moving inline storage and growing the spill buffer.
    std::array<std::byte, 512> inline_bytes {};
    std::vector<std::byte> spill;
    std::size_t packed_size {};
    std::span<const std::byte> packed_attributes() const
    {
        return spill.empty() ? std::span { inline_bytes }.first(packed_size)
                             : std::span<const std::byte> { spill };
    }
    std::span<const std::byte> bytes_for(const Attribute& attribute) const
    {
        return attribute.buffer.empty()
            ? packed_attributes().subspan(attribute.offset, attribute.byte_count)
            : attribute.buffer;
    }
    std::span<std::byte> append_attribute(Attribute& attribute, std::size_t size)
    {
        attribute.offset = packed_size;
        attribute.byte_count = size;
        const auto end = (packed_size + size + 3U) & ~std::size_t { 3U };
        if (end > inline_bytes.size()) {
            if (spill.empty())
                spill.assign(inline_bytes.begin(), inline_bytes.begin() + static_cast<std::ptrdiff_t>(packed_size));
            spill.resize(end);
        }
        packed_size = end;
        auto data = spill.empty() ? std::span<std::byte> { inline_bytes } : std::span { spill };
        return data.subspan(attribute.offset, size);
    }
    // Admission already visits every descriptor and bounds the aligned
    // extent of the borrowed data. Live client arrays are packed in place.
    void freeze_attributes(std::size_t borrowed_bytes)
    {
        if (!borrowed_bytes)
            return;
        const auto total = packed_size + borrowed_bytes;
        auto* destination = inline_bytes.data();
        if (total > inline_bytes.size()) {
            const bool promote = spill.empty();
            spill.resize(total);
            if (promote && packed_size)
                std::memcpy(spill.data(), destination, packed_size);
            destination = spill.data();
        }
        for (auto& attribute : attributes) {
            if (attribute.buffer.empty())
                continue;
            attribute.offset = packed_size;
            attribute.byte_count = attribute.buffer.size();
            std::memcpy(destination + packed_size, attribute.buffer.data(), attribute.byte_count);
            packed_size += (attribute.byte_count + 3U) & ~std::size_t { 3U };
            attribute.buffer = {};
        }
    }
    // Additional fragment outputs are captured on the render FIFO and
    // consumed on the core only after the draw ticket has completed.
    struct ColorOutput {
        std::uint32_t slot;
        bool inverted_vertical;
        std::shared_ptr<HostSurface> surface;
        std::shared_ptr<void> lifetime;
        std::shared_ptr<DisplayFrame> frame;
    };
    std::uint32_t primary_slot { };
    std::vector<ColorOutput> color_outputs;
    std::uint32_t program { };
    std::uint32_t vertex_count { };
    struct UniformBuffer {
        std::string block;
        std::uint32_t binding;
        std::vector<std::byte> data;
    };
    std::vector<UniformBuffer> uniform_buffers;
    std::array<std::optional<GlesResourceStore::Sampler>,
        gles_abi::programmable_texture_unit_count>
        samplers;
    std::array<GlesRenderTargetKey, gles_abi::programmable_texture_unit_count>
        resident_sample_targets { };
    // GPU-only IOSurface views do not necessarily have guest mip levels.
    std::array<std::array<std::uint32_t, 2>, gles_abi::programmable_texture_unit_count>
        rectangle_sizes {};
    // One bank each for 2D, cube, 3D and 2D array bindings.
    std::array<std::uint32_t, 4 * gles_abi::programmable_texture_unit_count>
        textures { };
    // A queued packet freezes the extent once. Direct callers can populate
    // any bank, including sparse bindings without program reflection.
    std::optional<std::uint8_t> frozen_texture_count;
    // An EGL-only resident pass needs parameters but no guest levels. The
    // packet owns this view and never moves after installing it.
    std::span<const GlesResourceStore::Texture> resident_parameters;
    [[nodiscard]] std::span<const std::uint32_t> texture_bindings() const
    {
        constexpr auto bank = gles_abi::programmable_texture_unit_count;
        static constexpr std::array<std::uint32_t, 3 * bank> empty {};
        const std::span<const std::uint32_t> all { textures };
        if (frozen_texture_count)
            return all.first(*frozen_texture_count);
        auto used = std::ranges::equal(all.subspan(bank), empty) ? all.first(bank) : all;
        while (!used.empty() && !used.back())
            used = used.first(used.size() - 1);
        return used;
    }
    // Captures for the 2D bank. A fused resident sample pins the exact
    // attachment for this draw only. Other captures are immutable copies.
    std::array<std::shared_ptr<GlesProgramTarget>,
        gles_abi::programmable_texture_unit_count> sampled_images { };
    std::array<bool, gles_abi::programmable_texture_unit_count> flip_sample_rows {};
#if defined(__ANDROID__)
    // Set only for owned surfaces. Client mappings can change their pixels
    // without advancing the host generation and need revision-based uploads.
    std::uint32_t generation_cached_units {};
#endif
    std::vector<Attribute> attributes;
    std::vector<std::uint16_t> indices;
    std::vector<std::uint32_t> indices_u32;
    std::uint32_t instance_count { 1 };
    const GlesProgramState::Program* state { };
    [[nodiscard]] bool overwrites_color(const DisplayFrame& frame,
        std::uint32_t mode, const GlesRasterState& raster) const;
    // Reuse bounded snapshots while the COW uniform storage is unchanged.
    bool cache_uniforms {};
    // Opt-in renderers consume this immutable COW handle on queued draws.
    // Direct draws and other backends keep the original state interface.
    std::optional<GlesProgramState::Uniforms> uniform_snapshot;
    bool stencil_attachment { };
    bool depth_test { };
    bool depth_write { true };
    bool dither_enabled { true };
    std::uint32_t depth_function { 0x0201U };
    float depth_clear { 1.0F };
    std::uint64_t depth_generation { };
};

class GlesProgramRenderer {
public:
    struct Limits {
        std::uint32_t vertex_attributes { };
        std::uint32_t vertex_uniform_vectors { };
        std::uint32_t fragment_uniform_vectors { };
        std::uint32_t varying_vectors { };
        std::uint32_t vertex_texture_units { };
        std::uint32_t combined_texture_units { };
        std::uint32_t fragment_texture_units { };
        bool shader_compiler { };
        bool framebuffer_fetch {}, occlusion_query {};
        float max_anisotropy { 1.0F };
    };
    struct CompileResult {
        bool compiled { };
        std::string log;
    };
    static constexpr std::size_t maximum_compile_log_bytes = 256U * 1024U;
    struct LinkResult {
        bool linked { };
        bool deferred_cpu_compatible { };
        std::map<std::string, std::uint32_t, std::less<>> attributes;
        std::string log;
        std::vector<GlesProgramState::ActiveVariable> active_attributes;
        std::vector<GlesProgramState::ActiveVariable> active_uniforms;
        std::vector<GlesProgramState::UniformBlock> uniform_blocks;
        GlesProgramState::FragmentLocations fragment_locations;
    };
    virtual ~GlesProgramRenderer() = default;
    [[nodiscard]] virtual GlesProgramTarget::Api program_target_api() const
    {
        return GlesProgramTarget::Api::None;
    }
    [[nodiscard]] virtual GlesProgramTarget::Identity
    program_target_identity() const
    {
        return { program_target_api(), { } };
    }
    [[nodiscard]] virtual bool draw_shared_target(const DisplayFrame&,
        GlesRenderTargetKey, const GlesProgramDraw&, std::uint32_t,
        const GlesRasterState&, std::shared_ptr<GlesProgramTarget>)
    {
        return false;
    }
    [[nodiscard]] virtual std::optional<Limits> limits() = 0;
    // A source rejected by the driver still returns its compilation result.
    // An unavailable compiler or failed host operation returns no result.
    [[nodiscard]] virtual std::optional<CompileResult> compile(
        std::uint32_t, std::string_view)
    {
        return std::nullopt;
    }
    [[nodiscard]] virtual LinkResult link(std::uint32_t program,
        std::string_view vertex, std::string_view fragment,
        const std::map<std::string, std::uint32_t, std::less<>>& bindings) = 0;
    [[nodiscard]] virtual bool erase(std::uint32_t program) = 0;
    [[nodiscard]] virtual bool contains(std::uint32_t program) const = 0;
    [[nodiscard]] virtual std::optional<std::array<std::int32_t, 3>> precision(
        std::uint32_t shader_type, std::uint32_t precision_type) = 0;
    // An empty input frame continues the target's queued GPU contents.
    [[nodiscard]] virtual bool draw(const DisplayFrame& frame,
        GlesRenderTargetKey target, const GlesProgramDraw& program,
        std::uint32_t mode, const GlesRasterState& state) = 0;
    virtual bool clear(GlesRenderTargetKey, std::array<float, 4>,
        std::array<bool, 4>, bool, std::array<std::int32_t, 4>) { return false; }
    virtual void discard_target(GlesRenderTargetKey) { }
    // Publish queued GPU contents at a guest-visible synchronization boundary.
    // Shared targets return their HostSurface; other targets return CPU pixels.
    [[nodiscard]] virtual bool readback(
        DisplayFrame& frame, GlesRenderTargetKey target) = 0;
#if defined(__ANDROID__)
    virtual GlesProgramImageState* image_state(GlesProgramTarget&) const noexcept { return nullptr; }
    // Within one FIFO publication batch, the first EGL native fence covers
    // all preceding writes. Covered siblings can share its Vulkan wait.
    // The descriptor remains owned by the first publication.
    [[nodiscard]] virtual bool readback_after_fence(
        DisplayFrame& frame, GlesRenderTargetKey target, int)
    {
        return readback(frame, target);
    }
#endif
    [[nodiscard]] virtual std::string_view name() const = 0;
    // The render FIFO owns all subsequent calls and destruction on this
    // thread. Backends may retain thread-bound state between those calls.
    virtual void use_dedicated_thread() { }
    [[nodiscard]] virtual bool supports_resident_parameters() const noexcept { return false; }
    [[nodiscard]] virtual bool supports_uniform_snapshots() const noexcept { return false; }
    [[nodiscard]] virtual bool supports_feedback_samples(bool) const noexcept { return false; }
    [[nodiscard]] virtual bool flush_commands() { return true; }
    // Complete prior native work without materializing any attachment.
    // Synchronous renderers have no outstanding device work.
    [[nodiscard]] virtual bool finish_commands() { return true; }
    // CPU input remains valid outside the scissor. When region is set, frame
    // contains just that rectangle, in the target's CPU orientation.
    [[nodiscard]] virtual bool readback_scissored(DisplayFrame& frame,
        GlesRenderTargetKey key, const std::array<std::int32_t, 4>&,
        std::optional<HostRectangle>& region)
    {
        region.reset();
        return readback(frame, key);
    }
    // The full CPU frame remains available if the renderer's confirmed
    // previous target contents have been replaced or evicted.
    [[nodiscard]] virtual bool draw_cpu_frame(const DisplayFrame& frame,
        GlesRenderTargetKey key, const GlesProgramDraw& program,
        std::uint32_t mode, const GlesRasterState& state, std::uint64_t,
        std::uint64_t)
    {
        return draw(frame, key, program, mode, state);
    }
};

// Rejection happens before driver or target mutation. Failure can mean the
// driver modified the attachment before reporting an error.
enum class GlesDeferredDrawStatus { Failed, Rejected, Drawn, CpuDrawn };

// Only a successful, unpublished FIFO discard can return this storage.
// It may be overwritten by the same EGL context, never by another queue.
struct GlesProgramScratch {
    virtual ~GlesProgramScratch() = default;
    // Only the creating renderer can unwrap its private allocation.
    virtual std::shared_ptr<void> reusable_storage(const GlesRenderer&) noexcept { return {}; }
};

class GlesProgramDestinationCapture {
public:
    virtual ~GlesProgramDestinationCapture() = default;
    // An optional CPU baseline is in host row order. No canonical write
    // occurs until publication. Scratch is both a candidate and a receipt.
    virtual std::shared_ptr<GlesProgramTarget> capture_destination(
        const std::shared_ptr<HostSurface>& surface, bool inverted,
        GlesRenderer::ProgramTargetLoad load, DisplayFrame& baseline,
        std::shared_ptr<GlesProgramScratch>* scratch) = 0;
};

// Optional fixed-renderer capability on the render FIFO. Each entry is a
// distinct shared destination. With defer_import, success may also mean the
// renderer owns the import and its waits in its serialized command stream.
// Every external observer must submit that stream before exposing the image.
struct ProgramPublication;
class GlesProgramBatchPublisher {
public:
    virtual ~GlesProgramBatchPublisher() = default;
    virtual void publish_targets(GlesProgramRenderer& producer,
        std::span<ProgramPublication*> batch, bool defer_import = false) = 0;
};

// Optional EGL capability. Both calls execute on the render FIFO. Readback
// returns a CPU-oriented bounding rectangle containing every deferred draw.
class GlesDeferredCpuRenderer {
public:
    virtual ~GlesDeferredCpuRenderer() = default;
    // Metadata only. No GL calls or CPU observation, on or off the FIFO.
    virtual std::shared_ptr<GlesDeferredTexture> lease_texture(
        const GlesDeferredCpuRenderer&, GlesRenderTargetKey, std::uint64_t,
        std::uint32_t, std::uint32_t, bool, const GlesProgramDraw&) { return {}; }
    [[nodiscard]] virtual GlesDeferredDrawStatus draw_deferred_cpu(
        const DisplayFrame& frame, GlesRenderTargetKey target,
        const GlesProgramDraw& draw, std::uint32_t mode,
        const GlesRasterState& raster, std::uint64_t previous_sequence,
        std::uint64_t sequence) = 0;
    [[nodiscard]] virtual bool readback_deferred_cpu(DisplayFrame& frame,
        GlesRenderTargetKey target, std::uint64_t sequence, HostRectangle& area) = 0;
    // The caller has failed-closed its CPU backing and will not publish any
    // more pixels from this native incarnation. Only the exact failed or
    // still-pending sequence can be discarded.
    [[nodiscard]] virtual bool discard_deferred_cpu(
        GlesRenderTargetKey target, std::uint64_t sequence) = 0;
};

// Optional worker-side support for private targets with a reusable native image.
class GlesPrivateTargetReuse {
public:
    virtual ~GlesPrivateTargetReuse() = default;
    // A returned image owns its exact GL attachment until its draw consumes it.
    // Destinations require matching row order. Resident samplers can flip it.
    [[nodiscard]] virtual std::shared_ptr<GlesProgramTarget> reusable_private_target(
        const GlesRenderer&, const HostSurface&, std::optional<bool> inverted_vertical) = 0;
    // Fused FIFO draws only. A discarded allocation may be reused when
    // the entire initial image can be reconstructed without a transfer.
    [[nodiscard]] virtual std::shared_ptr<GlesProgramTarget> recycle_private_target(
        const GlesRenderer&, const std::shared_ptr<HostSurface>&, bool, bool) { return {}; }
};

// A retained host-owned result is also a queue credit: completed readbacks
// remain accounted until the core consumes or cancels their observer.
struct GlesWorkResult {
    struct Credits;

private:
    std::shared_ptr<Credits> credits_;
    std::size_t credit_bytes_ { };
    std::shared_ptr<GlesWorkCompletion> completion_ {
        std::make_shared<GlesWorkCompletion>()
    };

public:
    GlesWorkResult() = default;
    GlesWorkResult(const GlesWorkResult&) = delete;
    GlesWorkResult& operator=(const GlesWorkResult&) = delete;
    DisplayFrame frame;
    // Deferred drains can return their emergency credit before closure teardown.
    std::function<void()> release_credit;
    ~GlesWorkResult();
    [[nodiscard]] std::uint64_t sequence() const
    {
        return completion_->sequence();
    }
    [[nodiscard]] const HostCompletionTicket& ticket() const { return completion_->ticket(); }
    [[nodiscard]] bool ready() const { return completion_->ready(); }
    [[nodiscard]] bool succeeded() const { return completion_->succeeded(); }
    [[nodiscard]] std::shared_ptr<const GlesWorkCompletion> completion() const
    {
        return completion_;
    }
    // Producer-only. Admission assigns identity before releasing the queue
    // lock; execution publishes once after writing all owned output.
    // Retain the credit only after FIFO admission, even if the result
    // outlives the executor.
    void arm_credit(const std::shared_ptr<Credits>& credits, std::size_t bytes) noexcept
    {
        credits_ = credits;
        credit_bytes_ = bytes;
    }
    void assign_sequence(std::uint64_t sequence, std::weak_ptr<HostCompletionSource> source = { }) noexcept
    {
        completion_->ticket_ = { sequence, std::move(source) };
    }
    void publish(bool succeeded, std::uint64_t surface_generation = 0) noexcept
    {
        completion_->surface_generation_ = surface_generation;
        completion_->status_.store(succeeded
                                      ? GlesWorkCompletion::Status::Completed
                                      : GlesWorkCompletion::Status::Failed,
            std::memory_order_release);
    }
};

// The worker writes value before publishing completion. Only the serial core
// consumes it afterwards; no guest pointers or callbacks belong in Value.
template <typename Value> struct GlesValueResult {
    std::shared_ptr<GlesWorkResult> completion;
    Value value;
};

// Same FIFO as programmable draws. Returns null on temporary capacity pressure;
// no driver call or wait takes place during admission. Functions own host data.
[[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_gles_host_work(
    std::size_t result_bytes, std::function<bool(DisplayFrame&)> execute,
    std::size_t command_bytes = 0);
// The serial owner may prepare this job only while it has exclusive
// ownership of the FIFO head. A decline leaves the command intact.
[[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_gles_host_work(
    std::size_t result_bytes, std::function<bool(DisplayFrame&)> execute,
    std::size_t command_bytes, std::function<bool()> prepare_assist);
// Register the exact writer before publishing its command to the same FIFO.
// The callback owns native lifetimes and publishes actual pixel generations.
[[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_gles_surface_write(
    std::shared_ptr<HostSurface> surface,
    std::function<bool(DisplayFrame&)> execute,
    std::shared_ptr<const GlesWorkCompletion> predecessor = { },
    std::function<bool()> can_assist = { });

// A serial execution owner may help an idle render worker with its own
// queued copy or finish. Leaving the turn returns pending work to the FIFO.
class GlesCopyAssist {
public:
    explicit GlesCopyAssist(bool enable);
    ~GlesCopyAssist();
    GlesCopyAssist(const GlesCopyAssist&) = delete;
    GlesCopyAssist& operator=(const GlesCopyAssist&) = delete;
    static bool available();
    static bool pending();
    // The compositor ends its FIFO job by submitting the entire Vulkan
    // stream. A serial owner can reuse that submission for an empty flush.
    static void compositor_submitted(const GlesRenderer& renderer);
    [[nodiscard]] static bool compositor_covers_flush(
        const GlesRenderer& renderer);
    static void run(std::uint64_t sequence);
private:
    bool enabled_;
};
// Zero outside host work. This is an execution identity, not GPU completion.
[[nodiscard]] bool gles_on_program_executor() noexcept;
[[nodiscard]] std::uint64_t gles_executing_work_sequence();
[[nodiscard]] bool gles_host_work_capacity(
    std::size_t result_bytes, std::size_t command_bytes = 0);
[[nodiscard]] bool gles_draw_preparation_capacity(std::size_t payload_bytes);
// The same bounded immutable-snapshot credits used by prepared draws.
[[nodiscard]] bool gles_host_preparation_capacity(std::size_t payload_bytes);
[[nodiscard]] std::shared_ptr<void> reserve_gles_host_preparation(
    std::size_t payload_bytes);
[[nodiscard]] std::uint64_t gles_completion_generation();
// A session-side pipeline credit or a reserved swap became available.
void notify_gles_capacity_available();
void set_gles_completion_wake(std::function<void()> wake);
// Physical input can interrupt a serial JIT ticket without publishing a
// spurious graphics completion. The predicate must only read atomics.
void interrupt_gles_host_wait();
void wait_gles_host_activity(std::uint64_t observed,
    std::chrono::nanoseconds timeout, bool (*interrupted)() = nullptr);
// Opt in before the session's first worker submission. Shutdown resets it.
void enable_gles_worker_spin(bool prewarm = false);
inline void enable_jit_gles_worker() { enable_gles_worker_spin(); }
void shutdown_gles_program_worker();

// Core-facing command publisher. The executor above remains a host-only API;
// factory creation, all executor calls and destruction run on one shared render
// thread. No guest state or callbacks may cross this boundary.
class GlesProgramWorker {
public:
    using Limits = GlesProgramRenderer::Limits;
    using CompileResult = GlesProgramRenderer::CompileResult;
    using LinkResult = GlesProgramRenderer::LinkResult;
    struct Initialization {
        std::string name, error;
        GlesProgramTarget::Identity target;
    };
    struct LinkedProgram {
        LinkResult result;
        bool present { };
    };
    struct ErasedProgram {
        bool erased { }, present { };
    };
    static constexpr std::size_t initialization_bytes = 64U * 1024U;
    static constexpr std::size_t link_result_bytes = 64U * 1024U * 1024U;
    static std::unique_ptr<GlesProgramWorker> begin_create(
        std::shared_ptr<GlesValueResult<Initialization>>& result);
    void complete_initialization(Initialization result);
    [[nodiscard]] bool initialized() const;
    [[nodiscard]] bool shares_target_with(const GlesRenderer& renderer) const;
    // The returned observer is an exact prefix of the common FIFO. Neither
    // a sync name nor a pending client wait needs to retain result credits.
    [[nodiscard]] static std::shared_ptr<GlesWorkResult> enqueue_completion(
        const GlesProgramWorker* worker, std::shared_ptr<GlesRenderer> fixed,
        std::vector<std::shared_ptr<const GlesWorkCompletion>> dependencies, bool prior_failure);
    [[nodiscard]] std::shared_ptr<GlesValueResult<std::optional<Limits>>>
    enqueue_limits(std::uint32_t priority = 1U);
    [[nodiscard]] std::shared_ptr<GlesValueResult<CompileResult>> enqueue_compile(
        std::uint32_t shader_type, std::string_view source,
        std::uint32_t priority = 1U);
    [[nodiscard]] std::shared_ptr<GlesValueResult<LinkedProgram>> enqueue_link(
        std::uint32_t program, std::string_view vertex,
        std::string_view fragment,
        const std::map<std::string, std::uint32_t, std::less<>>& bindings,
        std::uint32_t priority = 1U);
    [[nodiscard]] std::shared_ptr<GlesValueResult<ErasedProgram>> enqueue_erase(
        std::uint32_t program, std::uint32_t priority = 1U);
    [[nodiscard]] std::shared_ptr<
        GlesValueResult<std::optional<std::array<std::int32_t, 3>>>>
    enqueue_precision(std::uint32_t shader_type, std::uint32_t precision_type,
        std::uint32_t priority = 1U);
    void record_program(std::uint32_t program, bool present);
    void invalidate_uniforms(std::uint32_t program);
    ~GlesProgramWorker();
    [[nodiscard]] bool contains(std::uint32_t program) const;
    class PreparedDraw;
    // Serial producer only, before filling an empty packet.
    void reuse_mesh(GlesProgramDraw& draw);
    // Only a single FIFO transaction can omit the target snapshot credit.
    enum class TargetCapture { Retained, PrivateFifo };
    // Freeze once before a capacity wait. No driver or guest reference is
    // retained; the backend control block and issuer epoch identify admission.
    [[nodiscard]] std::shared_ptr<PreparedDraw> prepare_draw(
        const DisplayFrame& frame, GlesRenderTargetKey target,
        GlesProgramDraw&& program, std::uint32_t mode,
        const GlesRasterState& state, std::size_t issuer,
        std::size_t& payload_bytes, bool read_target, bool native_target,
        const SurfaceStore& surfaces, TargetCapture capture = TargetCapture::Retained);
    // Retain the caller's packet for retry, sample tracking or CPU fallback.
    [[nodiscard]] std::shared_ptr<PreparedDraw> prepare_draw(
        const DisplayFrame& frame, GlesRenderTargetKey target,
        const GlesProgramDraw& program, std::uint32_t mode,
        const GlesRasterState& state, std::size_t issuer,
        std::size_t& payload_bytes, bool read_target, bool native_target,
        const SurfaceStore& surfaces, TargetCapture capture = TargetCapture::Retained);
    // A CPU-owned input remains available to the caller on a capacity wait.
    // On success the prepared packet takes its pixels without copying them.
    [[nodiscard]] std::shared_ptr<PreparedDraw> prepare_cpu_draw(
        DisplayFrame& frame, GlesRenderTargetKey target,
        const GlesProgramDraw& program, std::uint32_t mode,
        const GlesRasterState& state, std::size_t issuer,
        const SurfaceStore& surfaces, std::uint64_t previous_sequence = 0);
    // An immutable host image follows the same preparation credit as an owned input.
    [[nodiscard]] std::shared_ptr<PreparedDraw> prepare_cpu_draw(
        const std::shared_ptr<const DisplayFrame>& frame, GlesRenderTargetKey target,
        const GlesProgramDraw& program, std::uint32_t mode,
        const GlesRasterState& state, std::size_t issuer,
        const SurfaceStore& surfaces, std::uint64_t previous_sequence = 0,
        std::size_t* payload_size = nullptr);
    // Pixel storage stays alive while the caller retains the prepared draw.
    [[nodiscard]] static std::span<const std::uint32_t> cpu_draw_baseline(
        const PreparedDraw& draw);
    [[nodiscard]] static std::optional<HostRectangle> cpu_draw_readback_region(
        const PreparedDraw& draw);
    // Post-completion only. No later renderer access uses this CPU baseline.
    [[nodiscard]] static std::vector<std::uint32_t> take_cpu_draw_baseline(
        PreparedDraw& draw);
    [[nodiscard]] static std::shared_ptr<const DisplayFrame> take_retained_cpu_draw_baseline(
        PreparedDraw& draw);
    // Completes frozen texture/target pixels on the host worker. Repeated
    // admission returns the same ticket; no guest references cross this API.
    [[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_input_readback(
        const std::shared_ptr<PreparedDraw>& draw,
        std::shared_ptr<GlesRenderer> renderer,
        std::shared_ptr<HostSurface> surface);
    [[nodiscard]] bool defer_shared_inputs(const std::shared_ptr<PreparedDraw>& draw,
        const std::shared_ptr<GlesRenderer>& renderer, const std::shared_ptr<HostSurface>& surface);
    [[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_input_readback(
        const std::shared_ptr<PreparedDraw>& draw,
        std::shared_ptr<GlesRenderer> renderer,
        std::shared_ptr<HostSurface> surface, bool reuse_private_target);
    [[nodiscard]] bool inputs_ready(
        const std::shared_ptr<PreparedDraw>& draw) const;
    // Core-only, idempotent result consumption. Revisions come from the live
    // resource namespace; no guest references survive preparation.
    void complete_inputs(const std::shared_ptr<PreparedDraw>& draw,
        GlesResourceStore& revisions);
    [[nodiscard]] bool draw_capacity(
        const std::shared_ptr<PreparedDraw>& draw) const;
    // Null means retry admission; an accepted prepared draw always returns its
    // same ticket on repeated observation, never publishes a second command.
    [[nodiscard]] bool needs_flush() const;
    [[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_flush();
    enum class DrawOutput { Target, CpuFrame };
    [[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_draw(
        const std::shared_ptr<PreparedDraw>& draw,
        DrawOutput output = DrawOutput::Target);
    // Rejected draws may be retried after draining. Failed draws may already
    // have changed native pixels and must never be replayed through fallback.
    struct ReplacedAttachment {
        const GlesProgramWorker& producer;
        GlesRenderTargetKey key;
        std::uint64_t sequence;
    };
    [[nodiscard]] std::shared_ptr<GlesValueResult<GlesDeferredDrawStatus>>
    enqueue_deferred_cpu_draw(const std::shared_ptr<PreparedDraw>& draw, bool require_drawn = false,
        const ReplacedAttachment* replacement = nullptr, bool bootstrap = false);
    [[nodiscard]] bool sampled_by(const GlesProgramDraw& draw) const;
    [[nodiscard]] bool sample_deferred(GlesProgramDraw& draw, std::size_t unit,
        GlesSamplerState sampler, const GlesProgramWorker& producer,
        GlesRenderTargetKey key, std::uint64_t sequence, std::uint32_t width,
        std::uint32_t height, bool inverted) const;
    // Blocking drains serialize access to the emergency credit. Speculative
    // swap readbacks use ordinary bounded result credits and may decline.
    enum class ReadbackCredit { Emergency, Ordinary };
    // Results own pixels in completion->frame and their CPU rectangle in value.
    [[nodiscard]] std::shared_ptr<GlesValueResult<HostRectangle>>
    enqueue_deferred_cpu_readback(GlesRenderTargetKey target, std::uint64_t sequence,
        std::uint32_t width, std::uint32_t height,
        ReadbackCredit credit = ReadbackCredit::Emergency);
    // Releases a failed or abandoned native attachment on the ordered FIFO.
    // Uses an independent zero-byte emergency FIFO credit.
    [[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_discard_deferred_cpu(
        GlesRenderTargetKey target, std::uint64_t sequence);
    [[nodiscard]] bool supports_feedback_samples(bool multiple) const noexcept;
    [[nodiscard]] bool supports_deferred_cpu_draws() const noexcept;
    [[nodiscard]] static bool can_capture_private_target(const PreparedDraw& draw);
    // Capture and publish in one FIFO command. A successful empty frame means
    // capture was unavailable. With allow_cpu_fallback the worker has already
    // drawn and published the CPU pixels, otherwise the caller must retry.
    [[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_private_draw(
        const std::shared_ptr<PreparedDraw>& draw,
        std::shared_ptr<GlesRenderer> renderer, std::shared_ptr<HostSurface> surface,
        std::shared_ptr<void> target_lifetime, bool allow_cpu_fallback = false);
    [[nodiscard]] static std::span<const GlesProgramDraw::ColorOutput>
    color_outputs(const std::shared_ptr<PreparedDraw>& draw);
    // Consume ready execution errors only. Guest-facing dependencies use the
    // retained readiness level and the kernel continuation, never future wait.
    [[nodiscard]] bool owns_target_read(GlesRenderTargetKey key,
        const GlesWorkCompletion& reader) const;
    [[nodiscard]] bool has_pending_work() const noexcept;
    [[nodiscard]] bool errors_ready() const noexcept;
    [[nodiscard]] std::vector<std::size_t> collect_errors();
    // Guest thread-slot reuse must not inherit a retired issuer's errors.
    // Accepted commands still execute; only their now-absent observer retires.
    void retire_issuer(std::size_t issuer);
    [[nodiscard]] std::uint64_t issuer_boundary(std::size_t issuer) const;
    [[nodiscard]] bool issuer_ready(
        std::size_t issuer, std::uint64_t through = ~std::uint64_t { 0 }) const;
    [[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_clear(
        GlesRenderTargetKey key, std::array<float, 4> color,
        std::array<bool, 4> mask, bool scissor_enabled,
        std::array<std::int32_t, 4> box, std::size_t issuer);
    [[nodiscard]] bool enqueue_discard(GlesRenderTargetKey key);
    [[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_readback(
        GlesRenderTargetKey target, std::size_t result_bytes,
        std::shared_ptr<GlesRenderer> invalidate_renderer = { },
        std::shared_ptr<HostSurface> surface = { },
        std::shared_ptr<void> target_lifetime = { });
    [[nodiscard]] std::string_view name() const;

private:
    struct PrivateTarget;
    [[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_draw_impl(
        const std::shared_ptr<PreparedDraw>& draw, DrawOutput output,
        PrivateTarget target);
    [[nodiscard]] std::shared_ptr<PreparedDraw> prepare_draw_impl(
        const DisplayFrame& frame, GlesRenderTargetKey target,
        const GlesProgramDraw& program, std::uint32_t mode,
        const GlesRasterState& state, std::size_t issuer,
        std::size_t& payload_bytes, bool read_target, bool native_target,
        TargetCapture capture, const SurfaceStore& surfaces, std::vector<std::uint32_t>* owned_pixels,
        std::uint64_t previous_sequence = 0,
        std::shared_ptr<const DisplayFrame> retained_frame = {});
    struct State;
    explicit GlesProgramWorker(std::unique_ptr<State> state);
    std::unique_ptr<State> state_;
};

using GlesProgramRendererFactory = std::unique_ptr<GlesProgramRenderer> (*)(
    std::string*);
void configure_gles_program_renderer_factory(
    GlesProgramRendererFactory factory);
[[nodiscard]] std::unique_ptr<GlesProgramRenderer> create_gles_program_renderer(
    std::string* error);

} // namespace ilemu
