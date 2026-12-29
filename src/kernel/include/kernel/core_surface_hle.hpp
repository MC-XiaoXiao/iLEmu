// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Adapt guest CoreSurface allocation, sharing and pixel-access
// operations.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <unordered_map>
#include <memory>
#include <optional>
#include <vector>

#include "graphics/surface_transport_abi.hpp"
#include "graphics/surface_plane.hpp"

namespace ilemu {

class AddressSpace;
class DisplayState;
class PresentationTracker;
class SceneCoordinator;
struct KernelSharedState;
class SurfaceStore;
class UserlandHleCall;
class UserlandHleRegistry;

// User-space replacement for the private CoreSurface/IOSurface transports.
// Public CFRuntime wrappers remain firmware code; both private symbol-family
// profiles project their backing storage through one shared SurfaceStore.
class CoreSurfaceHle {
public:
    using CreateSurfacePortHandler =
        std::function<std::uint32_t(std::uint32_t, std::uint32_t)>;
    using LookupSurfacePortHandler = std::function<std::optional<std::uint32_t>(
        std::uint32_t, std::uint32_t)>;

    CoreSurfaceHle(UserlandHleRegistry& registry,
        std::shared_ptr<DisplayState> display,
        std::shared_ptr<SurfaceStore> surfaces = { },
        std::shared_ptr<PresentationTracker> presentations = { });

    [[nodiscard]] std::optional<std::uint32_t> client_surface_id(std::uint32_t client) const
    {
        const auto it = buffers_.find(client);
        return it == buffers_.end() ? std::nullopt : std::optional { it->second.id };
    }
    void reset();
    void inherit_state(const CoreSurfaceHle& parent);
    void set_display(std::shared_ptr<DisplayState> display);
    void set_presentation_tracker(
        std::shared_ptr<PresentationTracker> presentations);
    void set_shared_state(std::shared_ptr<KernelSharedState> shared_state);
    void set_scene_coordinator(std::shared_ptr<SceneCoordinator> scenes);
    void set_surface_port_handlers(
        CreateSurfacePortHandler create, LookupSurfacePortHandler lookup);
    // The display user client exposes its front buffer as a reserved
    // CoreSurface ID. Unlike ordinary buffers, firmware draws into it while
    // it remains locked and the display controller scans it out at vsync.
    // Return true only when a newly visible frame was submitted.
    bool refresh_default_scanout(
        AddressSpace& memory, std::uint32_t owner_process_id = 0);

    [[nodiscard]] bool default_scanout_pending() const { return static_cast<bool>(pending_scanout_); }
    [[nodiscard]] bool default_scanout_ready() const;
    void discard_default_scanout();

private:
    struct ScanoutRead;
    std::shared_ptr<ScanoutRead> pending_scanout_;
    std::uint64_t last_scanout_publication_ { }, last_scanout_gpu_generation_ { };
    struct BufferLifetime { };
    struct CpuAccess;
    struct Buffer {
        std::uint32_t client { };
        std::uint32_t id { };
        std::uint32_t base { };
        std::uint32_t allocation_size { };
        std::uint32_t width { };
        std::uint32_t height { };
        std::uint32_t bytes_per_row { };
        std::uint32_t pixel_format { };
        std::uint32_t references { 1 };
        std::uint32_t seed { 1 };
        surface_transport::Kind transport {
            surface_transport::Kind::CoreSurfaceClientBuffer
        };
        bool owns_memory { };
        std::vector<std::uint32_t> lock_options;
        std::vector<SurfacePlane> planes;
        std::shared_ptr<const BufferLifetime> identity {
            std::make_shared<BufferLifetime>() };
    };
    struct PropertyKeys {
        std::uint64_t generation { UINT64_MAX };
        std::array<std::uint32_t, 9> addresses {};
    };
    // Both IOSurface layouts export the same property symbols.
    std::array<PropertyKeys, 2> property_keys_ {};
    PropertyKeys& property_keys(surface_transport::Kind transport)
    {
        return property_keys_[transport == surface_transport::Kind::CoreSurfaceClientBuffer ? 0U : 1U];
    }
    struct CreateRequest {
        std::uint32_t dictionary { };
        std::array<std::uint32_t, 7> properties { };
        std::size_t property_index { };
        bool non_global {};
        std::vector<SurfacePlane> planes;
        std::uint32_t number_output { };
        surface_transport::Kind transport {
            surface_transport::Kind::CoreSurfaceClientBuffer
        };
    };

