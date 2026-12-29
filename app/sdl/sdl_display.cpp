// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Present guest frames in an SDL window and coordinate native
// presentation.

#include "app/sdl_display.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "foundation/android_thread_affinity.hpp"
#include "foundation/application_display.hpp"
#include "graphics/display.hpp"
#include "graphics/gles_renderer.hpp"
#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
#include "app/android_touch_timing.hpp"
#include "camera_presenter.hpp"
#include "graphics/gles_work_completion.hpp"
#endif
#include "foundation/performance.hpp"
#include "sdl_input.hpp"
#include "../../src/host/graphics/panel_presenter.hpp"

#if defined(__linux__) || defined(__ANDROID__)
#include <pthread.h>
#endif

#if defined(ILEMU_HAS_SDL2)
#include <SDL.h>
#if defined(ILEMU_HAS_VULKAN)
#include <SDL_vulkan.h>
#endif
#endif

namespace ilemu {
namespace {

#if defined(__ANDROID__)
    // SDLActivity has one SDLSurface. The document picker may replace its
    // ANativeWindow without changing the size of the SDL window.
    std::mutex android_surface_mutex;
    std::atomic<std::uint64_t> android_surface { };
    std::uint64_t next_android_surface { };
#endif

#if defined(ILEMU_HAS_SDL2)
    // sdl2-compat defaults to emulating X11's non-DPI-aware behavior on
    // Wayland. Opt into logical window coordinates backed by the compositor's
    // full pixel density. Classic SDL2 and non-Wayland backends safely retain
    // this unknown/backend-specific hint without changing their behavior.
    constexpr auto sdl_wayland_scale_to_display_hint =
        "SDL_VIDEO_WAYLAND_SCALE_TO_DISPLAY";

    void configure_sdl_dpi_awareness()
    {
        SDL_SetHintWithPriority(sdl_wayland_scale_to_display_hint, "0",
            SDL_HINT_OVERRIDE);
    }

    DisplayGeometry configure_renderer_coordinates(SDL_Renderer* renderer)
    {
        int width { };
        int height { };
        if (SDL_GetRendererOutputSize(renderer, &width, &height) != 0) {
            throw std::runtime_error { "SDL renderer output query failed: " +
                                       std::string { SDL_GetError() } };
        }
        int logical_width { };
        int logical_height { };
        SDL_RenderGetLogicalSize(renderer, &logical_width, &logical_height);
        // Explicit logical coordinates make SDL2 and sdl2-compat transform
        // mouse events consistently. Keep drawing in output pixels, with our
        // own aspect-fit viewport, including after a resize or DPI change.
        if (width > 0 && height > 0 &&
            (logical_width != width || logical_height != height) &&
            SDL_RenderSetLogicalSize(renderer, width, height) != 0) {
            throw std::runtime_error { "SDL renderer logical size failed: " +
                                       std::string { SDL_GetError() } };
        }
        return { static_cast<std::uint32_t>(std::max(width, 0)),
            static_cast<std::uint32_t>(std::max(height, 0)) };
    }
#endif

    // Guest owners and firmware surface identifiers are narrower than the host
    // surface key. Reserve this owner for frames synthesized by the SDL
    // presenter itself, such as the black panel emitted while display power is
    // off.
    constexpr auto sdl_presenter_surface_owner =
        std::numeric_limits<std::uint64_t>::max();
    std::atomic<std::uint64_t> next_sdl_presenter_surface { 1 };
    // Only an active frame and the repaint cache need private staging.
    constexpr std::size_t presentation_surface_capacity = 3;
    // One shared budget across admission, in-flight work and fallback.
    constexpr std::size_t presentation_queue_capacity = 8;

    struct QueuedFrame : DisplayFrame {
        explicit QueuedFrame(DisplayFrame frame)
            : DisplayFrame(std::move(frame))
        {
        }
        bool ordering_barrier { };
        bool black_panel { };
    };

    [[maybe_unused]] bool supersedes(
        const QueuedFrame& next, const QueuedFrame& previous)
    {
        if (previous.ordering_barrier || next.ordering_barrier ||
            next.owner_process_id != previous.owner_process_id ||
            next.orientation != previous.orientation)
            return false;
        // A refresh changes only brightness on the same scanout. Never
        // merge it with the guest frame whose sequence it reuses.
        if (next.panel_refresh || previous.panel_refresh)
            return next.panel_refresh && previous.panel_refresh &&
                   next.sequence == previous.sequence &&
                   next.host_surface == previous.host_surface;
        if (previous.sequence == 0 || next.sequence <= previous.sequence)
            return false;
        if (next.black_panel && previous.black_panel)
            return true;
        return next.nominal_period.count() > 0 &&
               next.nominal_period == previous.nominal_period &&
               next.backlight_level == previous.backlight_level;
    }

    constexpr auto presentation_flush_timeout = std::chrono::seconds { 5 };

} // namespace

struct SdlDisplay::Impl {
    struct PresentationSurfaceSlot {
        HostSurfaceKey key { };
        std::shared_ptr<HostSurface> surface;
        bool in_use { };
        bool held_by_last { };
    };

    struct CpuPresentationFrame {
        QueuedFrame frame;
        bool queued { };
        bool native_failed { };
        bool repainting { };
    };

    Impl(DisplayGeometry initial_geometry, DisplayGeometry initial_input_geometry)
        : geometry { initial_geometry }
        , guest_geometry { initial_geometry }
        , input_geometry { initial_input_geometry }
        , host_geometry { initial_input_geometry }
        , input { initial_input_geometry }
    {
        input.set_display_geometry(geometry);
        for (auto& slot : cpu_present_surfaces)
            slot.key = { sdl_presenter_surface_owner,
                next_sdl_presenter_surface.fetch_add(
                    1, std::memory_order_relaxed) };
        for (auto& slot : oriented_present_surfaces)
            slot.key = { sdl_presenter_surface_owner,
                next_sdl_presenter_surface.fetch_add(
                    1, std::memory_order_relaxed) };
    }

    DisplayGeometry geometry;
    DisplayGeometry guest_geometry;
    // The SDL toplevel follows the logical UI size. The guest scanout and
    // texture remain native-sized, allowing a Retina panel to render at 2x
    // while presenting at its logical half-size.
    DisplayGeometry input_geometry;
    DisplayGeometry host_geometry;
    DisplayOrientation orientation { DisplayOrientation::Portrait };
#if defined(ILEMU_HAS_SDL2)
    SDL_Window* window { };
#if defined(__ANDROID__)
    android_touch_timing::EventWatch android_touch_watch;
    std::uint64_t presentation_surface { android_surface.load() };

    bool surface_detached() const
    {
        const auto current = android_surface.load();
        return !current || current != presentation_surface;
    }
#endif
    SDL_Renderer* renderer { };
    SDL_Texture* texture { };
    SDL_Window* retired_window { };
    // SDL's X11 backend and the Vulkan/XCB stack share the host display
    // connection. Keep the scheduler's event pump and the CPU presenter from
    // allocating X11 resources concurrently.
    std::recursive_mutex sdl_mutex;
    bool vulkan_library_loaded { };
    bool vulkan_window { };
    std::atomic<bool> surface_created { };

    [[nodiscard]] static Uint32 window_flags(bool vulkan)
    {
        return SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
               (vulkan ? static_cast<Uint32>(SDL_WINDOW_VULKAN) : 0U);
    }

    [[nodiscard]] SDL_Window* create_window(bool vulkan) const
    {
        return SDL_CreateWindow("iLEmu", SDL_WINDOWPOS_CENTERED,
            SDL_WINDOWPOS_CENTERED, static_cast<int>(host_geometry.width),
            static_cast<int>(host_geometry.height), window_flags(vulkan));
    }

    [[nodiscard]] static SDL_Renderer* create_renderer(SDL_Window* target)
    {
        // SDL applies this hint when a texture is created. Linear filtering
        // removes nearest-neighbour stair stepping while retaining the host
        // renderer's accelerated path and software fallback.
        SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
        auto* result = SDL_CreateRenderer(target, -1, SDL_RENDERER_ACCELERATED);
        if (result == nullptr)
            result = SDL_CreateRenderer(target, -1, SDL_RENDERER_SOFTWARE);
        if (result != nullptr) {
            try {
                static_cast<void>(configure_renderer_coordinates(result));
            } catch (...) {
                SDL_DestroyRenderer(result);
                throw;
            }
        }
        return result;
    }

    void ensure_cpu_window()
    {
        std::lock_guard lock { sdl_mutex };
        if (window != nullptr && !vulkan_window)
            return;
#if defined(__ANDROID__)
        // Android's SDL backend permits one window. The presenter releases
        // its Vulkan surface before handing this window to the CPU path.
        if (window != nullptr) {
            SDL_DestroyWindow(window);
            window = nullptr;
            vulkan_window = false;
            surface_created = false;
        }
#endif
        auto* replacement = create_window(false);
        if (replacement == nullptr)
            return;
        auto* previous = window;
        window = replacement;
        vulkan_window = false;
        surface_created = false;
        if (previous != nullptr)
            SDL_DestroyWindow(previous);
    }

