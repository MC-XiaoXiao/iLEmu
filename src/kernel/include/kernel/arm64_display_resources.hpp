// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "graphics/display.hpp"
#include "graphics/framebuffer_composition.hpp"
#include "graphics/surface_store.hpp"
#include "kernel/kernel_iokit_display.hpp"
#include <atomic>
#include <array>
#include <functional>
#include <list>
#include <map>
#include <optional>

namespace ilemu::xnu::ipc {
enum class Right : std::uint32_t;
}

namespace ilemu {

class AddressSpace64;
class GlesRenderer;
struct GuestFileBacking;
enum class PerfSurfaceKind : std::uint8_t;

// The LCD and IOSurface registry are shared by the session. Each client
// maps the same backing pages at an address in its own task.
class Arm64DisplayResources {
public:
    enum class SwapWaitKind : std::uint32_t { Retirement = 0, Submission = 1, Drain = 2 };
    struct SwapWait {
        std::uint32_t connection;
        std::uint32_t token;
        SwapWaitKind kind;
        std::optional<std::uint64_t> deadline;
        std::uint32_t reply_object;
        xnu::ipc::Right reply_right;
    };

    // Mach reply capabilities and deadlines are protected by mach_mutex.
    struct SwapWaits {
        std::list<SwapWait> pending;
        std::optional<std::uint64_t> earliest;
    };

    // Only a completed renderer publication is eligible for scanout. The
    // producer revokes it before admitting another write or scattering pages.
    struct NativeImage {
        std::shared_ptr<GlesRenderer> renderer;
        std::shared_ptr<HostSurface> surface;
        std::atomic<bool> current {};
        ~NativeImage();
    };
    [[nodiscard]] static std::shared_ptr<NativeImage> create_native_image(
        const std::shared_ptr<GlesRenderer>&, DisplayGeometry, PerfSurfaceKind);
    // Shared by every attachment of this allocation, including imported views.
    // Display role belongs to the allocation. Pixel validity belongs to the
    // current producer and is revoked by its page gate on CPU observation.
    struct ScanoutSource {
        virtual ~ScanoutSource() = default;
        virtual std::shared_ptr<NativeImage> prepare_scanout(const SurfaceStore&) = 0;
        virtual bool settle_seed() { return false; }
    };
    struct DeferredSurface {
    private:
        friend class Arm64DisplayResources;
        struct SharedInfo;
        const std::shared_ptr<GuestPageBacking> shared_ro;
        SharedInfo& info;
        std::atomic<std::uint32_t>& values_size;

    public:
        explicit DeferredSurface(bool compact = false);
        // GPU publications and native IOSurfaceGetSeed observe the same word.
        std::atomic<std::uint32_t>& seed;
        // A page observer can publish the finished frame and retire its GL
        // producer before SwapEnd. Keep the fence with the allocation. The
        // sentinel must be distinct from every guest seed (including zero).
        static constexpr std::uint64_t unpublished = 1ULL << 32;
        std::atomic<std::uint64_t> published_seed { unpublished };
        // A prediction only. Never changes access rights or pixel validity.
        std::atomic<bool> cpu_consumer {};
        bool scanout {};
        std::weak_ptr<ScanoutSource> producer;
    };
    [[nodiscard]] std::shared_ptr<DeferredSurface> deferred_surface(const SurfaceStore::SharedPages&) const;

    explicit Arm64DisplayResources(DisplayGeometry geometry);

