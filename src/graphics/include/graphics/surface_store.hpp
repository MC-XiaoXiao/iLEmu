// SPDX-License-Identifier: GPL-3.0-or-later
//
// Manage shared guest surfaces, pixel formats and host presentation
// leases.

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <vector>

#include "foundation/camera_input.hpp"
#include "foundation/file_page_cache.hpp"
#include "graphics/surface_plane.hpp"
#include "graphics/framebuffer_composition.hpp"

namespace ilemu {

class AddressSpace;
void decode_nv12_row(const std::byte* row, const std::byte* uv,
    std::span<std::uint32_t> pixels, bool full_range);

class HostSurface;
class GlesRendererOwner;
struct SurfaceCpuReadback;
class SurfaceTransportLease;
struct HostRectangle;
struct DisplayFrame;

constexpr std::uint32_t surface_fourcc(char a, char b, char c, char d)
{
    return (static_cast<std::uint32_t>(a) << 24U) |
           (static_cast<std::uint32_t>(b) << 16U) |
           (static_cast<std::uint32_t>(c) << 8U) |
           static_cast<std::uint32_t>(d);
}

inline constexpr std::uint32_t surface_pixel_format_bgra =
    surface_fourcc('B', 'G', 'R', 'A');
inline constexpr std::uint32_t surface_pixel_format_rgba =
    surface_fourcc('R', 'G', 'B', 'A');
// Two channels per texel in increasing address order, luminance then alpha.
inline constexpr std::uint32_t surface_pixel_format_la08 =
    surface_fourcc('L', 'A', '0', '8');
inline constexpr std::uint32_t surface_pixel_format_rgb555 =
    surface_fourcc('R', 'G', '1', '5');
// Public CoreSurface client images use 'L555' for the same little-endian,
// opaque RGB555 layout exposed to MBX clients as 'RG15'. Keep both names so
// imported metadata still reports the format chosen by the firmware.
inline constexpr std::uint32_t surface_pixel_format_rgb555_le =
    surface_fourcc('L', '5', '5', '5');
// Legacy CoreSurface's little-endian ARGB1555 client-image format. The
// firmware names it 's551': bit 15 is alpha and bits 14:0 are RGB555.
inline constexpr std::uint32_t surface_pixel_format_argb1555 =
    surface_fourcc('s', '5', '5', '1');
// CoreVideo's packed 4:2:2 capture format: Y0 Cb Y1 Cr for each pixel pair.
inline constexpr std::uint32_t surface_pixel_format_yuvs =
    surface_fourcc('y', 'u', 'v', 's');
inline constexpr std::uint32_t surface_pixel_format_yuvf =
    surface_fourcc('y', 'u', 'v', 'f');
// CoreVideo/IOSurface's UYVY spelling for the same packed 4:2:2 samples.
inline constexpr std::uint32_t surface_pixel_format_2vuy =
    surface_fourcc('2', 'v', 'u', 'y');

// Bi-planar Y and interleaved CbCr. The planes have independent strides.
inline constexpr std::uint32_t surface_pixel_format_420v =
    surface_fourcc('4', '2', '0', 'v');
inline constexpr std::uint32_t surface_pixel_format_420f =
    surface_fourcc('4', '2', '0', 'f');

constexpr bool surface_is_nv12(std::uint32_t pixel_format)
{
    return pixel_format == surface_pixel_format_420v ||
           pixel_format == surface_pixel_format_420f;
}

constexpr bool surface_is_yuv422(std::uint32_t pixel_format)
{
    return pixel_format == surface_pixel_format_yuvs ||
           pixel_format == surface_pixel_format_yuvf ||
           pixel_format == surface_pixel_format_2vuy;
}

constexpr bool surface_is_rgb555(std::uint32_t pixel_format)
{
    return pixel_format == surface_pixel_format_rgb555 ||
           pixel_format == surface_pixel_format_rgb555_le;
}

constexpr bool surface_is_packed_555(std::uint32_t pixel_format)
{
    return surface_is_rgb555(pixel_format) ||
           pixel_format == surface_pixel_format_argb1555;
}

// QuartzCore can wrap a single-channel mask or a luminance/alpha image
// directly as a texture. Neither is a four-byte render target.
constexpr std::uint32_t surface_mask_bytes(std::uint32_t pixel_format)
{
    if (pixel_format == surface_fourcc('A', '0', '0', '8'))
        return 1;
    if (pixel_format == surface_fourcc('L', 'A', '0', '8'))
        return 2;
    return 0;
}

constexpr bool surface_is_32bit(std::uint32_t pixel_format)
{
    return pixel_format == surface_pixel_format_bgra ||
           pixel_format == surface_pixel_format_rgba;
}

constexpr std::uint32_t surface_decode_packed_555(
    std::uint32_t pixel_format, std::uint16_t packed)
{
    const auto red =
        (static_cast<std::uint32_t>(packed >> 10U) & 0x1fU) * 255U / 31U;
    const auto green =
        (static_cast<std::uint32_t>(packed >> 5U) & 0x1fU) * 255U / 31U;
    const auto blue = (static_cast<std::uint32_t>(packed) & 0x1fU) * 255U / 31U;
    const auto alpha =
        pixel_format == surface_pixel_format_argb1555 && (packed & 0x8000U) == 0
            ? 0U
            : 0xffU;
    return (alpha << 24U) | (red << 16U) | (green << 8U) | blue;
}

constexpr std::uint16_t surface_encode_packed_555(
    std::uint32_t pixel_format, std::uint32_t argb)
{
    const auto red = ((argb >> 16U) & 0xffU) * 31U / 255U;
    const auto green = ((argb >> 8U) & 0xffU) * 31U / 255U;
    const auto blue = (argb & 0xffU) * 31U / 255U;
    const auto alpha =
        pixel_format == surface_pixel_format_argb1555 && (argb >> 24U) >= 0x80U
            ? 0x8000U
            : 0U;
    return static_cast<std::uint16_t>(
        alpha | (red << 10U) | (green << 5U) | blue);
}

constexpr std::uint32_t surface_bytes_per_pixel(std::uint32_t pixel_format)
{
    if (surface_is_32bit(pixel_format))
        return 4U;
    if (surface_is_packed_555(pixel_format) || pixel_format == surface_pixel_format_la08 ||
        surface_is_yuv422(pixel_format)) {
        return 2U;
    }
    return 0U;
}

// Each process owns one SurfaceStore with process-local virtual addresses.
// Stores inherited across fork/spawn share a registry of page backings so a
// CoreSurface transport ID can be imported into a different guest address
// space without assuming that both tasks chose the same virtual address.
class SurfaceStore {
public:
    struct CpuSynchronizationOptions {
        bool avoid_sync { };
        bool read_only { };
    };