    void ensure_cpu_presenter()
    {
        std::lock_guard lock { sdl_mutex };
        if (renderer == nullptr) {
            // SDL renderers are thread-affine. The CPU presenter calls this
            // method from its worker, so create the renderer and texture there
            // rather than in the scheduler thread that owns the SDL event pump.
            if (window == nullptr || vulkan_window)
                ensure_cpu_window();
            renderer = create_renderer(window);
        }
        if (renderer == nullptr) {
            throw std::runtime_error { "SDL renderer creation failed: " +
                                       std::string { SDL_GetError() } };
        }
        if (texture != nullptr)
            return;
        texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888,
            SDL_TEXTUREACCESS_STREAMING, static_cast<int>(geometry.width),
            static_cast<int>(geometry.height));
        if (texture == nullptr) {
            throw std::runtime_error { "SDL texture creation failed: " +
                                       std::string { SDL_GetError() } };
        }
#if SDL_VERSION_ATLEAST(2, 0, 12)
        if (SDL_SetTextureScaleMode(texture, SDL_ScaleModeLinear) != 0) {
            throw std::runtime_error { "SDL texture scale mode failed: " +
                                       std::string { SDL_GetError() } };
        }
#endif
        if (SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE) != 0) {
            throw std::runtime_error { "SDL texture blend mode failed: " +
                                       std::string { SDL_GetError() } };
        }
    }

    // Wayland configures a toplevel's size asynchronously and does not
    // generally honor SDL_SetWindowSize after the initial configure. An
    // orientation change therefore needs a fresh toplevel so its initial
    // request carries the new aspect ratio. The native presenter is rebound by
    // the caller while the previous toplevel is still alive.
    bool recreate_wayland_window()
    {
        std::lock_guard lock { sdl_mutex };
        if (window == nullptr ||
            std::string_view { SDL_GetCurrentVideoDriver() != nullptr
                                   ? SDL_GetCurrentVideoDriver()
                                   : "" } != "wayland") {
            return false;
        }
        if (retired_window != nullptr) {
            SDL_DestroyWindow(retired_window);
            retired_window = nullptr;
        }
        auto* replacement = create_window(vulkan_window);
        if (replacement == nullptr)
            return false;

        SDL_Renderer* replacement_renderer = nullptr;
        if (!vulkan_window) {
            replacement_renderer = create_renderer(replacement);
            if (replacement_renderer == nullptr) {
                SDL_DestroyWindow(replacement);
                return false;
            }
        }

        auto* old_window = window;
        if (texture != nullptr)
            SDL_DestroyTexture(texture);
        if (renderer != nullptr)
            SDL_DestroyRenderer(renderer);
        window = replacement;
        renderer = replacement_renderer;
        texture = nullptr;
        surface_created = false;
        // Keep the old toplevel alive until the Vulkan backend has released its
        // surface. Wayland display queues may still contain protocol work for
        // the previous surface while the guest orientation transition is
        // handled.
        retired_window = old_window;
        if (!vulkan_window)
            ensure_cpu_presenter();
        return true;
    }

    void destroy_retired_window()
    {
        std::lock_guard lock { sdl_mutex };
        if (retired_window != nullptr) {
            SDL_DestroyWindow(retired_window);
            retired_window = nullptr;
        }
    }
#endif
#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
    const std::shared_ptr<NativeFrameSignal> frame_signal =
        std::make_shared<NativeFrameSignal>();
    std::mutex& frame_mutex { frame_signal->mutex };
    std::condition_variable& presentation_available { frame_signal->available };
    const HostSurfaceKey camera_input_key { sdl_presenter_surface_owner,
        next_sdl_presenter_surface.fetch_add(1, std::memory_order_relaxed) };
    const HostSurfaceKey camera_output_key { sdl_presenter_surface_owner,
        next_sdl_presenter_surface.fetch_add(1, std::memory_order_relaxed) };
#else
    std::mutex frame_mutex;
    std::condition_variable presentation_available;
#endif
    std::condition_variable presentation_space_available;
    std::condition_variable presentation_idle;
    std::condition_variable cpu_presentation_available;
    std::condition_variable cpu_presentation_idle;
    // Preserve ordering barriers until the shared budget is exhausted.
    DisplayOrientation admitted_orientation { DisplayOrientation::Portrait };
    std::deque<QueuedFrame> pending_frames;
    std::deque<QueuedFrame> pending_native_frames;
    std::deque<QueuedFrame> native_fallback_frames;
    bool native_fallback_active { };
    std::deque<CpuPresentationFrame> pending_cpu_frames;
    // SDL windows can lose their compositor back buffer while hidden or
    // covered. Retain the last host-ready frame so an expose/restore event can
    // repaint without waiting for the guest to submit another frame.
    std::optional<DisplayFrame> last_presented_frame;
    std::shared_ptr<HostGraphicsDevice> host_graphics;
    std::array<PresentationSurfaceSlot, presentation_surface_capacity>
        cpu_present_surfaces;
    std::array<PresentationSurfaceSlot, presentation_surface_capacity>
        oriented_present_surfaces;
    std::unique_ptr<CommandEncoder> orientation_encoder;
    std::thread presentation_thread;
    std::thread cpu_presentation_thread;
    std::atomic<std::uint64_t> presented_frames { };
    std::atomic<std::int64_t> measured_period_ns { };
    bool source_paced { }; // protected by frame_mutex
    std::size_t queued_frame_count { };
    bool presentation_stopping { };
    bool presentation_draining { };
    bool presentation_failed { };
    bool presentation_active { };
#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
    // Access under frame_mutex. The event pump keeps ownership while choosing
    // window changes, repaint work, and CPU fallback from the ordered queue.
    bool direct_native_admission_open { };
    bool native_presenter_warmed { };
#endif
    bool cpu_presentation_stopping { };
    bool cpu_presentation_active { };
    std::exception_ptr cpu_presentation_error;
    SdlInput input;
    bool running { true };

#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
    // Called under frame_mutex. Check SDL's queue without pumping it so input
    // and lifecycle events already waiting still go through the host thread.
    [[nodiscard]] bool can_admit_native_directly(const QueuedFrame& frame) const
    {
        if (!direct_native_admission_open || !native_presenter_warmed ||
            !pending_frames.empty() || !native_fallback_frames.empty() ||
            (pending_native_frames.empty() &&
                queued_frame_count >= presentation_queue_capacity) ||
            (!pending_native_frames.empty() &&
                !supersedes(frame, pending_native_frames.back())) ||
            cpu_presentation_active || native_fallback_active ||
            !pending_cpu_frames.empty() ||
            frame.panel_refresh || !frame.host_surface || !frame.presentation_lease ||
            frame.nominal_period <= std::chrono::nanoseconds::zero() ||
            frame.orientation != orientation ||
            SDL_HasEvents(SDL_QUIT, SDL_FINGERMOTION) != SDL_FALSE) {
            return false;
        }
        const auto writer = frame.host_surface->writer();
        return !writer || writer->succeeded();
    }
