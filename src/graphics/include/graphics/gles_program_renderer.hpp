// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "graphics/gles_work_completion.hpp"

#include "graphics/gles_program_state.hpp"
#include "graphics/gles_renderer.hpp"
#include "graphics/gles_resources.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace ilemu {
class SurfaceStore;
class GlesResourceStore;

// Guest memory and object names are decoded before crossing this boundary.
// The host compiler executes GLSL; no host API is exposed to the guest kernel.
struct GlesProgramDraw : GlesFragmentState {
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
    void freeze_attributes()
    {
        std::size_t total = packed_size;
        for (const auto& attribute : attributes)
            total += (attribute.buffer.size() + 3U) & ~std::size_t { 3U };
        if (total > inline_bytes.size())
            spill.reserve(total);
        for (auto& attribute : attributes) {
            if (attribute.buffer.empty())
                continue;
            auto destination = append_attribute(attribute, attribute.buffer.size());
            std::ranges::copy(attribute.buffer, destination.begin());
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
    // One bank each for 2D, cube, 3D and 2D array bindings.
    std::array<std::uint32_t, 4 * gles_abi::programmable_texture_unit_count>
        textures { };
    // Ordered, immutable copies for the 2D bank only. A texture name may
    // occur on several units, all of which share the same captured image.
    std::array<std::shared_ptr<GlesProgramTarget>,
        gles_abi::programmable_texture_unit_count> sampled_images { };
    std::array<bool, gles_abi::programmable_texture_unit_count> flip_sample_rows {};
    std::vector<Attribute> attributes;
    std::vector<std::uint16_t> indices;
    std::vector<std::uint32_t> indices_u32;
    std::uint32_t instance_count { 1 };
    const GlesProgramState::Program* state { };
    [[nodiscard]] bool overwrites_color(const DisplayFrame& frame,
        std::uint32_t mode, const GlesRasterState& raster) const;
    bool stencil_attachment { };
    bool depth_test { };
    bool depth_write { true };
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
    };
    struct LinkResult {
        bool linked { };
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
    [[nodiscard]] virtual std::string_view name() const = 0;
    // The render FIFO owns all subsequent calls and destruction on this
    // thread. Backends may retain thread-bound state between those calls.
    virtual void use_dedicated_thread() { }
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
    void publish(bool succeeded) noexcept
    {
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
[[nodiscard]] std::uint64_t gles_executing_work_sequence();
[[nodiscard]] bool gles_host_work_capacity(
    std::size_t result_bytes, std::size_t command_bytes = 0);
[[nodiscard]] bool gles_draw_preparation_capacity(std::size_t payload_bytes);
// The same bounded immutable-snapshot credits used by prepared draws.
[[nodiscard]] bool gles_host_preparation_capacity(std::size_t payload_bytes);
[[nodiscard]] std::shared_ptr<void> reserve_gles_host_preparation(
    std::size_t payload_bytes);
[[nodiscard]] std::uint64_t gles_completion_generation();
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
    [[nodiscard]] std::shared_ptr<GlesValueResult<std::optional<Limits>>>
    enqueue_limits(std::uint32_t priority = 1U);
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
    ~GlesProgramWorker();
    [[nodiscard]] bool contains(std::uint32_t program) const;
    class PreparedDraw;
    // Freeze once before a capacity wait. No driver or guest reference is
    // retained; the backend control block and issuer epoch identify admission.
    [[nodiscard]] std::shared_ptr<PreparedDraw> prepare_draw(
        const DisplayFrame& frame, GlesRenderTargetKey target,
        GlesProgramDraw&& program, std::uint32_t mode,
        const GlesRasterState& state, std::size_t issuer,
        std::size_t& payload_bytes, bool read_target, bool native_target,
        const SurfaceStore& surfaces);
    // Completes frozen texture/target pixels on the host worker. Repeated
    // admission returns the same ticket; no guest references cross this API.
    [[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_input_readback(
        const std::shared_ptr<PreparedDraw>& draw,
        std::shared_ptr<GlesRenderer> renderer,
        std::shared_ptr<HostSurface> surface);
    [[nodiscard]] bool defer_shared_inputs(const std::shared_ptr<PreparedDraw>& draw,
        const std::shared_ptr<GlesRenderer>& renderer, const std::shared_ptr<HostSurface>& surface);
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
    [[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue_draw(
        const std::shared_ptr<PreparedDraw>& draw);
    [[nodiscard]] static std::span<const GlesProgramDraw::ColorOutput>
    color_outputs(const std::shared_ptr<PreparedDraw>& draw);
    // Consume ready execution errors only. Guest-facing dependencies use the
    // retained readiness level and the kernel continuation, never future wait.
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