    [[nodiscard]] DisplayState& display() noexcept { return display_; }
    [[nodiscard]] const SurfaceStore& surface_store() const noexcept { return surfaces_; }
    [[nodiscard]] bool allocate_default_surface();
    [[nodiscard]] std::uint32_t next_swap_token() noexcept;
    [[nodiscard]] std::optional<std::uint32_t> current_swap_token() const noexcept
    {
        return current_swap_token_;
    }
    void set_powered_on(bool powered_on);
    [[nodiscard]] SwapWaits& swap_waits() noexcept { return swap_waits_; }
    [[nodiscard]] std::shared_ptr<SurfaceTransportLease> export_surface(
        std::uint32_t pid, std::uint32_t id) const;
    [[nodiscard]] std::optional<SurfaceStore::SharedPages> retain_surface_pages(
        std::uint32_t pid, std::uint32_t id) const;
    [[nodiscard]] bool uses_tiled_gpu_view(
        const SurfaceStore::SharedPages& pages) const;
    [[nodiscard]] bool write_surface_argb(AddressSpace64& memory,
        std::uint32_t pid, std::uint32_t id,
        std::span<const std::uint32_t> pixels);
    [[nodiscard]] bool fill_retained_surface_argb(const SurfaceStore::SharedPages& pages,
        std::uint32_t argb, const HostRectangle& area,
        std::optional<std::uint64_t>* published_generation = nullptr);
    [[nodiscard]] bool write_retained_surface_argb(
        const SurfaceStore::SharedPages& pages,
        std::span<const std::uint32_t> pixels, const HostRectangle& area);
    [[nodiscard]] bool write_retained_surface_argb(
        const SurfaceStore::SharedPages& pages,
        std::span<const std::uint32_t> pixels, const HostRectangle& area,
        std::span<std::uint64_t> expected_generations);
    [[nodiscard]] bool write_retained_surface_argb(
        const SurfaceStore::SharedPages& pages,
        std::span<const std::uint32_t> pixels, const HostRectangle& area,
        std::span<std::uint64_t> expected_generations, SurfaceStore::ArgbSource source,
        std::optional<std::uint64_t>* published_generation = nullptr);
    [[nodiscard]] kernel_iokit::display::MethodResult import_surface(
        AddressSpace64& memory, std::uint32_t pid, std::uint32_t connection,
        std::uint32_t id, std::uint32_t output_capacity);
    static constexpr std::uint32_t maximum_value_bytes = 16U * 1024U * 1024U;
    [[nodiscard]] kernel_iokit::display::MethodResult surface_method(
        AddressSpace64& memory, std::uint32_t pid, std::uint32_t connection,
        std::uint32_t selector, std::span<const std::uint64_t> scalars,
        std::span<const std::byte> input, std::uint32_t scalar_output_capacity,
        std::uint32_t output_capacity);
    [[nodiscard]] std::uint32_t submit_swap(
        std::uint32_t pid, std::uint32_t connection, std::span<const std::byte> packet,
        std::uint32_t signaled_layers);
    [[nodiscard]] std::optional<std::uint32_t> signal_queued_swap(
        std::uint32_t token, std::uint32_t layer);
    [[nodiscard]] bool has_queued_swap(std::optional<std::uint32_t> token) const;
    void cancel_queued_swaps(std::uint32_t connection);
    [[nodiscard]] bool cancel_queued_swap(std::uint32_t token, std::uint32_t layer);
    [[nodiscard]] bool has_surface_client(std::uint32_t pid,
        std::uint32_t connection) const;
    void close_surface_client(
        AddressSpace64& memory, std::uint32_t pid, std::uint32_t connection);
    void close_surface_client(
        AddressSpace64* memory, std::uint32_t pid, std::uint32_t connection);
    void retire_process(std::uint32_t pid);

private:
    bool publish_surface_argb(const SurfaceStore::SharedPages& pages,
        std::span<const std::uint32_t> pixels, const HostRectangle& area,
        std::span<std::uint64_t> expected_generations, SurfaceStore::ArgbSource source,
        std::optional<std::uint64_t>* published_generation, std::optional<std::uint32_t> solid);
    enum class SurfaceStorage { Allocated, WrappedPages, WrappedPartialPages };
    struct SurfaceState : DeferredSurface {
        explicit SurfaceState(bool compact, bool visible,
            SurfaceStorage kind = SurfaceStorage::Allocated, bool tiled_view = false)
            : DeferredSurface(compact), globally_visible(visible), storage(kind), tiled(tiled_view) {}
        bool globally_visible;
        SurfaceStorage storage { SurfaceStorage::Allocated };
        bool tiled { };
        std::shared_ptr<GuestFileBacking> allocation;
        std::vector<std::byte> values;
    };