#endif

    template <std::size_t N>
    static void set_surface_in_use_locked(
        std::array<PresentationSurfaceSlot, N>& slots,
        const std::shared_ptr<HostSurface>& surface, bool in_use)
    {
        if (!surface)
            return;
        for (auto& slot : slots) {
            if (slot.surface == surface) {
                slot.in_use = in_use;
                return;
            }
        }
    }

    template <std::size_t N>
    static void set_surface_held_locked(
        std::array<PresentationSurfaceSlot, N>& slots,
        const std::shared_ptr<HostSurface>& surface, bool held)
    {
        if (!surface)
            return;
        for (auto& slot : slots) {
            if (slot.surface == surface) {
                slot.held_by_last = held;
                return;
            }
        }
    }

    void set_frame_surface_in_use_locked(const DisplayFrame& frame, bool in_use)
    {
        set_surface_in_use_locked(
            cpu_present_surfaces, frame.host_surface, in_use);
        set_surface_in_use_locked(
            cpu_present_surfaces, frame.presentation_staging_surface, in_use);
        set_surface_in_use_locked(
            oriented_present_surfaces, frame.host_surface, in_use);
        set_surface_in_use_locked(oriented_present_surfaces,
            frame.presentation_staging_surface, in_use);
    }

    void set_frame_surface_held_locked(const DisplayFrame& frame, bool held)
    {
        set_surface_held_locked(cpu_present_surfaces, frame.host_surface, held);
        set_surface_held_locked(
            cpu_present_surfaces, frame.presentation_staging_surface, held);
        set_surface_held_locked(
            oriented_present_surfaces, frame.host_surface, held);
        set_surface_held_locked(oriented_present_surfaces,
            frame.presentation_staging_surface, held);
    }

    // The worker owns frame until after unlocking. Give it the displaced
    // repaint entry so leases and producer deleters can call back into SDL.
    void set_last_presented_frame_locked(DisplayFrame& frame)
    {
        if (last_presented_frame)
            set_frame_surface_held_locked(*last_presented_frame, false);
        else
            last_presented_frame.emplace();
        std::swap(*last_presented_frame, frame);
        set_frame_surface_held_locked(*last_presented_frame, true);
    }

    void release_frame_surface_in_use_locked(const DisplayFrame& frame)
    {
        set_frame_surface_in_use_locked(frame, false);
    }

    // Reuse a queued lease credit without disturbing an active worker,
    // the frame crossing poll_events(), or an ordered native failure recovery.
    bool evict_pending_frame_locked(std::optional<QueuedFrame>& retired)
    {
        if (!pending_frames.empty()) {
            retired.emplace(std::move(pending_frames.front()));
            pending_frames.pop_front();
            return true;
        }
        if (!pending_native_frames.empty()) {
            release_frame_surface_in_use_locked(pending_native_frames.front());
            retired.emplace(std::move(pending_native_frames.front()));
            pending_native_frames.pop_front();
            presentation_idle.notify_all();
            return true;
        }
        const auto cpu = std::find_if(pending_cpu_frames.begin(),
            pending_cpu_frames.end(), [](const CpuPresentationFrame& entry) {
                return entry.queued && !entry.native_failed;
            });
        if (cpu == pending_cpu_frames.end())
            return false;
        release_frame_surface_in_use_locked(cpu->frame);
        retired.emplace(std::move(cpu->frame));
        pending_cpu_frames.erase(cpu);
        cpu_presentation_idle.notify_all();
        return true;
    }

    void release_queued_frame(const DisplayFrame* frame = nullptr)
    {
        std::uint64_t depth { };
        {
            std::lock_guard lock { frame_mutex };
            if (frame != nullptr)
                release_frame_surface_in_use_locked(*frame);
            if (queued_frame_count == 0)
                return;
            --queued_frame_count;
            depth = queued_frame_count;
        }
        presentation_space_available.notify_all();
        presentation_idle.notify_all();
        performance_counters().record_display_queue_depth(depth);
    }

    void fail_presentation_locked()
    {
        presentation_failed = true;
        presentation_stopping = true;
        cpu_presentation_stopping = true;
        running = false;
        presentation_available.notify_all();
        cpu_presentation_available.notify_all();
        presentation_idle.notify_all();
        cpu_presentation_idle.notify_all();
        presentation_space_available.notify_all();
    }

    // Swap whole queues on shutdown, including uncredited repaints. The
    // caller constructs this before taking frame_mutex and retires it after.
    struct RetiredFrames {
        std::array<std::shared_ptr<HostSurface>, 2 * presentation_surface_capacity> surfaces;
        std::deque<QueuedFrame> pending, native, fallback;
        std::deque<CpuPresentationFrame> cpu;
        std::optional<DisplayFrame> last;
    };

    void abandon_queued_frames_locked(RetiredFrames& retired)
    {
        admitted_orientation = orientation;
        retired.pending.swap(pending_frames);
        retired.native.swap(pending_native_frames);
        retired.fallback.swap(native_fallback_frames);
        native_fallback_active = false;
        retired.cpu.swap(pending_cpu_frames);
        queued_frame_count = 0;
        if (last_presented_frame)
            set_frame_surface_held_locked(*last_presented_frame, false);
        retired.last.swap(last_presented_frame);
        auto output = retired.surfaces.begin();
        for (auto* pool : { &cpu_present_surfaces, &oriented_present_surfaces }) {
            for (auto& slot : *pool) {
                slot.in_use = false;
                slot.held_by_last = false;
                *output++ = std::move(slot.surface);
            }
        }
    }

    void update_orientation(DisplayOrientation next_orientation)
    {
        if (orientation == next_orientation)
            return;
#if defined(ILEMU_HAS_SDL2)
        if (!flush_cpu_presenter())
            return;
#endif
        orientation = next_orientation;
        geometry = is_landscape(orientation)
                       ? DisplayGeometry { guest_geometry.height,
                             guest_geometry.width }
                       : guest_geometry;
        host_geometry = is_landscape(orientation)
                            ? DisplayGeometry { input_geometry.height,
                                  input_geometry.width }
                            : input_geometry;
        input.set_display_geometry(geometry);
        input.set_orientation(orientation);
#if defined(ILEMU_HAS_SDL2)
        if (window != nullptr) {
            const auto native_presentation = presentation_thread.joinable();
            if (native_presentation)
                stop_native_presenter();
            if (recreate_wayland_window()) {
                if (native_presentation) {
                    static_cast<void>(
                        host_graphics->refresh_presentation_surface());
                    start_native_presenter();
                }
                destroy_retired_window();
            } else {
                {
                    std::lock_guard lock { sdl_mutex };
                    SDL_SetWindowSize(window,
                        static_cast<int>(host_geometry.width),
                        static_cast<int>(host_geometry.height));
                }
                if (native_presentation)
                    start_native_presenter();
            }
        }
        if (texture != nullptr) {
            std::lock_guard lock { sdl_mutex };
            SDL_DestroyTexture(texture);
            texture = nullptr;
        }
#endif
    }

    bool stage_cpu_frame_for_native_present(DisplayFrame& frame)
    {
        if (frame.host_surface || !host_graphics ||
            !host_graphics->native_presentation_available()) {
            return frame.host_surface != nullptr;
        }
        const auto expected =
            static_cast<std::size_t>(frame.width) * frame.height;
        if (frame.pixel_span().size() != expected && frame.read_pixels)
            frame.pixels = frame.read_pixels();
        if (frame.pixel_span().size() != expected)
            return false;
        const auto descriptor =
            HostSurfaceDescriptor { frame.width, frame.height,
                frame.width * static_cast<std::uint32_t>(sizeof(std::uint32_t)),
                0U, PerfSurfaceKind::Scanout };
        auto graphics = host_graphics;
        std::size_t slot_index { };
        std::shared_ptr<HostSurface> reusable_surface;
        HostSurfaceKey slot_key { };
        {
            std::lock_guard lock { frame_mutex };
            bool found_slot { };
            for (std::size_t index = 0; index < cpu_present_surfaces.size();
                ++index) {
                auto& candidate = cpu_present_surfaces[index];
                if (!candidate.in_use && !candidate.held_by_last) {
                    slot_index = index;
                    slot_key = candidate.key;
                    reusable_surface = candidate.surface;
                    candidate.in_use = true;
                    found_slot = true;
                    break;
                }
            }
            if (!found_slot)
                return false;
        }

        std::shared_ptr<HostSurface> staged_surface;
        try {
            if (!reusable_surface ||
                reusable_surface->descriptor().width != descriptor.width ||
                reusable_surface->descriptor().height != descriptor.height ||
                reusable_surface->descriptor().bytes_per_row !=
                    descriptor.bytes_per_row) {
                staged_surface = graphics->create_surface(
                    slot_key, descriptor, frame.pixel_span());
            } else {
                reusable_surface->replace_cpu(frame.pixel_span());
                staged_surface = reusable_surface;
            }
        } catch (...) {
            std::lock_guard lock { frame_mutex };
            cpu_present_surfaces[slot_index].in_use = false;
            throw;
        }

        {
            std::lock_guard lock { frame_mutex };
            auto& slot = cpu_present_surfaces[slot_index];
            slot.surface = staged_surface;
            if (slot.surface == nullptr) {
                slot.in_use = false;
                return false;
            }
            staged_surface = slot.surface;
        }
        frame.host_surface = staged_surface;
        frame.presentation_staging_surface = staged_surface;
        frame.presentation_lease =
            make_host_surface_presentation_lease(staged_surface);
        frame.presentation_staging_lease = frame.presentation_lease;
        return frame.host_surface != nullptr;
    }

    bool stage_panel_frame_for_native_present(
        DisplayFrame& frame, DisplayOrientation requested_orientation)
    {
        if (!frame.host_surface || !host_graphics || !orientation_encoder ||
            !host_graphics->native_presentation_available() ||
            (requested_orientation == DisplayOrientation::Portrait &&
                frame.backlight_level == 255U)) {
            return false;
        }
        const auto source = frame.host_surface;
        const auto source_descriptor = source->descriptor();
        if (source_descriptor.width != frame.width ||
            source_descriptor.height != frame.height) {
            return false;
        }
        const auto output_geometry =
            is_landscape(requested_orientation)
                ? DisplayGeometry { frame.height, frame.width }
                : DisplayGeometry { frame.width, frame.height };
        const auto descriptor = HostSurfaceDescriptor { output_geometry.width,
            output_geometry.height,
            output_geometry.width *
                static_cast<std::uint32_t>(sizeof(std::uint32_t)),
            source_descriptor.pixel_format, PerfSurfaceKind::Scanout };
        std::size_t slot_index { };
        HostSurfaceKey slot_key { };
        std::shared_ptr<HostSurface> oriented_surface;
        {
            std::lock_guard lock { frame_mutex };
            PresentationSurfaceSlot* slot { };
            for (std::size_t index = 0;
                index < oriented_present_surfaces.size(); ++index) {
                auto& candidate = oriented_present_surfaces[index];
                if (!candidate.in_use && !candidate.held_by_last) {
                    slot_index = index;
                    slot_key = candidate.key;
                    slot = &candidate;
                    break;
                }
            }
            if (slot == nullptr)
                return false;
            slot->in_use = true;
            oriented_surface = slot->surface;
        }

        const auto surface_matches =
            oriented_surface &&
            oriented_surface->descriptor().width == descriptor.width &&
            oriented_surface->descriptor().height == descriptor.height &&
            oriented_surface->descriptor().bytes_per_row ==
                descriptor.bytes_per_row &&
            oriented_surface->descriptor().pixel_format ==
                descriptor.pixel_format;
        if (!surface_matches) {
            try {
                oriented_surface =
                    host_graphics->create_surface(slot_key, descriptor);
            } catch (...) {
                std::lock_guard lock { frame_mutex };
                oriented_present_surfaces[slot_index].in_use = false;
                throw;
            }
        }
        std::shared_ptr<HostSurface> retired_surface;
        {
            std::lock_guard lock { frame_mutex };
            auto& slot = oriented_present_surfaces[slot_index];
            if (!slot.in_use) {
                return false;
            }
            retired_surface = std::exchange(slot.surface, oriented_surface);
            if (slot.surface == nullptr) {
                slot.in_use = false;
                return false;
            }
            oriented_surface = slot.surface;
        }

        if (!oriented_surface) {
            return false;
        }

        HostRotation rotation = HostRotation::Identity;
        switch (requested_orientation) {
        case DisplayOrientation::Portrait:
            break;
        case DisplayOrientation::PortraitUpsideDown:
            rotation = HostRotation::Rotate180;
            break;
        case DisplayOrientation::LandscapeLeft:
            rotation = HostRotation::Clockwise90;
            break;
        case DisplayOrientation::LandscapeRight:
            rotation = HostRotation::Clockwise270;
            break;
        }
        const HostRectangle source_rectangle { 0, 0, frame.width, frame.height };
        const HostRectangle destination_rectangle { 0, 0,
            output_geometry.width, output_geometry.height };
        // Fading the rotated image in over opaque black gives the same RGBA
        // as overlaying black afterwards. A clear and one rectangular draw
        // avoid the two ordered-quad stencil operations.
        const bool dim = frame.backlight_level != 255U;
        if ((dim && !orientation_encoder->fill(
                        oriented_surface, destination_rectangle, 0xff000000U)) ||
            !orientation_encoder->copy(source, oriented_surface, source_rectangle,
                destination_rectangle,
                dim ? HostCompositeMode::ConstantAlphaCrossfade : HostCompositeMode::Copy,
                frame.backlight_level, HostFilter::Nearest, rotation) ||
            !orientation_encoder->submit(PerfSubmitReason::Presentation)) {
            std::lock_guard lock { frame_mutex };
            set_surface_in_use_locked(
                oriented_present_surfaces, oriented_surface, false);
            return false;
        }

        auto graphics = host_graphics;
        auto oriented = oriented_surface;
        frame.presentation_staging_surface = source;
        frame.presentation_staging_lease = frame.presentation_lease;
        frame.width = output_geometry.width;
        frame.height = output_geometry.height;
        frame.pixels.clear();
        frame.shared_pixels.reset();
        frame.host_surface = oriented;
        frame.presentation_lease =
            make_host_surface_presentation_lease(oriented);
        frame.read_pixels = [graphics = std::move(graphics),
                                oriented = std::move(oriented)] {
            if (!graphics->map_cpu(
                    *oriented, true, PerfCpuMapReason::DeferredDisplayRead)) {
                return std::vector<std::uint32_t> { };
            }
            auto mapping =
                oriented->map_cpu(false, PerfCpuMapReason::DeferredDisplayRead);
            return mapping.frame().pixels;
        };
        frame.orientation = DisplayOrientation::Portrait;
        frame.backlight_level = 255U;
        return true;
    }

    // Native staging can allocate/replace a scanout surface and can perform a
    // CPU rotation when a Guest frame has no host surface. Keep both operations
    // on the native presenter worker; poll_events() remains an input and queue
    // pump on the Guest scheduler thread.
    bool prepare_native_frame(DisplayFrame& frame)
    {
        if (auto* panel = dynamic_cast<PanelPresenter*>(host_graphics.get());
            panel && panel->supports_panel_draw())
            return stage_cpu_frame_for_native_present(frame);
        const auto requested_orientation = frame.orientation;
        if (frame.host_surface &&
            (requested_orientation != DisplayOrientation::Portrait ||
                frame.backlight_level != 255U)) {
            if (!stage_panel_frame_for_native_present(frame, requested_orientation))
                return false;
        } else if (requested_orientation != DisplayOrientation::Portrait) {
            const auto raw_geometry = DisplayGeometry { frame.width, frame.height };
            const auto expected = raw_geometry.pixel_count();
            if (frame.pixel_span().size() != expected && frame.read_pixels)
                frame.pixels = frame.read_pixels();
            auto oriented = orient_display_pixels(
                raw_geometry, frame.pixel_span(), requested_orientation);
            if (oriented.empty())
                return false;
            frame.pixels = std::move(oriented);
            if (is_landscape(requested_orientation))
                std::swap(frame.width, frame.height);
            frame.orientation = DisplayOrientation::Portrait;
        }
        if (!stage_cpu_frame_for_native_present(frame))
            return false;
        if (frame.backlight_level != 255U)
            return stage_panel_frame_for_native_present(
                frame, DisplayOrientation::Portrait);
        return true;
    }