    ~SurfaceStore();
    // Configured once before the first guest image is installed.
    void enable_incremental_imports() noexcept { incremental_imports_ = true; }

    struct Provenance {
        // The task that first published the backing. Importers retain this
        // identity instead of replacing it with the compositor's task.
        std::uint32_t producer_process_id { };
        // Assigned by the shared registry at publication time so reused
        // process or transport identifiers still describe distinct surfaces.
        std::uint64_t publication_sequence { };
        // Client-owned images can be rewritten through the original mapping
        // without a writable CoreSurface lock.
        bool client_memory { };
        // Only set for an owned IOSurface with a resolved non-global property.
        bool non_global {};
    };

    struct Backing {
        std::uint32_t id { };
        std::uint32_t base { };
        std::uint32_t allocation_size { };
        std::uint32_t width { };
        std::uint32_t height { };
        std::uint32_t bytes_per_row { };
        std::uint32_t pixel_format { };
        Provenance provenance;
        std::vector<SurfacePlane> planes;

        [[nodiscard]] bool valid_nv12() const;
    };

    struct SharedMapping {
        Backing metadata;
        std::uint32_t mapping_size { };
    };

    // Shared CPU-backed surfaces have no process-local address in the store.
    // Each VM can map the pages at the address required by its client ABI.
    struct SharedPages {
        SharedMapping mapping;
        std::uint32_t data_offset;
        std::vector<std::shared_ptr<GuestPageBacking>> pages;
        std::shared_ptr<SurfaceTransportLease> lease;
    };