    struct Mapping {
        std::uint64_t address;
        std::uint32_t size;
        std::uint32_t references;
        std::shared_ptr<SurfaceTransportLease> lease;
        std::shared_ptr<SurfaceState> state;
        std::uint64_t shared_address {};

        kernel_iokit::display::MethodResult metadata(
            const SurfaceStore::Backing& surface, std::uint32_t data_offset) const;
        void unmap(AddressSpace64& memory) const;
    };
    struct Transport {
        std::shared_ptr<SurfaceTransportLease> pages;
        std::shared_ptr<SurfaceState> state;
    };
    struct SurfaceUse {
        explicit SurfaceUse(Transport transport)
            : retained(std::move(transport))
        {
        }
        SurfaceUse(const SurfaceUse&) = delete;
        SurfaceUse& operator=(const SurfaceUse&) = delete;
        ~SurfaceUse();
        Transport retained;
        std::uint32_t count { };
    };
    struct Layer {
        std::shared_ptr<const SurfaceStore::SharedPages> surface;
        FramebufferRectangle source;
        FramebufferRectangle destination;
    };
    struct Swap {
        std::uint32_t pid;
        std::uint32_t connection;
        std::uint32_t token;
        std::uint32_t enabled;
        std::uint32_t completed;
        std::uint32_t background;
        std::array<Layer, 4> layers;
    };
    using Client = std::pair<std::uint32_t, std::uint32_t>;

    kernel_iokit::display::MethodResult install_mapping(AddressSpace64& memory,
        Client client, const SurfaceStore::Backing& surface,
        std::uint32_t data_offset, Mapping mapping);
    kernel_iokit::display::MethodResult create_surface(AddressSpace64& memory,
        Client client, std::span<const std::byte> input,
        std::uint32_t output_capacity);
    kernel_iokit::display::MethodResult wrap_client_image(AddressSpace64& memory,
        Client client, std::span<const std::byte> input);
    kernel_iokit::display::MethodResult wrap_client_pages(AddressSpace64& memory,
        Client client, std::uint64_t address, SurfaceStore::Backing backing,
        std::vector<std::byte> values = {});
    kernel_iokit::display::MethodResult lookup_surface(AddressSpace64& memory,
        Client client, std::uint32_t id, bool transferred = false);
    std::uint32_t change_surface_use(Client client, std::uint32_t id, bool increment);
    [[nodiscard]] bool may_access_surface(
        std::uint32_t pid, std::uint32_t id) const;
    std::uint32_t present_cpu(const std::array<Layer, 4>& layers, std::uint32_t background,
        std::uint32_t pid);
    bool present_native(const std::array<Layer, 4>& layers, std::uint32_t background,
        std::uint32_t pid);
    std::array<std::shared_ptr<NativeImage>, 3> scanout_pool_;
    std::weak_ptr<const DisplayFrame> last_cpu_source_;
    std::weak_ptr<const std::vector<std::uint32_t>> last_cpu_composite_;
    std::uint32_t last_cpu_background_ {};
    std::uint32_t present_swap(const Swap& swap);
    std::uint32_t present_ready_swaps();

    // A single IOSurface user-client ABI serves all tasks in this kernel.
    enum class SurfaceAbi { Unknown, Extended, Compact };
    SurfaceAbi surface_abi_ { SurfaceAbi::Unknown };
    DisplayState display_;
    SurfaceStore surfaces_;
    std::shared_ptr<SurfaceTransportLease> default_surface_;
    std::shared_ptr<SurfaceState> default_surface_state_;
    std::uint32_t next_swap_token_ { 1 };
    std::optional<std::uint32_t> current_swap_token_;
    std::map<Client, std::map<std::uint32_t, Mapping>> clients_;
    std::map<std::uint32_t, std::weak_ptr<SurfaceState>> surface_states_;
    std::array<Layer, 4> layers_;
    std::uint32_t background_argb_ { 0xff000000 };
    SwapWaits swap_waits_;
    std::map<Client, std::map<std::uint32_t, SurfaceUse>> uses_;
    std::list<Swap> queued_swaps_;
};

} // namespace ilemu