#if defined(ILEMU_HAS_SDL2)
    bool present_cpu_frame(DisplayFrame& frame)
    {
#if defined(__ANDROID__)
        if (!android_surface.load())
            return true; // Preserve the frame in the redraw cache.
#endif
        auto& performance = performance_counters();
        const auto telemetry_enabled = performance.enabled();
        if (frame.host_surface) {
            if (const auto gles_renderer =
                    std::dynamic_pointer_cast<GlesRenderer>(host_graphics)) {
                performance.record_fallback(gles_renderer->failure_reason());
            }
        }
        const auto expected =
            static_cast<std::size_t>(frame.width) * frame.height;
        if (frame.pixel_span().size() != expected && frame.read_pixels)
            frame.pixels = frame.read_pixels();
        if (frame.pixel_span().size() != expected)
            return false;

        std::lock_guard lock { sdl_mutex };
        ensure_cpu_presenter();
        if (telemetry_enabled)
            performance.record_diagnostic_frame_content((frame.panel_refresh ? 0U : frame.sequence),
                frame.owner_process_id, frame.submitted_at, frame.width,
                frame.height, frame.pixel_span());
        if (SDL_UpdateTexture(texture, nullptr, frame.pixel_span().data(),
                static_cast<int>(frame.width * sizeof(std::uint32_t))) != 0) {
            throw std::runtime_error { "SDL texture upload failed: " +
                                       std::string { SDL_GetError() } };
        }
        const auto viewport =
            fit_display_viewport({ frame.width, frame.height },
                configure_renderer_coordinates(renderer));
        const SDL_Rect destination { viewport.x, viewport.y,
            static_cast<int>(viewport.width),
            static_cast<int>(viewport.height) };
        SDL_SetRenderDrawColor(renderer, 0U, 0U, 0U, 255U);
        SDL_RenderClear(renderer);
        SDL_SetTextureColorMod(texture, frame.backlight_level,
            frame.backlight_level, frame.backlight_level);
        SDL_RenderCopy(renderer, texture, nullptr, &destination);
        SDL_RenderPresent(renderer);
        return true;
    }

    bool queue_cpu_frame(
        QueuedFrame frame, bool queued, bool native_failed, bool repainting)
    {
        {
            std::lock_guard lock { frame_mutex };
            if (cpu_presentation_stopping || presentation_failed || !running) {
                if (queued) {
                    release_frame_surface_in_use_locked(frame);
                    if (queued_frame_count != 0)
                        --queued_frame_count;
                }
                return false;
            }
            if (repainting) {
                // Repaint requests carry no Guest queue lease. Keep at most one
                // pending repaint so window expose storms cannot create an
                // unbounded software-present backlog behind a slow compositor.
                for (auto iterator = pending_cpu_frames.rbegin();
                    iterator != pending_cpu_frames.rend(); ++iterator) {
                    if (iterator->repainting) {
                        std::swap(iterator->frame, frame);
                        return true;
                    }
                }
            }
            if (queued && !native_failed && !pending_cpu_frames.empty()) {
                auto& tail = pending_cpu_frames.back();
                if (tail.queued && !tail.native_failed &&
                    supersedes(frame, tail.frame)) {
                    release_frame_surface_in_use_locked(tail.frame);
                    std::swap(tail.frame, frame);
                    --queued_frame_count;
                    performance_counters().record_display_queue_depth(
                        queued_frame_count);
                    performance_counters().record_display_mailbox_coalesced();
                    return true;
                }
            }
            pending_cpu_frames.emplace_back(
                std::move(frame), queued, native_failed, repainting);
        }
        cpu_presentation_available.notify_one();
        return true;
    }

    void start_cpu_presenter()
    {
        {
            std::lock_guard lock { frame_mutex };
            if (cpu_presentation_thread.joinable() || presentation_failed ||
                !running)
                return;
            cpu_presentation_stopping = false;
            cpu_presentation_error = { };
        }
        cpu_presentation_thread = std::thread([this] {
#if defined(__linux__) || defined(__ANDROID__)
            pthread_setname_np(pthread_self(), "ilemu-sdl-cpu");
#endif
            while (true) {
                std::optional<CpuPresentationFrame> active;
                std::unique_lock lock { frame_mutex };
                cpu_presentation_available.wait(lock, [this] {
                    return cpu_presentation_stopping ||
                           !pending_cpu_frames.empty();
                });
                if (cpu_presentation_stopping)
                    return;
                auto& pending = active.emplace(std::move(pending_cpu_frames.front()));
                pending_cpu_frames.pop_front();
                cpu_presentation_active = true;
                lock.unlock();
                bool presented { };
                std::exception_ptr error;
                try {
                    presented = present_cpu_frame(pending.frame);
                } catch (...) {
                    error = std::current_exception();
                }
                lock.lock();
                cpu_presentation_active = false;
                std::uint64_t depth { };
                const auto frame_sequence =
                    pending.frame.panel_refresh ? 0U : pending.frame.sequence;
                const auto frame_submitted_at = pending.frame.submitted_at;
                if (pending.queued) {
                    release_frame_surface_in_use_locked(pending.frame);
                    if (queued_frame_count != 0) {
                        --queued_frame_count;
                        depth = queued_frame_count;
                    }
                }
                if (presented) {
                    // The queued frame is no longer needed after a successful
                    // CPU present. Move it into the repaint cache instead of
                    // copying its pixel vector while holding frame_mutex; Guest
                    // admission can then continue independently of this
                    // bookkeeping.
                    set_last_presented_frame_locked(pending.frame);
                    presented_frames.fetch_add(1, std::memory_order_release);
                    performance_counters().record_cpu_present_fallback(
                        frame_sequence, frame_submitted_at);
                } else {
                    if (error)
                        cpu_presentation_error = error;
                    else {
                        cpu_presentation_error =
                            std::make_exception_ptr(std::runtime_error {
                                "SDL CPU presentation failed" });
                    }
                    fail_presentation_locked();
                }
                if (pending.native_failed)
                    native_fallback_active = false;
                cpu_presentation_idle.notify_all();
                if (depth != 0 || queued_frame_count == 0)
                    presentation_space_available.notify_all();
                presentation_available.notify_all();
            }
        });
    }

    bool flush_cpu_presenter()
    {
        std::unique_lock lock { frame_mutex };
        if (!cpu_presentation_thread.joinable())
            return true;
        if (cpu_presentation_idle.wait_until(lock,
                std::chrono::steady_clock::now() + presentation_flush_timeout,
                [this] {
                    return presentation_failed ||
                           (pending_cpu_frames.empty() &&
                               !cpu_presentation_active);
                })) {
            return !cpu_presentation_error && !presentation_failed;
        }
        fail_presentation_locked();
        return false;
    }

    void stop_cpu_presenter()
    {
        if (!cpu_presentation_thread.joinable())
            return;
        {
            std::lock_guard lock { frame_mutex };
            cpu_presentation_stopping = true;
        }
        cpu_presentation_available.notify_all();
        cpu_presentation_thread.join();
        {
            std::lock_guard lock { frame_mutex };
            cpu_presentation_stopping = false;
            cpu_presentation_active = false;
        }
    }