    void reset();
    void inherit_state(const SurfaceStore& parent);
    // A fresh exec address space has no process-local CoreSurface mappings,
    // but transport identifiers remain global kernel objects. Share only the
    // registry; callers import individual mappings through Lookup as firmware
    // passes their IDs between tasks.
    void share_registry(const SurfaceStore& peer);
    [[nodiscard]] bool process_private(std::uint32_t id) const;
    void mark_externally_shared(std::uint32_t id);
    // Device-assigned transport names are published explicitly and must not
    // be issued to ordinary automatically numbered surfaces.
    void reserve_identifier(std::uint32_t id);
    [[nodiscard]] std::uint32_t allocate_identifier();
    [[nodiscard]] std::uint64_t publication_watermark() const;
    [[nodiscard]] bool publish(AddressSpace& memory, Backing backing);
    enum class Lookup { NumericId, ResolvedMachPort };
    enum class SharedPageOwnership { Borrowed, NewlyAllocated };
    [[nodiscard]] std::shared_ptr<SurfaceTransportLease> publish_shared_pages(
        Backing backing, std::uint32_t data_offset,
        std::vector<std::shared_ptr<GuestPageBacking>> pages,
        SharedPageOwnership ownership = SharedPageOwnership::Borrowed);
    [[nodiscard]] std::optional<SharedPages> shared_pages(
        std::uint32_t id, Lookup lookup = Lookup::NumericId) const;
    // Logical row and mapping bounds only. Never observes pending pixels.
    [[nodiscard]] static bool valid_shared_argb(const SharedPages&);
    [[nodiscard]] static bool same_argb_backing(const SharedPages&, const SharedPages&);
    [[nodiscard]] static GuestSurfaceWriteTracker* shared_page_tracker(
        const SharedPages& surface);
    [[nodiscard]] static SurfacePublicationGate* shared_page_publication_gate(const SharedPages& surface);
    // Pin before taking a registry or HostSurface lock if the next operation
    // may inspect or write the shared image, including through a wrapper.
    [[nodiscard]] static bool pin_shared_argb_access(const SharedPages& surface,
        SurfaceCpuAccessSet& access);
    [[nodiscard]] static std::optional<std::vector<std::uint32_t>>
    read_shared_argb(const SharedPages& surface);
    [[nodiscard]] static bool fill_shared_argb(const SharedPages& surface,
        std::uint32_t argb, const HostRectangle& area);
    // Pixels describe the entire source frame in host row order.
    [[nodiscard]] static bool write_shared_argb(const SharedPages& surface,
        std::span<const std::uint32_t> pixels, const HostRectangle& area);
    enum class ArgbSource { FullSurface, Rectangle };
    // Advance expected page versions by the writes performed here. Versions
    // published by other writers must not be incorporated into this proof.
    [[nodiscard]] static bool write_shared_argb(const SharedPages& surface,
        std::span<const std::uint32_t> pixels, const HostRectangle& area,
        std::span<std::uint64_t> expected_generations);
    [[nodiscard]] static bool write_shared_argb(const SharedPages& surface,
        std::span<const std::uint32_t> pixels, const HostRectangle& area,
        std::span<std::uint64_t> expected_generations, ArgbSource source);
    struct PublishedFrameInfo {
        std::shared_ptr<const DisplayFrame> frame;
        FramebufferCoverage coverage;
    };
    [[nodiscard]] static PublishedFrameInfo find_published_argb_frame_info(
        const SharedPages& surface, std::uint64_t generation);
    [[nodiscard]] static PublishedFrameInfo read_frame_pinned(
        const SharedPages& surface, const SurfacePublicationGate::CpuAccess& pin);
    static void cache_published_argb_frame(const SharedPages& surface,
        std::uint64_t generation, std::shared_ptr<const DisplayFrame> frame);
    [[nodiscard]] static std::shared_ptr<const DisplayFrame> find_published_argb_frame(
        const SharedPages& surface, std::uint64_t generation);
    [[nodiscard]] static bool publish_deferred_shared_argb(const SharedPages& surface,
        std::vector<std::uint32_t>&& pixels, const HostRectangle& area,
        const SurfacePublicationGate::Publication& authority,
        std::optional<FramebufferCoverage> coverage = {});
    [[nodiscard]] static bool publish_deferred_shared_argb(const SharedPages& surface,
        std::span<const std::uint32_t> pixels, const HostRectangle& area,
        const SurfacePublicationGate::Publication& authority);
    [[nodiscard]] std::optional<SharedMapping> shared_mapping(
        std::uint32_t id, Lookup lookup = Lookup::NumericId) const;
    // A kernel transport port retains its shared backing independently of
    // every process-local client until the port object itself is reclaimed.
    [[nodiscard]] std::shared_ptr<SurfaceTransportLease>
    acquire_transport_lease(std::uint32_t id, const HostSurface* expected = nullptr,
        Lookup lookup = Lookup::NumericId) const;
    [[nodiscard]] bool matches_publication(
        std::uint32_t id, std::uint64_t sequence) const;
    [[nodiscard]] std::optional<Backing> import(
        AddressSpace& memory, std::uint32_t id, std::uint32_t mapping_address);
    [[nodiscard]] std::optional<Backing> import(AddressSpace& memory,
        const SharedMapping& expected, std::uint32_t mapping_address,
        std::uint64_t* mapping_lease_token, Lookup lookup = Lookup::NumericId);
    // CoreSurface wrappers and graphics API surfaces own the shared backing
    // independently. Retain/release local ownership without duplicating the
    // process mapping or the registry's per-store reference.
    [[nodiscard]] bool retain(std::uint32_t id);
    // Return metadata and take the matching local reference atomically.
    [[nodiscard]] std::optional<Backing> retain_backing(std::uint32_t id);
    void release(std::uint32_t id);
    [[nodiscard]] std::optional<Provenance> provenance(std::uint32_t id) const;
    [[nodiscard]] std::optional<Backing> find(std::uint32_t id) const;
    [[nodiscard]] std::shared_ptr<HostSurface> host_surface(
        std::uint32_t id) const;
    // Snapshot just the fields needed to admit a display layer. The host
    // surface and dimensions always describe the same local publication.
    struct LayerSource {
        Provenance provenance;
        std::uint32_t width, height, bytes_per_row, pixel_format;
        std::shared_ptr<HostSurface> surface;
    };
    [[nodiscard]] std::optional<LayerSource> layer_source(std::uint32_t id) const;
    struct TextureSource {
        std::shared_ptr<HostSurface> surface;
        bool client_written { };
    };
    [[nodiscard]] TextureSource texture_source(std::uint32_t id) const;
    [[nodiscard]] std::optional<std::vector<std::uint32_t>> read_argb(
        AddressSpace& memory, std::uint32_t id) const;
    struct CpuReadResult {
        enum class State { Completed, PendingGpu, Failed };
        State state { State::Failed };
        std::vector<std::uint32_t> pixels;
        std::uint64_t gpu_generation { };
    };
    // Core-only CPU path. PendingGpu requests a separate owned host capture;
    // this function never waits for the driver or accesses a stale CPU shadow.
    [[nodiscard]] CpuReadResult try_read_argb(
        AddressSpace& memory, std::uint32_t id) const;
    // CPU map is the explicit GPU completion/readback boundary. The resulting
    // pixels are copied into the guest mapping for firmware access.
    [[nodiscard]] bool synchronize_for_cpu(AddressSpace& memory,
        std::uint32_t id, CpuSynchronizationOptions options) const;
    [[nodiscard]] std::optional<bool> cpu_sync_required(
        std::uint32_t id, CpuSynchronizationOptions options) const;
    // Core-only publication of a separately captured host result. Preserve
    // guest writes not yet imported by synchronize_from_guest.
    [[nodiscard]] bool complete_cpu_readback(AddressSpace& memory,
        const Backing& expected, const SurfaceCpuReadback& readback) const;
    // Imports guest CPU writes even when a newer GPU generation exists. This
    // is the unlock/flush direction, not a GPU readback request.
    enum class CpuImportResult { Completed, PendingGpu, Failed };
    // Core-only import. PendingGpu changes neither the guest baseline nor the
    // CPU shadow; retry after an owned capture has populated the current cache.
    [[nodiscard]] CpuImportResult try_synchronize_from_guest(
        AddressSpace& memory, std::uint32_t id) const;
    [[nodiscard]] bool synchronize_from_guest(
        AddressSpace& memory, std::uint32_t id) const;
    // A display-only RGB shadow for a bi-planar hardware layer. It is not a
    // writable GLES target and is materialized only for visible video buffers.
    [[nodiscard]] std::shared_ptr<HostSurface> video_scanout(
        AddressSpace& memory, std::uint32_t id) const;
    void set_camera_preview(
        std::uint32_t id, std::optional<CameraPreview>) const;
    [[nodiscard]] std::optional<CameraPreview> camera_preview(
        std::uint32_t id) const;
    [[nodiscard]] std::optional<CameraPreview> camera_source_at(
        std::uint32_t luma, unsigned width, unsigned height) const;
    [[nodiscard]] bool write_camera_frame(AddressSpace& memory, std::uint32_t id,
        const CameraFrameView& frame, unsigned rotation) const;
    [[nodiscard]] bool write_argb(AddressSpace& memory, std::uint32_t id,
        std::span<const std::uint32_t> pixels) const;
    // Record an actual completed core CPU write without rereading guest
    // memory or advancing GPU completion. Only the written region changes.
    [[nodiscard]] bool record_cpu_write(const Backing& expected,
        HostRectangle rectangle, std::span<const std::uint32_t> pixels) const;
    [[nodiscard]] bool write_bytes(AddressSpace& memory, std::uint32_t id,
        std::span<const std::byte> bytes) const;
    // Rotate clockwise, then optionally mirror the output left-to-right.
    // Omitted rectangles cover their entire surface.
    [[nodiscard]] bool transfer_scaled(AddressSpace& memory,
        std::uint32_t source_id, std::uint32_t destination_id,
        unsigned rotation = 0, bool mirror = false,
        const HostRectangle* source_region = nullptr,
        const HostRectangle* destination_region = nullptr) const;
    [[nodiscard]] bool transfer_nv12_scaled(AddressSpace& memory,
        std::uint32_t source_id, std::uint32_t destination_id,
        unsigned rotation, bool mirror = false) const;

private:
    static std::optional<std::vector<std::uint32_t>> gather_argb(const SharedPages& surface);
    [[nodiscard]] static bool publish_deferred_argb_impl(const SharedPages& surface,
        std::span<const std::uint32_t> pixels, const HostRectangle& area,
        const SurfacePublicationGate::Publication& authority, std::vector<std::uint32_t>* owned,
        std::optional<FramebufferCoverage> coverage = {});
    [[nodiscard]] static bool write_shared_argb_impl(const SharedPages& surface,
        std::span<const std::uint32_t> pixels, const HostRectangle& area,
        std::span<std::uint64_t> expected_generations, ArgbSource source,
        std::optional<std::uint32_t> solid = std::nullopt);
    friend class SurfaceTransportLease;
    bool incremental_imports_ { };
    struct SyncState {
        std::mutex mutex;
        std::vector<std::uint64_t> shared_page_generations;
        // Initial and cleared surfaces often have a uniform guest baseline.
        // Preserve it losslessly even across GPU writes and shared aliases.
        std::vector<std::uint32_t> guest_pixel_snapshot;
        std::size_t uniform_count {};
        std::uint32_t uniform_pixel {};
        void compact_snapshot();
        std::vector<std::uint32_t>& snapshot();
        std::uint64_t guest_gpu_generation { };
        std::shared_ptr<GlesRendererOwner> video_owner;
        std::shared_ptr<HostSurface> video_surface;
        std::optional<CameraPreview> preview;
        // Nonzero only when the entire host CPU image matched the guest.
        std::uint64_t matching_cpu_generation { };
    };
    struct SharedObject {
        Backing metadata;
        std::uint32_t page_offset { };
        std::uint32_t mapping_size { };
        std::vector<std::shared_ptr<GuestPageBacking>> pages;
        std::shared_ptr<HostSurface> host_surface;
        std::shared_ptr<GlesRendererOwner> renderer_lifetime;
        std::shared_ptr<SyncState> sync_state;
        // Concurrent readers of this publication share one registry hold.
        // Do not keep the hold alive from the registry itself.
        std::weak_ptr<SurfaceTransportLease> transport;
        std::size_t store_references { };
        // Fork and export permanently revoke GPU flush elision.
        bool flush_shared { };
    };
    struct SharedRegistry {
        std::atomic_uint32_t default_scanout_producer_pid_ { };
        std::atomic_bool scanout_present {};
        mutable std::mutex mutex;
        std::map<std::uint32_t, SharedObject> objects;
        std::set<std::uint32_t> reserved_identifiers;
        std::uint32_t next_identifier { 1 };
        std::uint64_t publication_watermark { };
    };