    void dispatch(UserlandHleCall& call);
    void import_buffer(UserlandHleCall& call, Buffer& buffer, bool flushing);
    void synchronize_buffer(UserlandHleCall& call, Buffer& buffer, bool releasing);
    void release_buffer(UserlandHleCall& call, Buffer& buffer);
    void complete_buffer_release(
        UserlandHleCall& call, Buffer& buffer, bool client_mapping_live = true);
    void await_cpu_access(UserlandHleCall& call, std::shared_ptr<CpuAccess> pending);
    void complete_cpu_access(UserlandHleCall& call,
        const std::shared_ptr<CpuAccess>& pending, bool host_succeeded);
    void complete_buffer_lock(UserlandHleCall& call, Buffer& buffer,
        bool synchronized, bool seed_mapping_live = true);
    void create_from_dictionary(UserlandHleCall& call, std::uint32_t dictionary,
        surface_transport::Kind transport);
    void read_next_create_property(
        UserlandHleCall& call, const std::shared_ptr<CreateRequest>& request);
    void finish_create_from_dictionary(
        UserlandHleCall& call, const std::shared_ptr<CreateRequest>& request);
    [[nodiscard]] std::uint32_t create_default_buffer(UserlandHleCall& call,
        std::uint32_t requested_id = 0,
        surface_transport::Kind transport =
            surface_transport::Kind::CoreSurfaceClientBuffer);
    [[nodiscard]] std::uint32_t wrap_client_memory(UserlandHleCall& call,
        std::uint32_t base, std::uint32_t size,
        surface_transport::Kind transport);
    [[nodiscard]] std::uint32_t lookup_buffer(UserlandHleCall& call,
        std::uint32_t requested_id, surface_transport::Kind transport,
        bool resolved_port = false);
    [[nodiscard]] std::uint32_t create_mach_port(
        UserlandHleCall& call, const Buffer& buffer);
    [[nodiscard]] std::uint32_t lookup_from_mach_port(UserlandHleCall& call,
        std::uint32_t port_name, surface_transport::Kind transport);
    [[nodiscard]] std::uint32_t create_buffer(UserlandHleCall& call,
        std::uint32_t base, std::uint32_t size, std::uint32_t width,
        std::uint32_t height, std::uint32_t bytes_per_row,
        std::uint32_t pixel_format, bool owns_memory,
        std::uint32_t requested_id = 0, bool publish = true,
        surface_transport::Kind transport =
            surface_transport::Kind::CoreSurfaceClientBuffer,
        std::vector<SurfacePlane> planes = { }, bool non_global = false);
    [[nodiscard]] std::uint32_t acquire_client_buffer(
        UserlandHleCall& call, const surface_transport::ClientAbi& profile);
    void recycle_client_buffer(
        std::uint32_t client, const surface_transport::ClientAbi& profile);
    [[nodiscard]] std::uint32_t acquire_imported_mapping(
        UserlandHleCall& call, std::uint32_t size);
    void recycle_imported_mapping(std::uint32_t base, std::uint32_t size);
    void release_imported_mapping(AddressSpace& memory, std::uint32_t base,
        std::uint32_t size, std::uint64_t mapping_lease_token);
    void update_mapping_references(AddressSpace& memory, std::uint32_t id,
        std::uint32_t base, std::uint32_t size, bool retain);
    [[nodiscard]] std::uint32_t cached_property_key(UserlandHleCall& call,
        surface_transport::Kind transport, std::size_t index);
    [[nodiscard]] Buffer* find(std::uint32_t client);
    void submit(Buffer& buffer, UserlandHleCall& call);

    std::unordered_map<std::uint32_t, Buffer> buffers_;
    std::map<std::pair<std::uint32_t, surface_transport::Kind>, std::uint32_t>
        clients_by_id_;
    std::map<std::uint32_t, std::vector<std::uint32_t>> free_client_buffers_;
    // A single leased range may be wrapped by several local surface IDs.
    // Track their IDs so a stale wrapper cannot release a newer lease on
    // the same address. Other processes and Mach ports own the pages, not
    // this process' mapping.
    struct SurfaceMapping {
        std::uint32_t size;
        std::uint64_t token;
        std::vector<std::uint32_t> surface_ids;
    };
    std::map<std::uint32_t, SurfaceMapping> surface_mappings_;
    struct SurfaceRange {
        std::uint32_t base;
        std::uint32_t size;
    };
    std::map<std::uint32_t, SurfaceRange> deferred_mapping_releases_;
    // Reuse only reserved ranges no longer mapped in this process.
    std::map<std::uint32_t, std::uint32_t> free_imported_mappings_;
    std::size_t unsupported_trace_count_ { };
    std::optional<std::uint64_t> last_scanout_generation_;
    std::vector<std::uint32_t> last_scanout_pixels_;
    std::shared_ptr<DisplayState> display_;
    std::shared_ptr<SurfaceStore> surfaces_;
    std::shared_ptr<PresentationTracker> presentation_tracker_;
    std::shared_ptr<KernelSharedState> shared_state_;
    std::shared_ptr<SceneCoordinator> scene_coordinator_;
    CreateSurfacePortHandler create_surface_port_;
    LookupSurfacePortHandler lookup_surface_port_;
};

} // namespace ilemu