#endif

    HostGraphicsDevice::PresentResult present_native_frame(
        const std::shared_ptr<HostGraphicsDevice>& graphics,
        const QueuedFrame& frame, const std::shared_ptr<HostSurface>& scanout,
        std::chrono::steady_clock::time_point* submitted_at)
    {
        const auto deadline =
            std::chrono::steady_clock::now() + presentation_flush_timeout;
        auto& performance = performance_counters();
        while (true) {
#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
            if (surface_detached())
                return HostGraphicsDevice::PresentResult::Skipped;
#endif
            performance.record_native_present_attempt();
            const auto started = std::chrono::steady_clock::now();
            auto* panel = dynamic_cast<PanelPresenter*>(graphics.get());
            const auto result =
                panel ? panel->present_panel(scanout, frame.nominal_period,
                            frame.orientation, frame.backlight_level,
                            submitted_at)
                      : graphics->present(scanout, frame.nominal_period);
#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
            if (surface_detached())
                return HostGraphicsDevice::PresentResult::Skipped;
#endif
            if (result != HostGraphicsDevice::PresentResult::Skipped)
                return result;
            performance.record_native_present_skipped();
            std::unique_lock lock { frame_mutex };
            // A timeout has not acquired an image. Retire this lease if the
            // next live frame can replace it, otherwise pace immediate skips.
            const auto stale = [&] {
                return !pending_native_frames.empty() &&
                       supersedes(pending_native_frames.front(), frame);
            };
            presentation_available.wait_until(
                lock, started + std::chrono::milliseconds { 4 }, [&] {
                    return presentation_stopping || !running ||
                           presentation_failed || stale();
                });
            if (stale())
                return HostGraphicsDevice::PresentResult::Skipped;
            if (presentation_stopping || !running || presentation_failed ||
                std::chrono::steady_clock::now() >= deadline)
                return HostGraphicsDevice::PresentResult::Failed;
        }
    }

    void start_native_presenter()
    {
        std::chrono::nanoseconds display_period { };
#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
        // Sample on the SDL owner at surface startup. The guest cadence
        // can be faster than the panel, especially during catch-up.
        {
            std::lock_guard lock { sdl_mutex };
            SDL_DisplayMode mode { };
            const int display = window ? SDL_GetWindowDisplayIndex(window) : -1;
            if (display >= 0 && SDL_GetCurrentDisplayMode(display, &mode) == 0 &&
                mode.refresh_rate >= 30) {
                display_period = std::chrono::nanoseconds(1'000'000'000) /
                                 mode.refresh_rate;
            }
        }
#endif
        {
            std::lock_guard lock { frame_mutex };
            if (presentation_thread.joinable() || presentation_failed || !running)
                return;
            presentation_stopping = false;
        }
        presentation_thread = std::thread([this, display_period] {
#if defined(__linux__) || defined(__ANDROID__)
            pthread_setname_np(pthread_self(), "ilemu-present");
            ilemu::prefer_android_fast_cores();
#endif
#if defined(__ANDROID__)
            using Clock = std::chrono::steady_clock;
            Clock::time_point next_dequeue { };
            std::chrono::nanoseconds paced_period { }, paced_nominal { };
            const auto panel_interval = [&](std::chrono::nanoseconds nominal) {
                const auto measured = measured_period_ns.load(std::memory_order_acquire);
                return measured > 0 ? std::chrono::nanoseconds { measured } :
                    display_period.count() ? display_period : nominal;
            };
#else
            static_cast<void>(display_period);
#endif
#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
            CameraPresenter camera { frame_signal, camera_input_key,
                camera_output_key };
#endif
            while (true) {
                std::optional<QueuedFrame> active;
                std::unique_lock lock { frame_mutex };
                presentation_available.wait(lock, [this] {
                    if (presentation_stopping)
                        return true;
                    if (!native_fallback_frames.empty() ||
                        native_fallback_active)
                        return false;
#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
                    // Guest transitions always win. A camera exposure may only
                    // refresh a previously displayed, still leased video plane.
                    if (!presentation_draining && !queued_frame_count &&
                        frame_signal->pending && last_presented_frame &&
                        last_presented_frame->presentation_lease &&
                        last_presented_frame->presentation_lease->camera)
                        return true;
#endif
                    return !pending_native_frames.empty();
                });
                if (presentation_stopping)
                    return;
#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
                if (pending_native_frames.empty()) {
                    pending_native_frames.emplace_back(*last_presented_frame);
                    auto& refresh = pending_native_frames.back();
                    refresh.panel_refresh = true;
                    refresh.submitted_at = { };
                    refresh.native_queued_at = { };
                    ++queued_frame_count;
                }
#endif
#if defined(__ANDROID__)
                // Keep the guest's nominal stream identity separate from the
                // live panel interval. Retarget an armed slot on clock changes.
                if (paced_period.count() > 0) {
                    const auto interval = panel_interval(paced_nominal);
                    if (interval != paced_period) {
                        next_dequeue += (interval - interval / 6) -
                            (paced_period - paced_period / 6);
                        paced_period = interval;
                    }
                }
                // Only a lone live tail can still be superseded. wait_until
                // releases frame_mutex and admission may even remove the tail
                // for event processing. Never retain a reference across it.
                const auto pace_live_tail = [&] {
                    // When the guest already tracks panel VSync, let FIFO
                    // provide backpressure. A second software wait can drop
                    // a ready frame as soon as the following one arrives.
                    if (source_paced || pending_native_frames.size() != 1 ||
                        queued_frame_count != 1 || presentation_stopping ||
                        presentation_draining ||
                        native_fallback_active || !native_fallback_frames.empty())
                        return false;
                    const auto& tail = pending_native_frames.front();
                    return !tail.ordering_barrier && !tail.panel_refresh &&
                           !tail.black_panel && tail.backlight_level != 0 &&
                           tail.sequence != 0 &&
                           tail.nominal_period == paced_nominal &&
                           panel_interval(paced_nominal) == paced_period;
                };
                if (paced_period.count() > 0 && pace_live_tail() &&
                    Clock::now() < next_dequeue) {
                    presentation_available.wait_until(lock, next_dequeue,
                        [&] { return !pace_live_tail(); });
                    continue;
                }
                Clock::time_point submitted_at { };
                auto* submission_time = &submitted_at;
#else
                std::chrono::steady_clock::time_point* submission_time = nullptr;
#endif
                auto& frame = active.emplace(std::move(pending_native_frames.front()));
                pending_native_frames.pop_front();
                presentation_active = true;
                auto graphics = host_graphics;
                lock.unlock();
                auto& performance = performance_counters();
                const auto telemetry_enabled = performance.enabled();
                const auto native_dequeued_at =
                    telemetry_enabled
                        ? std::chrono::steady_clock::now()
                        : std::chrono::steady_clock::time_point { };
                if (telemetry_enabled) {
                    performance.record_diagnostic_native_dequeue(
                        (frame.panel_refresh ? 0U : frame.sequence), native_dequeued_at);
                }
                if (telemetry_enabled &&
                    frame.native_queued_at !=
                        std::chrono::steady_clock::time_point { }) {
                    const auto residence =
                        native_dequeued_at - frame.native_queued_at;
                    performance.record_latency(PerfLatencyKind::NativeMailbox,
                        static_cast<std::uint64_t>(std::chrono::duration_cast<
                            std::chrono::nanoseconds>(residence)
                                .count()));
                }
                bool prepared { };
                std::shared_ptr<HostSurface> live;
                try {
                    prepared = prepare_native_frame(frame);
#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
                    if (prepared && graphics)
                        live = camera.compose(*graphics, frame);
#endif
                } catch (...) {
                    // Native staging failures retain the original frame for the
                    // ordered SDL fallback below. The existing fallback path
                    // owns the error boundary and preserves sequence order.
                    prepared = false;
                }
                const auto result =
                    prepared && graphics && frame.host_surface
                        ? present_native_frame(graphics, frame,
                              live ? live : frame.host_surface, submission_time)
                        : HostGraphicsDevice::PresentResult::Failed;
                if (result == HostGraphicsDevice::PresentResult::Queued) {
                    presented_frames.fetch_add(1, std::memory_order_release);
                    performance.record_native_present(
                        (frame.panel_refresh ? 0U : frame.sequence), frame.submitted_at);
                } else {
                    if (result == HostGraphicsDevice::PresentResult::Skipped)
                        performance.record_native_present_mailbox_coalesced();
                    else
                        performance.record_native_present_failure();
                }
                std::uint64_t released_depth { };
                lock.lock();
                presentation_active = false;
#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
                const auto period = frame.nominal_period;
                if (result == HostGraphicsDevice::PresentResult::Queued &&
                    submitted_at != Clock::time_point { } &&
                    period.count() > 0 &&
                    period <= std::chrono::milliseconds(34) &&
                    !frame.panel_refresh && !frame.black_panel &&
                    frame.backlight_level != 0 && frame.sequence != 0) {
                    const auto interval = panel_interval(period);
                    // Advance an absolute cadence, never sleep a full period
                    // after present returns. Start 1/6 refresh early for
                    // wakeup, acquire and recording. Rebase on an unpaced
                    // transition or a stall instead of banking future slots
                    // or spending missed slots on a catch-up burst.
                    if (paced_nominal == period && paced_period.count() > 0 &&
                        submitted_at >= next_dequeue &&
                        submitted_at - next_dequeue <= interval / 2) {
                        next_dequeue += interval;
                    } else {
                        next_dequeue = submitted_at + interval - interval / 6;
                    }
                    paced_period = interval;
                    paced_nominal = period;
                } else if (result != HostGraphicsDevice::PresentResult::Skipped) {
                    paced_period = { };
                }
                native_presenter_warmed =
                    result != HostGraphicsDevice::PresentResult::Failed;
#endif
                if (result != HostGraphicsDevice::PresentResult::Failed) {
                    release_frame_surface_in_use_locked(frame);
                    if (result == HostGraphicsDevice::PresentResult::Queued
#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
                        || surface_detached()
#endif
                    )
                        set_last_presented_frame_locked(frame);
                    if (queued_frame_count != 0) {
                        --queued_frame_count;
                        released_depth = queued_frame_count;
                    }
                } else {
                    native_fallback_frames.push_back(std::move(frame));
                    // A failed native frame is an ordering barrier. Present
                    // every frame already behind it through SDL as well, so a
                    // newer native frame cannot become visible before the
                    // failed frame is recovered.
                    while (!pending_native_frames.empty()) {
                        native_fallback_frames.push_back(
                            std::move(pending_native_frames.front()));
                        pending_native_frames.pop_front();
                    }
                }
                presentation_idle.notify_all();
                if (released_depth != 0 || queued_frame_count == 0)
                    presentation_space_available.notify_all();
                const bool record_depth = released_depth != 0 || queued_frame_count == 0;
                lock.unlock();
                if (record_depth)
                    performance.record_display_queue_depth(released_depth);
            }
        });
    }

    void stop_native_presenter()
    {
#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
        {
            std::lock_guard lock { frame_mutex };
            direct_native_admission_open = false;
        }
#endif
        static_cast<void>(flush_native_presenter());
        {
            std::lock_guard lock { frame_mutex };
            presentation_stopping = true;
        }
        presentation_available.notify_all();
        if (presentation_thread.joinable())
            presentation_thread.join();
        {
            std::lock_guard lock { frame_mutex };
            presentation_stopping = false;
            presentation_active = false;
#if defined(__ANDROID__) && defined(ILEMU_HAS_SDL2)
            native_presenter_warmed = false;
#endif
        }
    }

    bool flush_native_presenter()
    {
        std::unique_lock lock { frame_mutex };
        if (!presentation_thread.joinable())
            return true;
        presentation_draining = true;
        presentation_available.notify_one();
        const bool drained = presentation_idle.wait_until(lock,
            std::chrono::steady_clock::now() + presentation_flush_timeout,
            [this] {
                return presentation_failed ||
                       (pending_native_frames.empty() && !presentation_active);
            });
        presentation_draining = false;
        if (drained)
            return !presentation_failed;
        fail_presentation_locked();
        presentation_available.notify_all();
        return false;
    }

    [[nodiscard]] bool transition_to_cpu_presentation()
    {
#if defined(ILEMU_HAS_SDL2)
        {
            std::lock_guard lock { sdl_mutex };
            if (window != nullptr && !vulkan_window)
                return true;
        }
        stop_native_presenter();
        std::shared_ptr<HostGraphicsDevice> graphics;
        {
            std::lock_guard lock { frame_mutex };
            graphics = host_graphics;
        }
        if (!graphics || !graphics->release_presentation_surface())
            return false;
        surface_created.store(false, std::memory_order_release);
        ensure_cpu_window();
        std::lock_guard lock { sdl_mutex };
        return window != nullptr && !vulkan_window;
#else
        return false;
#endif
    }
};

