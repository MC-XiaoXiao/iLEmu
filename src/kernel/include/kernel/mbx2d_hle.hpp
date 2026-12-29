// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Adapt guest MBX2D drawing, clipping and blend operations to
// emulator surfaces.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

#include "foundation/address_space.hpp"
#include "foundation/userland_hle.hpp"
#include "kernel/graphics_call_lease.hpp"
#include "graphics/host_graphics.hpp"
#include "graphics/mbx2d_abi.hpp"
#include "graphics/surface_store.hpp"

namespace ilemu {

class UserlandHleCall;
class UserlandHleRegistry;
class DisplayState;
class GlesRenderer;
class GlesRendererOwner;
struct KernelSharedState;
class PresentationTracker;

// User-mode compatibility implementation for the MBX2D API consumed by
// LayerKit. Handles are opaque because every operation stays at this HLE
// boundary; no PowerVR command buffer or GPU register is interpreted.
class Mbx2dHle {
public:
    Mbx2dHle(UserlandHleRegistry& registry,
        std::shared_ptr<DisplayState> display,
        std::shared_ptr<SurfaceStore> surfaces = { },
        std::shared_ptr<PresentationTracker> presentations = { });
    ~Mbx2dHle();

    void reset();
    void inherit_state(const Mbx2dHle& parent, AddressSpace& memory);
    // For a kernel fork, CoreSurface inherits the shared store once after
    // MBX has released its old references and copied its client handles.
    void inherit_client_state(const Mbx2dHle& parent, AddressSpace& memory);
    [[nodiscard]] bool needs_completion_poll() const noexcept
    {
        return sync_lease_ && sync_lease_->cancelled;
    }
    void service_graphics_completions();
    void cancel_pending_work();
    void retire_thread(std::size_t processor);
    void set_display(std::shared_ptr<DisplayState> display);
    void set_presentation_tracker(
        std::shared_ptr<PresentationTracker> presentations);
    void set_shared_state(std::shared_ptr<KernelSharedState> shared_state);

private:
    void reset_renderer();
    void enter_graphics_call(UserlandHleCall& call,
        UserlandHleRegistry::Handler handler, bool captured = false);
    enum class SubmissionKind { Flush, Swap, Finish, Terminate };
    struct SubmissionPlan {
        // Credit dies after retained payload storage.
        std::shared_ptr<void> credit;
        std::vector<HostSurfaceKey> retired;
        std::shared_ptr<HostSurface> destination;
        SubmissionKind kind { };
        std::uint64_t owner { }, publication { };
        std::size_t bytes { };
        std::uint32_t surface_id { }, width { }, height { };
        bool has_destination { }, framebuffer { }, prepared { }, accepted { };
        bool retired_completed { };
        bool finish_observed { };
        bool context_api { };
    };
    void submit(UserlandHleCall& call, SubmissionKind kind,
        bool context_api = false);
    void await_submission(UserlandHleCall& call,
        std::shared_ptr<GraphicsCallLease> lease,
        std::shared_ptr<SubmissionPlan> plan);
    [[nodiscard]] bool submission_destination_live(
        UserlandHleCall& call, const SubmissionPlan& plan);
    std::shared_ptr<GraphicsCallLease> sync_lease_;
    struct Surface {
        std::uint32_t handle { };
        std::uint32_t core_surface_id { };
        bool framebuffer { };
        bool retains_core_surface { };
        std::optional<SurfaceStore::Backing> client_backing;
        // Raw client memory is CPU-owned. A source-only host snapshot is
        // refreshed at the firmware's FlushSurfaces publication boundary and
        // never exposed as an MBX destination.
        std::shared_ptr<HostSurface> client_host_source;
        bool client_host_source_dirty { true };
    };
    struct Binding {
        std::uint32_t surface { };
        std::uint32_t pitch { };
        std::uint32_t format { };
        std::uint32_t flags { };
    };
    struct Scissor {
        std::int32_t left { };
        std::int32_t top { };
        std::int32_t right { };
        std::int32_t bottom { };
        bool enabled { };
    };
    struct BlendState {
        std::uint32_t source_factor { };
        std::uint32_t destination_factor { };
        std::uint32_t operation { };
        std::uint8_t global_alpha { 0xffU };
        bool complex { };
        [[nodiscard]] bool valid() const;
    };
    struct RenderState {
        std::optional<Binding> source;
        std::optional<Binding> destination;
        Scissor scissor;
        BlendState simple_blend;
        BlendState complex_blend { .complex = true };
        bool use_complex_blend { };
        std::uint32_t scale_x_bits { mbx2d_abi::float_one_bits };
        std::uint32_t scale_y_bits { mbx2d_abi::float_one_bits };
        std::uint32_t rotation { };
        std::uint8_t enabled_features { };

