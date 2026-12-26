// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Adapt guest framebuffer layer configuration, swaps and display
// notifications.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

#include "graphics/host_graphics.hpp"
#include "kernel/graphics_call_lease.hpp"

namespace ilemu {

class DisplayState;
class GlesRenderer;
class GlesRendererOwner;
class PresentationTracker;
class SceneCoordinator;
struct KernelSharedState;
class SurfaceTransportLease;
class UserlandHleCall;
class UserlandHleRegistry;
class SurfaceStore;

class MobileFramebufferHle {
public:
    MobileFramebufferHle(UserlandHleRegistry& registry,
        std::shared_ptr<DisplayState> display,
        std::shared_ptr<SurfaceStore> surfaces = { },
        std::shared_ptr<PresentationTracker> presentations = { });

    void reset();
    [[nodiscard]] bool needs_completion_poll() const noexcept
    {
        return sync_lease_ && sync_lease_->cancelled;
    }
    void service_graphics_completions();
    void cancel_pending_work();
    void retire_thread(std::size_t processor);
    void inherit_state(const MobileFramebufferHle& parent);
    void set_display(std::shared_ptr<DisplayState> display);
    void set_shared_state(std::shared_ptr<KernelSharedState> shared_state);
    void set_presentation_tracker(
        std::shared_ptr<PresentationTracker> presentations);
    void set_scene_coordinator(std::shared_ptr<SceneCoordinator> scenes);
    void set_frame_presented_handler(
        std::function<void(std::uint32_t)> handler);
    // A compositor-owned panel submission can still contain an active
    // client's layers. Keep that semantic client observation separate from
    // the physical process that owns DisplayState's scanout.
    void set_semantic_presentation_handler(
        std::function<void(std::uint32_t)> handler);
    [[nodiscard]] bool has_active_layers() const;
    [[nodiscard]] bool scans_surface(std::uint32_t id) const
    {
        for (const auto& layer : layers_)
            if (layer.second.surface_id == id)
                return true;
        return false;
    }

private:
    enum class SubmissionResult : std::uint8_t {
        Failed,
        Retained,
        Submitted,
        Pending,
    };

    void register_device_functions(UserlandHleRegistry& registry);
    [[nodiscard]] bool is_external_framebuffer(UserlandHleCall& call) const;
    void set_background_color(UserlandHleCall& call);
    void set_layer(UserlandHleCall& call);
    struct SoftwareSubmission;
    struct NativeSubmission;
    void await_native_layers(UserlandHleCall& call,
        std::shared_ptr<NativeSubmission> pending);
    void publish_native_scanout(UserlandHleCall& call);
    void enter_swap_call(UserlandHleCall& call,
        std::function<void(UserlandHleCall&)> handler);
    void submit_layers(UserlandHleCall& call);
    void await_software_layers(UserlandHleCall& call,
        std::shared_ptr<SoftwareSubmission> pending);
    void finish_swap(UserlandHleCall& call,
        const std::shared_ptr<GraphicsCallLease>& lease, SubmissionResult result);
    [[nodiscard]] static bool has_visible_content(
        const std::vector<std::uint32_t>& pixels);
    [[nodiscard]] std::optional<std::uint32_t> record_presentation(
        UserlandHleCall& call);
    [[nodiscard]] bool display_write_allowed(UserlandHleCall& call) const;
    [[nodiscard]] bool application_surface_allowed(
        std::uint32_t producer_process_id,
        std::uint64_t publication_sequence) const;
    [[nodiscard]] SubmissionResult submit_host_layers(UserlandHleCall& call);
    void reset_composition_targets();
    [[nodiscard]] bool ensure_scanout_surface();
    [[nodiscard]] std::shared_ptr<HostSurface> acquire_composition_surface();

    struct Rectangle {
        float x { };
        float y { };
        float width { };
        float height { };

        bool operator==(const Rectangle&) const = default;
    };
    struct LayerState {
        std::uint32_t surface_id { };
        Rectangle source;
        Rectangle destination;
        std::uint32_t flags { };

        bool operator==(const LayerState&) const = default;
    };
    void apply_application_display(LayerState& state,
        std::uint32_t producer_process_id, std::uint32_t source_width,
        std::uint32_t source_height) const;
    struct SubmittedLayer {
        LayerState state;
        HostSurfaceKey surface_key;
        std::uint64_t generation { };
    };
    std::shared_ptr<GraphicsCallLease> sync_lease_;
    std::shared_ptr<DisplayState> display_;
    std::shared_ptr<SurfaceStore> surface_store_;
    std::shared_ptr<PresentationTracker> presentation_tracker_;
    std::shared_ptr<KernelSharedState> shared_state_;
    std::shared_ptr<SceneCoordinator> scene_coordinator_;
    std::function<void(std::uint32_t)> frame_presented_handler_;
    std::function<void(std::uint32_t)> semantic_presentation_handler_;
    std::shared_ptr<GlesRenderer> host_graphics_;
    std::uint64_t composition_owner_ { };
    std::shared_ptr<GlesRendererOwner> composition_lifetime_;
    std::shared_ptr<HostSurface> scanout_surface_;
    // This lease owns the exact published image and keeps a forked reader's
    // snapshot out of the parent's writable ring until its last use.
    std::shared_ptr<HostSurfacePresentationLease> scanout_lease_;
    // Keep the last published target immutable while the host presenter can
    // still consume it. The ring is independent of guest model/firmware; the
    // software path below continues to compose into DisplayState pixels.
    std::vector<std::shared_ptr<HostSurface>> composition_surfaces_;
    std::size_t composition_surface_index_ { };
    std::map<std::uint32_t, LayerState> layers_;
    std::set<std::uint32_t> external_framebuffers_;
    // A hardware layer retains its IOSurface independently of the process
    // that created the backing. The lease is presentation state, not a host
    // renderer concern, and is released when that layer is replaced/removed.
    std::map<std::uint32_t, std::shared_ptr<SurfaceTransportLease>>
        layer_surface_leases_;
    std::map<std::uint32_t, SubmittedLayer> submitted_layers_;
    std::uint32_t next_swap_id_ { 1 };
    std::uint32_t background_argb_ { 0xff000000U };
    std::uint32_t submitted_background_argb_ { 0xff000000U };
    bool scanout_contents_valid_ { };
};

} // namespace ilemu