bool SdlDisplay::available()
{
#if defined(ILEMU_HAS_SDL2)
    return true;
#else
    return false;
#endif
}

SdlDisplay::SdlDisplay(
    DisplayGeometry frame_geometry, DisplayGeometry input_geometry)
    : impl_ { std::make_unique<Impl>(
          frame_geometry.valid() ? frame_geometry : default_display_geometry,
          input_geometry.valid() ? input_geometry : default_display_geometry) }
{
#if defined(ILEMU_HAS_SDL2)
    configure_sdl_dpi_awareness();
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        throw std::runtime_error { "SDL video initialization failed: " +
                                   std::string { SDL_GetError() } };
    }
#if defined(ILEMU_HAS_VULKAN)
    if (SDL_Vulkan_LoadLibrary(nullptr) == 0) {
        impl_->vulkan_library_loaded = true;
        impl_->window = impl_->create_window(true);
        impl_->vulkan_window = impl_->window != nullptr;
    }
#endif
    if (impl_->window == nullptr) {
        impl_->window = impl_->create_window(false);
        impl_->vulkan_window = false;
    }
    if (impl_->window == nullptr) {
        throw std::runtime_error { "SDL window creation failed: " +
                                   std::string { SDL_GetError() } };
    }
#if defined(__ANDROID__)
    impl_->android_touch_watch.start();
#endif
    impl_->start_cpu_presenter();
#else
    throw std::runtime_error {
        "SDL2 display support was not available when iLEmu was built"
    };
#endif
}

SdlDisplay::~SdlDisplay()
{
#if defined(ILEMU_HAS_SDL2)
    if (impl_) {
        flush_presentation();
        impl_->stop_native_presenter();
        impl_->stop_cpu_presenter();
        {
            Impl::RetiredFrames retired;
            std::lock_guard lock { impl_->frame_mutex };
            impl_->abandon_queued_frames_locked(retired);
        }
        impl_->presentation_space_available.notify_all();
        {
            std::lock_guard lock { impl_->sdl_mutex };
            if (impl_->texture != nullptr)
                SDL_DestroyTexture(impl_->texture);
            if (impl_->renderer != nullptr)
                SDL_DestroyRenderer(impl_->renderer);
            impl_->destroy_retired_window();
            if (impl_->window != nullptr)
                SDL_DestroyWindow(impl_->window);
#if defined(ILEMU_HAS_VULKAN)
            if (impl_->vulkan_library_loaded)
                SDL_Vulkan_UnloadLibrary();
#endif
#if defined(__ANDROID__)
            impl_->android_touch_watch.stop();
#endif
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
        }
    }
#endif
}

#if defined(__ANDROID__)
void SdlDisplay::set_android_surface_available(bool available)
{
    {
        std::lock_guard lock { android_surface_mutex };
        android_surface.store(available ? ++next_android_surface : 0);
    }
    if (available && SDL_WasInit(SDL_INIT_EVENTS)) {
        SDL_Event wake { };
        wake.type = SDL_USEREVENT;
        SDL_PushEvent(&wake);
    }
}
#endif

std::optional<VulkanPresenterConfiguration>
SdlDisplay::vulkan_presenter_configuration() const
{
#if defined(ILEMU_HAS_SDL2) && defined(ILEMU_HAS_VULKAN)
    std::lock_guard sdl_lock { impl_->sdl_mutex };
    if (!impl_->vulkan_window)
        return std::nullopt;
    unsigned int count { };
    if (SDL_Vulkan_GetInstanceExtensions(impl_->window, &count, nullptr) !=
            SDL_TRUE ||
        count == 0) {
        return std::nullopt;
    }
    std::vector<const char*> names(count);
    if (SDL_Vulkan_GetInstanceExtensions(impl_->window, &count, names.data()) !=
        SDL_TRUE) {
        return std::nullopt;
    }
    VulkanPresenterConfiguration configuration;
    configuration.instance_extensions.reserve(count);
    for (const auto* name : names)
        configuration.instance_extensions.emplace_back(name);
    auto* implementation = impl_.get();
    configuration.create_surface = [implementation](std::uintptr_t instance) {
        std::lock_guard callback_lock { implementation->sdl_mutex };
#if defined(__ANDROID__)
        // SDL_Vulkan_CreateSurface passes SDL's native window directly to
        // the driver. Serialize that access with SurfaceHolder teardown.
        std::lock_guard surface_lock { android_surface_mutex };
        if (!android_surface.load())
            return std::uintptr_t { };
#endif
        VkSurfaceKHR surface { };
        if (SDL_Vulkan_CreateSurface(implementation->window,
                reinterpret_cast<VkInstance>(instance), &surface) != SDL_TRUE) {
            return std::uintptr_t { };
        }
        implementation->surface_created = true;
        return reinterpret_cast<std::uintptr_t>(surface);
    };
    configuration.drawable_size = [implementation] {
        std::lock_guard callback_lock { implementation->sdl_mutex };
        int width { };
        int height { };
        SDL_Vulkan_GetDrawableSize(implementation->window, &width, &height);
        return std::pair { width > 0 ? static_cast<std::uint32_t>(width) : 0U,
            height > 0 ? static_cast<std::uint32_t>(height) : 0U };
    };
    return configuration;
#else
    return std::nullopt;
#endif
}