        static constexpr std::uint8_t feature_bit(std::uint32_t feature)
        {
            return feature == mbx2d_abi::feature_blend ? 1U : 2U;
        }
        bool enabled(std::uint32_t feature) const
        {
            return (enabled_features & feature_bit(feature)) != 0;
        }
        void set_feature(std::uint32_t feature, bool enable)
        {
            const auto bit = feature_bit(feature);
            enabled_features = static_cast<std::uint8_t>(
                enable ? enabled_features | bit : enabled_features & ~bit);
        }

        [[nodiscard]] BlendState active_blend() const;
    };
    struct GuestFrontend {
        enum class Field {
            SimpleBlend, ComplexBlend, BlendFeature, Source, Destination, Scale, Rotation,
            Scissor, EnableRotation, DisableRotation
        };
        std::uint32_t data {};
        std::size_t owner_processor {};
        bool attempted {}, extended {};
        AddressSpace::MappingObservation mapping;
        struct DrawMapping {
            std::uint32_t base {}, size {};
            AddressSpace::MappingObservation observation;
            AddressSpace::MappingObservation observe(
                AddressSpace&, const SurfaceStore::Backing&);
        };
        // Bound the number of observers the VM must visit on each unmap.
        DrawMapping target;
        std::array<DrawMapping, 32> inputs;
        void install(UserlandHleCall&);
        bool clear(UserlandHleCall&);
        bool snapshot(AddressSpace&, Mbx2dHle&, bool destination_only = false);
        bool preserve_simple_blend(AddressSpace&, BlendState&);
        bool host_override(UserlandHleCall&, Field);
        void cache_source(AddressSpace&, std::uint32_t handle, bool available);
    };
    struct ResolvedSurface {
        std::uint32_t core_surface_id { };
        std::optional<SurfaceStore::Backing> backing;
        std::shared_ptr<HostSurface> host_surface;
        bool framebuffer { };
        std::uint32_t width { };
        std::uint32_t height { };
        std::uint32_t surface_handle { };
        // Core-owned software input; never sent to the renderer or guest.
        std::shared_ptr<const DisplayFrame> cpu_frame { };
    };
    struct BlitRegion {
        std::int64_t source_x { };
        std::int64_t source_y { };
        std::int64_t destination_x { };
        std::int64_t destination_y { };
        std::int64_t width { };
        std::int64_t height { };
    };
    [[nodiscard]] std::uint32_t allocate_surface(
        std::uint32_t core_surface_id = 0, bool framebuffer = false);
    void release_core_surface_reference(Surface& surface);
    void release_core_surface_references();
    [[nodiscard]] std::uint32_t allocate_client_surface(
        std::uint32_t base, std::uint32_t allocation_size, std::uint32_t width);
    [[nodiscard]] std::optional<ResolvedSurface> resolve_source(
        UserlandHleCall& call, const std::optional<Binding>& binding,
        bool exact_copy = false);
    void retire_client_host_source(Surface& surface);
    void release_client_renderer_resources();
    [[nodiscard]] std::uint32_t allocate_context();
    [[nodiscard]] RenderState* select_state(
        UserlandHleCall& call, bool context_api);
    void bind_surface(UserlandHleCall& call, bool source, bool context_api);
    void set_scissor(UserlandHleCall& call, bool context_api);
    void set_blend_equation(
        UserlandHleCall& call, bool context_api, bool complex);
    void set_scale_factor(UserlandHleCall& call, bool context_api);
    void set_rotation(UserlandHleCall& call, bool context_api);
    void set_feature(UserlandHleCall& call, bool context_api, bool enabled);
    void blit_color(UserlandHleCall& call, bool context_api,
        bool native_attempted = false);
    struct NativeDraw;
    [[nodiscard]] std::shared_ptr<NativeDraw> prepare_native_draw(
        UserlandHleCall& call, bool context_api, ResolvedSurface destination,
        std::optional<ResolvedSurface> source = { });
    [[nodiscard]] bool native_draw_live(
        UserlandHleCall& call, const NativeDraw& pending);
    void fill_native(UserlandHleCall& call, bool context_api,
        ResolvedSurface destination, HostRectangle rectangle,
        std::uint32_t color, HostCompositeMode mode, std::uint8_t alpha,
        UserlandHleCall::Continuation fallback = { });
    void fill_quad_native(UserlandHleCall& call, ResolvedSurface destination,
        std::array<HostPoint, 4> positions, HostRectangle rectangle,
        std::uint32_t color, HostCompositeMode mode, std::uint8_t alpha,
        UserlandHleCall::Continuation fallback);
    void copy_native(UserlandHleCall& call, bool context_api,
        const ResolvedSurface& source, const ResolvedSurface& destination,
        HostRectangle source_rectangle, HostRectangle destination_rectangle,
        HostCompositeMode mode, std::uint8_t alpha, HostRotation rotation,
        UserlandHleCall::Continuation fallback = { }, bool quad_rectangle = false);
    void copy_quad_native(UserlandHleCall& call, bool context_api,
        const ResolvedSurface& source, const ResolvedSurface& destination,
        std::array<HostTexturedVertex, 4> vertices,
        HostRectangle source_rectangle, HostRectangle scissor,
        HostCompositeMode mode, std::uint8_t alpha,
        UserlandHleCall::Continuation fallback);
    void await_native_draw(
        UserlandHleCall& call, std::shared_ptr<NativeDraw> pending);
    void blit_copy(UserlandHleCall& call, bool context_api);
    struct CpuDraw;
    struct QuadCoverage {
        std::array<HostPoint, 4> positions;
        std::optional<std::array<float, 4>> perspective;
    };
    using CpuContinuation = std::function<void(UserlandHleCall&,
        const std::optional<ResolvedSurface>&, const ResolvedSurface&,
        std::shared_ptr<CpuDraw>)>;
    void execute_blit_copy(UserlandHleCall& call, bool context_api,
        const ResolvedSurface& source, const ResolvedSurface& destination,
        std::shared_ptr<CpuDraw> cpu = { }, bool native_attempted = false);
    void prepare_cpu_draw(UserlandHleCall& call, bool context_api,
        std::optional<ResolvedSurface> source, ResolvedSurface destination,
        std::size_t bytes, CpuContinuation continuation);
    void await_cpu_draw(UserlandHleCall& call, std::shared_ptr<CpuDraw> cpu);
    void write_cpu_draw(UserlandHleCall& call, std::shared_ptr<CpuDraw> cpu,
        HostRectangle rectangle, std::vector<std::uint32_t> pixels,
        std::optional<QuadCoverage> coverage = { });
    void await_cpu_write(UserlandHleCall& call, std::shared_ptr<CpuDraw> cpu,
        std::optional<std::uint64_t> gpu = std::nullopt);
    void await_framebuffer(UserlandHleCall& call,
        std::shared_ptr<CpuDraw> cpu, bool write);
    [[nodiscard]] bool cpu_draw_live(UserlandHleCall& call,
        const CpuDraw& cpu, bool source) const;
    [[nodiscard]] static bool surface_binding_live(
        const ResolvedSurface& expected,
        const std::optional<ResolvedSurface>& current,
        const AddressSpace::MappingObservation& mapping);
    [[nodiscard]] static std::shared_ptr<GraphicsCallLease> cpu_draw_lease(
        const std::shared_ptr<CpuDraw>& cpu);
    using SourceContinuation = std::function<void(UserlandHleCall&,
        const ResolvedSurface&, const ResolvedSurface&)>;
    void import_source(UserlandHleCall& call, bool context_api,
        ResolvedSurface source, ResolvedSurface destination,
        SourceContinuation continuation, bool capture_pixels = false,
        std::shared_ptr<GraphicsCallLease> lease = { });
    void quad_color(UserlandHleCall& call);
    void execute_quad_color(UserlandHleCall& call,
        const ResolvedSurface& destination,
        const std::array<HostPoint, 4>& positions,
        std::shared_ptr<CpuDraw> cpu = { }, bool native_attempted = false);
    [[nodiscard]] static bool quad_covers(
        const QuadCoverage& coverage, HostPoint point);
    void quad_copy(UserlandHleCall& call, bool context_api = false,
        bool perspective_api = false);
    enum class QuadStage { Rectangle, Quad, Software };
    void execute_quad_copy(UserlandHleCall& call, bool context_api,
        const ResolvedSurface& source, const ResolvedSurface& destination,
        const std::array<HostPoint, 4>& positions,
        const std::array<HostPoint, 4>& texture,
        const std::array<float, 4>& perspective, bool source_imported = false,
        std::shared_ptr<CpuDraw> cpu = { }, QuadStage stage = QuadStage::Rectangle);
    struct FlushPlan;
    void flush_surfaces(UserlandHleCall& call);
    void await_flush_surfaces(UserlandHleCall& call,
        std::shared_ptr<GraphicsCallLease> lease,
        std::shared_ptr<FlushPlan> plan);
    void terminate(UserlandHleCall& call);
    [[nodiscard]] std::optional<ResolvedSurface> resolve(
        const std::optional<Binding>& binding) const;
    [[nodiscard]] SurfaceStore::CpuImportResult synchronize_host_source(
        UserlandHleCall& call, const ResolvedSurface& surface) const;
    [[nodiscard]] bool source_surface_allowed(
        const ResolvedSurface& surface) const;
    [[nodiscard]] bool clip_region(BlitRegion& region,
        const ResolvedSurface* source, const ResolvedSurface& destination,
        const Scissor& scissor) const;
    [[nodiscard]] std::optional<std::vector<std::uint32_t>> read_region(
        const ResolvedSurface& surface, std::int64_t x, std::int64_t y,
        std::int64_t width, std::int64_t height, UserlandHleCall& call) const;
    [[nodiscard]] std::optional<std::vector<std::uint32_t>> read_guest_region(
        const ResolvedSurface& surface, std::int64_t x, std::int64_t y,
        std::int64_t width, std::int64_t height, UserlandHleCall& call) const;
    [[nodiscard]] static std::optional<std::vector<std::uint32_t>> composite_pixels(
        const BlendState& blend, const std::vector<std::uint32_t>& source,
        std::vector<std::uint32_t> destination);
    enum class CpuWriteState { Completed, PendingGpu, Failed };
    [[nodiscard]] CpuWriteState try_write_region(const ResolvedSurface& surface,
        std::int64_t x, std::int64_t y, std::int64_t width, std::int64_t height,
        const std::vector<std::uint32_t>& pixels, UserlandHleCall& call,
        std::optional<std::uint64_t> gpu = std::nullopt);
    [[nodiscard]] bool write_region(const ResolvedSurface& surface,
        std::int64_t x, std::int64_t y, std::int64_t width, std::int64_t height,
        const std::vector<std::uint32_t>& pixels, UserlandHleCall& call);
    [[nodiscard]] std::optional<std::vector<std::uint32_t>> composite(
        const RenderState& state, const ResolvedSurface& destination,
        std::int64_t x, std::int64_t y, std::int64_t width, std::int64_t height,
        const std::vector<std::uint32_t>& source, UserlandHleCall& call) const;
    [[nodiscard]] std::optional<std::vector<std::uint32_t>> transform_copy(
        const RenderState& state, std::int64_t source_width,
        std::int64_t source_height, const std::vector<std::uint32_t>& source,
        std::int64_t& output_width, std::int64_t& output_height,
        UserlandHleCall& call);
    [[nodiscard]] std::optional<HostCompositeMode> host_composite_mode(
        const RenderState& state) const;
    void submit_destination(UserlandHleCall& call, bool context_api);
    void deferred(UserlandHleCall& call);

    static constexpr std::uint32_t first_context_handle = 0x00020001U;
    static constexpr std::uint32_t first_surface_handle = 0x00030001U;
    std::map<std::uint32_t, RenderState> contexts_;
    std::uint32_t next_context_ { first_context_handle };
    std::map<std::uint32_t, Surface> surfaces_;
    std::uint32_t next_surface_ { first_surface_handle };
    std::uint32_t framebuffer_surface_ { };
    RenderState state_;
    std::optional<GuestFrontend> guest_;
    bool initialized_ { };
    std::size_t deferred_trace_count_ { };
    std::shared_ptr<DisplayState> display_;
    std::shared_ptr<SurfaceStore> surface_store_;
    std::shared_ptr<PresentationTracker> presentation_tracker_;
    std::shared_ptr<KernelSharedState> shared_state_;
    std::uint64_t renderer_owner_ { };
    std::uint64_t next_client_host_source_ { 1 };
    std::vector<HostSurfaceKey> retired_client_host_sources_;
    std::shared_ptr<GlesRenderer> host_graphics_;
    std::shared_ptr<GlesRendererOwner> renderer_lifetime_;
    std::shared_ptr<CommandEncoder> command_encoder_;
};

} // namespace ilemu