    [[nodiscard]] std::optional<std::vector<std::uint32_t>> read_guest_argb(
        AddressSpace& memory, const Backing& backing) const;
    [[nodiscard]] std::optional<std::vector<std::uint32_t>>
    read_guest_argb_region(AddressSpace& memory, const Backing& backing,
        HostRectangle rectangle) const;
    [[nodiscard]] bool write_argb_region_to_guest(AddressSpace& memory,
        const Backing& backing, HostRectangle rectangle,
        std::span<const std::uint32_t> pixels) const;
    [[nodiscard]] std::shared_ptr<SyncState> shared_sync_state(
        std::uint32_t id) const;
    void update_guest_sync_generation(
        AddressSpace& memory, const Backing& backing) const;
    bool update_guest_snapshot(const Backing& backing, HostRectangle rectangle,
        std::span<const std::uint32_t> pixels, bool encode_pixels = false) const;

public:
    static constexpr std::uint32_t default_scanout_id = 0x100U;
    std::uint32_t default_scanout_producer() const noexcept
    {
        return registry_->default_scanout_producer_pid_.load(std::memory_order_acquire);
    }
private:
    mutable std::mutex mutex_;
    // A local mapping owns one registry reference until its last release.
    // std::map nodes are stable. Only immutable fields of the publication
    // may be read with mutex_ alone, never flush_shared or lease bookkeeping.
    struct LocalBacking {
        Backing metadata;
        const SharedObject* publication;
        // Local holds and the weak hint are guarded by mutex_. They are
        // independent of the immutable metadata returned to readers.
        mutable std::size_t references { 1 };
        mutable std::weak_ptr<SurfaceTransportLease> transport {};
    };
    std::map<std::uint32_t, LocalBacking> backings_;
    mutable std::array<const LocalBacking*, 32> recent_ {};
    [[nodiscard]] const LocalBacking* local_locked(std::uint32_t id) const;
    [[nodiscard]] const SharedObject* lookup_locked(std::uint32_t id, Lookup lookup,
        std::unique_lock<std::mutex>& remote_lock) const;
    std::shared_ptr<SharedRegistry> registry_ {
        std::make_shared<SharedRegistry>()
    };
};

} // namespace ilemu