void SdlDisplay::set_measured_display_period(std::chrono::nanoseconds period)
{
    // Pair the update with the wait predicate so a shorter interval cannot
    // leave a live frame sleeping on the old deadline.
    {
        std::lock_guard lock { impl_->frame_mutex };
        impl_->measured_period_ns.store(period.count(), std::memory_order_release);
    }
    impl_->presentation_available.notify_one();
}

void SdlDisplay::set_source_paced(bool paced)
{
    {
        std::lock_guard lock { impl_->frame_mutex };
        impl_->source_paced = paced;
    }
    impl_->presentation_available.notify_one();
}

void SdlDisplay::set_host_graphics(std::shared_ptr<HostGraphicsDevice> graphics)
{
    flush_presentation();
    impl_->stop_native_presenter();
#if defined(ILEMU_HAS_SDL2)
    impl_->stop_cpu_presenter();
#endif
    {
        std::shared_ptr<HostGraphicsDevice> retired_graphics;
        std::unique_ptr<CommandEncoder> retired_encoder;
        Impl::RetiredFrames retired;
        std::lock_guard lock { impl_->frame_mutex };
        // Release frames before dropping the renderer. A deferred readback
        // keeps a shared host-graphics reference alive; retaining it until Impl
        // is destroyed would let Vulkan tear down a Wayland surface after SDL
        // has already destroyed its window.
        impl_->abandon_queued_frames_locked(retired);
        impl_->source_paced = false;
        retired_graphics = std::exchange(impl_->host_graphics, std::move(graphics));
        retired_encoder = std::move(impl_->orientation_encoder);
        impl_->presentation_failed = false;
        impl_->orientation_encoder =
            impl_->host_graphics
                ? impl_->host_graphics->create_command_encoder()
                : nullptr;
    }
#if defined(ILEMU_HAS_SDL2)
    if (impl_->host_graphics &&
        !impl_->host_graphics->native_presentation_available() &&
        !impl_->transition_to_cpu_presentation()) {
        throw std::runtime_error { "SDL CPU presentation setup failed: " +
                                   std::string { SDL_GetError() } };
    }
    if (impl_->host_graphics) {
        impl_->start_cpu_presenter();
        if (impl_->host_graphics->native_presentation_available())
            impl_->start_native_presenter();
    } else {
        impl_->stop_cpu_presenter();
    }
#endif
}

void SdlDisplay::present(DisplayFrame submitted)
{
#if defined(ILEMU_HAS_SDL2)
#if defined(__ANDROID__)
    // PhoneFrame owns the panel bounds and Android rotates the entire UI.
    // Keep the raw panel and touch axes together, even when firmware changes
    // its interface orientation while the host is locked. Normalize before
    // queue admission so direct Vulkan, CPU fallback and repaint all agree.
    submitted.orientation = DisplayOrientation::Portrait;
#endif
    QueuedFrame frame { std::move(submitted) };
    if (frame.width != impl_->guest_geometry.width ||
        frame.height != impl_->guest_geometry.height ||
        (frame.pixel_span().empty() && !frame.read_pixels)) {
        return;
    }
    // DisplayState emits powered-off submissions as explicit opaque black
    // CPU pixels with no cadence. Check outside frame_mutex, never read back.
    frame.black_panel = !frame.host_surface && !frame.read_pixels &&
        frame.nominal_period.count() == 0 && !frame.pixel_span().empty() &&
        std::ranges::all_of(frame.pixel_span(),
            [](std::uint32_t pixel) { return pixel == 0xff000000U; });
    std::uint64_t depth { };
    bool coalesced { };
    std::optional<QueuedFrame> retired;
#if defined(__ANDROID__)
    bool queued_directly { };
#endif
    {
        std::lock_guard lock { impl_->frame_mutex };
        frame.ordering_barrier =
            frame.orientation != impl_->admitted_orientation;
        impl_->admitted_orientation = frame.orientation;
        if (impl_->presentation_stopping || impl_->presentation_failed ||
            !impl_->running) {
            coalesced = true;
#if defined(__ANDROID__)
        } else if (impl_->can_admit_native_directly(frame)) {
            auto& performance = performance_counters();
            if (performance.enabled()) {
                const auto admitted_at = std::chrono::steady_clock::now();
                frame.native_queued_at = admitted_at;
                performance.record_diagnostic_display_dequeue(
                    frame.sequence, admitted_at);
                performance.record_diagnostic_native_queue(
                    frame.sequence, admitted_at);
                if (frame.submitted_at !=
                    std::chrono::steady_clock::time_point { }) {
                    const auto residence =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            admitted_at - frame.submitted_at);
                    performance.record_latency(PerfLatencyKind::DisplayMailbox,
                        static_cast<std::uint64_t>(residence.count()));
                }
            }
            auto& pending = impl_->pending_native_frames;
            if (pending.empty()) {
                pending.push_back(std::move(frame));
                ++impl_->queued_frame_count;
            } else {
                impl_->release_frame_surface_in_use_locked(pending.back());
                std::swap(pending.back(), frame);
                performance.record_native_present_mailbox_coalesced();
            }
            performance.record_display_queue_depth(impl_->queued_frame_count);
            queued_directly = true;
#endif
        } else if (!impl_->pending_frames.empty() &&
                   supersedes(frame, impl_->pending_frames.back())) {
            std::swap(impl_->pending_frames.back(), frame);
            coalesced = true;
            depth = impl_->queued_frame_count;
        } else {
            // A frame that needs the SDL event pump can still invalidate a
            // stale native tail. Account for every lease first so we never
            // cross a frame currently being processed by poll_events().
            auto& native = impl_->pending_native_frames;
            if (!native.empty() && impl_->pending_frames.empty() &&
                impl_->queued_frame_count == native.size() +
                    static_cast<std::size_t>(impl_->presentation_active) &&
                supersedes(frame, native.back())) {
                impl_->release_frame_surface_in_use_locked(native.back());
                retired.emplace(std::move(native.back()));
                native.pop_back();
                --impl_->queued_frame_count;
                performance_counters().record_native_present_mailbox_coalesced();
                impl_->presentation_idle.notify_all();
            }
            if (impl_->queued_frame_count < presentation_queue_capacity) {
                impl_->pending_frames.push_back(std::move(frame));
                ++impl_->queued_frame_count;
            } else {
                // Reuse one credit, or reject the incoming frame if every
                // credit belongs to in-flight work or failure recovery.
                if (impl_->evict_pending_frame_locked(retired))
                    impl_->pending_frames.push_back(std::move(frame));
                coalesced = true;
            }
            depth = impl_->queued_frame_count;
        }
    }
#if defined(__ANDROID__)
    if (queued_directly || depth != 0)
        impl_->presentation_available.notify_one();
#endif
    if (coalesced)
        performance_counters().record_display_mailbox_coalesced();
    if (depth != 0)
        performance_counters().record_display_queue_depth(depth);
#else
    static_cast<void>(submitted);
#endif
}

bool SdlDisplay::needs_event_pump_after_present() const
{
    std::lock_guard lock { impl_->frame_mutex };
    return !impl_->pending_frames.empty();
}

bool SdlDisplay::has_pending_presentation()
{
#if defined(ILEMU_HAS_SDL2)
    std::lock_guard lock { impl_->frame_mutex };
    return !impl_->pending_frames.empty() ||
           !impl_->native_fallback_frames.empty();
#else
    return false;
#endif
}

void SdlDisplay::flush_presentation()
{
#if defined(ILEMU_HAS_SDL2)
    // A native failure is converted to the software path by poll_events(), so a
    // complete boundary has to alternate the main-thread pump with the native
    // worker until every stage is empty.
    const auto deadline =
        std::chrono::steady_clock::now() + presentation_flush_timeout;
    while (true) {
        if (!poll_events() || std::chrono::steady_clock::now() >= deadline) {
            std::uint64_t depth { };
            {
                Impl::RetiredFrames retired;
                std::lock_guard lock { impl_->frame_mutex };
                impl_->fail_presentation_locked();
                depth = impl_->queued_frame_count;
                impl_->abandon_queued_frames_locked(retired);
            }
            if (depth != 0)
                performance_counters().record_display_queue_depth(0);
            impl_->presentation_available.notify_all();
            impl_->presentation_space_available.notify_all();
            return;
        }
        if (!impl_->flush_native_presenter()) {
            std::uint64_t depth { };
            {
                Impl::RetiredFrames retired;
                std::lock_guard lock { impl_->frame_mutex };
                depth = impl_->queued_frame_count;
                impl_->abandon_queued_frames_locked(retired);
            }
            if (depth != 0)
                performance_counters().record_display_queue_depth(0);
            impl_->presentation_available.notify_all();
            impl_->presentation_space_available.notify_all();
            return;
        }
        if (!impl_->flush_cpu_presenter()) {
            std::uint64_t depth { };
            {
                Impl::RetiredFrames retired;
                std::lock_guard lock { impl_->frame_mutex };
                depth = impl_->queued_frame_count;
                impl_->abandon_queued_frames_locked(retired);
            }
            if (depth != 0)
                performance_counters().record_display_queue_depth(0);
            impl_->presentation_available.notify_all();
            impl_->presentation_space_available.notify_all();
            return;
        }
        std::lock_guard lock { impl_->frame_mutex };
        if (impl_->queued_frame_count == 0) {
            break;
        }
    }
#endif
}

std::uint64_t SdlDisplay::presented_frames() const
{
    return impl_->presented_frames.load(std::memory_order_acquire);
}

bool SdlDisplay::poll_events()
{
#if defined(ILEMU_HAS_SDL2)
#if defined(__ANDROID__)
    {
        std::lock_guard lock { impl_->frame_mutex };
        impl_->direct_native_admission_open = false;
    }
#endif
    // SDL events are latency-sensitive and must be drained before any CPU
    // fallback upload. Native presentation is handed to an ordered worker queue
    // and never waits on acquire/present from the guest scheduler thread.
    bool input_running { };
    {
        std::lock_guard lock { impl_->sdl_mutex };
        input_running = impl_->input.poll(impl_->window);
    }
    {
        std::lock_guard lock { impl_->frame_mutex };
        if (!input_running)
            impl_->fail_presentation_locked();
        else if (!impl_->presentation_failed)
            impl_->running = true;
    }
    if (!input_running)
        impl_->presentation_available.notify_all();
    auto redraw_requested = impl_->input.take_redraw_request();
    auto surface_change_requested =
        impl_->input.take_surface_change_request();
#if defined(__ANDROID__)
    const auto surface = android_surface.load();
    const bool restored = surface && surface != impl_->presentation_surface;
    redraw_requested |= restored;
    surface_change_requested = surface && (surface_change_requested || restored);
#endif
    if (surface_change_requested && impl_->presentation_thread.joinable()) {
        impl_->stop_native_presenter();
        static_cast<void>(impl_->host_graphics->refresh_presentation_surface());
#if defined(__ANDROID__)
        impl_->presentation_surface = surface;
#endif
        impl_->start_native_presenter();
    }
#if defined(__ANDROID__)
    else if (restored && !impl_->presentation_thread.joinable()) {
        impl_->presentation_surface = surface;
    }
#endif
    std::optional<QueuedFrame> frame;
    bool native_failed { };
    bool repainting { };
    bool queued_frame { };
    bool native_presentation { };
    {
        std::lock_guard lock { impl_->frame_mutex };
        if (!impl_->native_fallback_frames.empty()) {
            frame = std::move(impl_->native_fallback_frames.front());
            impl_->native_fallback_frames.pop_front();
            native_failed = true;
            impl_->native_fallback_active = true;
            queued_frame = true;
        } else if (!impl_->pending_frames.empty()) {
            frame = std::move(impl_->pending_frames.front());
            impl_->pending_frames.pop_front();
            queued_frame = true;
        }
        // An admitted frame already supplies the redraw. Do not replay the
        // previous cache entry behind an in-flight presentation or fallback.
        if (!frame && redraw_requested && impl_->last_presented_frame &&
            impl_->queued_frame_count == 0) {
            frame.emplace(*impl_->last_presented_frame);
            frame->ordering_barrier = true;
            repainting = true;
        }
    }
    if (native_failed && !impl_->transition_to_cpu_presentation()) {
        if (frame && queued_frame)
            impl_->release_queued_frame(&*frame);
        {
            std::lock_guard lock { impl_->frame_mutex };
            impl_->fail_presentation_locked();
        }
        return false;
    }
    if (frame) {
        const auto requested_orientation = frame->orientation;
        // A swapchain can be transiently unavailable during recovery. Keep
        // routing through the worker until its ordered CPU fallback runs.
        native_presentation =
            !native_failed && impl_->presentation_thread.joinable();
        // Window/orientation changes are explicit boundaries. The potentially
        // expensive frame staging itself is still deferred to the native
        // worker.
        if (native_presentation && !repainting &&
            impl_->orientation != requested_orientation)
            impl_->update_orientation(requested_orientation);
    }
    if (frame) {
        auto& performance = performance_counters();
        const auto telemetry_enabled = performance.enabled();
        const auto display_dequeued_at =
            telemetry_enabled ? std::chrono::steady_clock::now()
                              : std::chrono::steady_clock::time_point { };
        if (telemetry_enabled) {
            performance.record_diagnostic_display_dequeue(
                (frame->panel_refresh ? 0U : frame->sequence), display_dequeued_at);
        }
        if (telemetry_enabled &&
            frame->submitted_at != std::chrono::steady_clock::time_point { }) {
            const auto residence = display_dequeued_at - frame->submitted_at;
            performance.record_latency(PerfLatencyKind::DisplayMailbox,
                static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        residence)
                        .count()));
        }
        if (native_presentation) {
            const auto native_sequence =
                frame->panel_refresh ? 0U : frame->sequence;
            std::chrono::steady_clock::time_point native_queued_at;
            bool queued_native { };
            bool native_coalesced { };
            {
                std::lock_guard lock { impl_->frame_mutex };
                if (!queued_frame && impl_->queued_frame_count != 0) {
                    native_coalesced = true;
                } else {
                    if (!queued_frame)
                        ++impl_->queued_frame_count;
                    if (telemetry_enabled)
                        frame->native_queued_at =
                            std::chrono::steady_clock::now();
                    native_queued_at = frame->native_queued_at;
                    if (impl_->native_fallback_active ||
                        !impl_->native_fallback_frames.empty()) {
                        impl_->native_fallback_frames.push_back(
                            std::move(*frame));
                    } else {
                        auto& pending = impl_->pending_native_frames;
                        if (!pending.empty() &&
                            supersedes(*frame, pending.back())) {
                            impl_->release_frame_surface_in_use_locked(
                                pending.back());
                            std::swap(pending.back(), *frame);
                            --impl_->queued_frame_count;
                            performance.record_display_queue_depth(
                                impl_->queued_frame_count);
                            native_coalesced = true;
                        } else {
                            pending.push_back(std::move(*frame));
                        }
                        queued_native = true;
                    }
                }
            }
            if (native_coalesced)
                performance.record_native_present_mailbox_coalesced();
            if (telemetry_enabled && queued_native) {
                performance.record_diagnostic_native_queue(
                    native_sequence, native_queued_at);
            }
            impl_->presentation_available.notify_one();
            frame.reset();
            queued_frame = false;
        }
    }
    if (frame) {
        const auto requested_orientation = frame->orientation;
        if (requested_orientation != DisplayOrientation::Portrait) {
            const auto raw_geometry =
                DisplayGeometry { frame->width, frame->height };
            const auto expected = raw_geometry.pixel_count();
            if (frame->pixel_span().size() != expected && frame->read_pixels)
                frame->pixels = frame->read_pixels();
            auto oriented = orient_display_pixels(
                raw_geometry, frame->pixel_span(), requested_orientation);
            if (oriented.empty()) {
                if (queued_frame) {
                    impl_->release_queued_frame(&*frame);
                    queued_frame = false;
                    std::lock_guard lock { impl_->frame_mutex };
                    impl_->fail_presentation_locked();
                } else {
                    std::lock_guard lock { impl_->frame_mutex };
                    impl_->release_frame_surface_in_use_locked(*frame);
                }
                frame.reset();
            } else {
                frame->pixels = std::move(oriented);
                {
                    std::lock_guard lock { impl_->frame_mutex };
                    impl_->release_frame_surface_in_use_locked(*frame);
                }
                frame->host_surface.reset();
                frame->presentation_staging_surface.reset();
                frame->read_pixels = { };
                if (is_landscape(requested_orientation))
                    std::swap(frame->width, frame->height);
                frame->orientation = DisplayOrientation::Portrait;
            }
        }
        if (frame && !repainting && impl_->orientation != requested_orientation)
            impl_->update_orientation(requested_orientation);
    }
    if (frame) {
        static_cast<void>(impl_->queue_cpu_frame(
            std::move(*frame), queued_frame, native_failed, repainting));
    }
#if defined(__ANDROID__)
    {
        std::lock_guard lock { impl_->frame_mutex };
        impl_->direct_native_admission_open = true;
    }
#endif
#endif
    std::lock_guard lock { impl_->frame_mutex };
    return impl_->running;
}

void SdlDisplay::wake_event_wait() noexcept
{
#if defined(ILEMU_HAS_SDL2)
    SDL_Event event { };
    event.type = SDL_USEREVENT;
    SDL_PushEvent(&event);
#endif
}

bool SdlDisplay::wait_for_event(std::chrono::nanoseconds timeout)
{
    performance_counters().record_sdl_idle_wait();
#if defined(ILEMU_HAS_SDL2)
#if defined(__ANDROID__)
    {
        std::lock_guard lock { impl_->frame_mutex };
        // A consumed window event can require a redraw at the next poll.
        impl_->direct_native_admission_open = false;
    }
#endif
    bool input_running { };
    {
        std::lock_guard lock { impl_->sdl_mutex };
        input_running = impl_->input.wait(impl_->window, timeout);
    }
    {
        std::lock_guard lock { impl_->frame_mutex };
        if (!input_running)
            impl_->fail_presentation_locked();
        else if (!impl_->presentation_failed)
            impl_->running = true;
    }
    if (!input_running)
        impl_->presentation_available.notify_all();
#else
    static_cast<void>(timeout);
#endif
    std::lock_guard lock { impl_->frame_mutex };
    return impl_->running;
}

std::vector<TextInput> SdlDisplay::take_text_events()
{
    return impl_->input.take_text_events();
}

std::vector<TouchInput> SdlDisplay::take_touch_events()
{
    return impl_->input.take_touch_events();
}

std::vector<SystemButtonInput> SdlDisplay::take_button_events()
{
    return impl_->input.take_button_events();
}

std::vector<RingerSwitchInput> SdlDisplay::take_ringer_switch_events()
{
    return impl_->input.take_ringer_switch_events();
}

} // namespace ilemu
