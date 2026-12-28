// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage guest display state and frame submissions independently of
// the host presenter.

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

#include "foundation/display_geometry.hpp"
#include "graphics/framebuffer_composition.hpp"

namespace ilemu {

class HostSurface;
class HostSurfacePresentationLease;

// CPU panel sinks use the same attenuation as the native fade to black.
void apply_display_backlight(
    std::span<std::uint32_t> pixels, std::uint8_t level);

// Contents are unspecified. Callers must overwrite every pixel before use.
std::vector<std::uint32_t> acquire_pixel_buffer(std::size_t count);
void recycle_pixel_buffer(std::vector<std::uint32_t> pixels) noexcept;

struct DisplayFrame {
    using SharedPixels = std::shared_ptr<const std::vector<std::uint32_t>>;
    DisplayFrame(const DisplayFrame&) = default;
    DisplayFrame(DisplayFrame&&) noexcept = default;
    DisplayFrame& operator=(const DisplayFrame&) = default;
    DisplayFrame& operator=(DisplayFrame&&) noexcept = default;
    ~DisplayFrame() { recycle_pixel_buffer(std::move(pixels)); }

    DisplayFrame() = default;
    DisplayFrame(std::uint32_t frame_width, std::uint32_t frame_height,
        std::uint64_t frame_sequence, std::vector<std::uint32_t> frame_pixels,
        std::shared_ptr<HostSurface> frame_surface = { },
        std::function<std::vector<std::uint32_t>()> frame_reader = { },
        std::uint32_t frame_owner_process_id = 0)
        : width { frame_width }
        , height { frame_height }
        , sequence { frame_sequence }
        , pixels { std::move(frame_pixels) }
        , host_surface { std::move(frame_surface) }
        , read_pixels { std::move(frame_reader) }
        , owner_process_id { frame_owner_process_id }
    {
    }

    std::uint32_t width { };
    std::uint32_t height { };
    std::uint64_t sequence { };
    // Host submission time used only for presentation diagnostics. A default
    // time point marks snapshots and synthetic frames that were not submitted
    // by DisplayState.
    std::chrono::steady_clock::time_point submitted_at { };
    std::chrono::steady_clock::time_point native_queued_at { };
    // Emulated display cadence, independent of the host refresh rate. Zero
    // denotes a synthetic frame or an immediate power transition.
    std::chrono::nanoseconds nominal_period { };
    // Host-endian 0xAARRGGBB pixels. Backends perform any required upload
    // format conversion without exposing it to the guest graphics HLE.
    std::vector<std::uint32_t> pixels;
    // Set only on the final, owned deferred readback until the drain consumes it.
    std::optional<FramebufferCoverage> coverage;
    SharedPixels shared_pixels;
    [[nodiscard]] std::span<const std::uint32_t> pixel_span() const noexcept
    {
        return pixels.empty() && shared_pixels ? *shared_pixels : pixels;
    }
    // A hardware presenter consumes the native surface directly. CPU sinks
    // invoke read_pixels only at an explicit screenshot/software boundary.
    std::shared_ptr<HostSurface> host_surface;
    // Host-only content lease. A composition target cannot be reused while a
    // queued presenter frame still points at it, even though the shared_ptr
    // keeps the HostSurface object alive.
    std::shared_ptr<HostSurfacePresentationLease> presentation_lease;
    // SDL's native presenter fills a bounded pool of private surfaces when a
    // frame arrives as CPU pixels. Keep the source lease with the frame when a
    // rotation pass creates a second destination surface; otherwise a queued
    // frame could outlive the staging buffer that owns its pixels.
    std::shared_ptr<HostSurface> presentation_staging_surface;
    std::shared_ptr<HostSurfacePresentationLease> presentation_staging_lease;
    std::function<std::vector<std::uint32_t>()> read_pixels;
    // Process incarnation that last populated the shared display state. This
    // lets teardown revoke only stale application content without clearing a
    // newer foreground client's frame.
    std::uint32_t owner_process_id { };
    // Logical UIKit orientation requested by the owner. The framebuffer
    // dimensions remain the device panel dimensions; frontends apply the
    // orientation at the scanout boundary.
    DisplayOrientation orientation { DisplayOrientation::Portrait };
    // Physical backlight attenuation; the Guest scanout pixels stay unchanged.
    std::uint8_t backlight_level { 255 };
    // A hardware panel update reuses content, rather than submitting an App frame.
    bool panel_refresh { };
};

class DisplayState {
public:
    // A submitted frame is immutable after DisplayState hands it to the
    // presenter. Passing ownership avoids a second full pixel-vector copy at
    // the SDL admission boundary; snapshots remain const views of state.
    using Presenter = std::function<void(DisplayFrame)>;
    using OrientationResolver =
        std::function<DisplayOrientation(std::uint32_t process_id)>;

    DisplayState();
    explicit DisplayState(DisplayGeometry geometry,
        std::chrono::nanoseconds nominal_period = { });

    void set_nominal_period(std::chrono::nanoseconds period)
    {
        std::lock_guard lock { mutex_ };
        nominal_period_ = period;
    }
    void set_boot_logo(std::vector<std::uint32_t> pixels);
    [[nodiscard]] bool showing_boot_logo() const;
    void set_presenter(Presenter presenter);
    // Headless frame notifications avoid materializing pixels. Runs under the
    // display lock and must not reenter DisplayState.
    void set_headless_observer(std::function<void()> observer);
    void set_orientation_resolver(OrientationResolver resolver);
    void clear(std::uint32_t argb);
    void replace_pixels(
        std::vector<std::uint32_t> pixels, std::uint32_t owner_process_id = 0);
    // The producer must relinquish all writable aliases before publication.
    void replace_shared_pixels(DisplayFrame::SharedPixels pixels,
        std::uint32_t owner_process_id = 0);
    void replace_surface(std::shared_ptr<HostSurface> surface,
        std::function<std::vector<std::uint32_t>()> read_pixels,
        std::uint32_t owner_process_id = 0,
        std::function<std::uint64_t()> content_revision_reader = { },
        std::shared_ptr<HostSurfacePresentationLease> presentation_lease = { });
    // Power and scanout are independent. A frame committed while dark can
    // be revealed at wake, but the previous power cycle's frame cannot.
    void set_powered_on(bool powered_on);
    void set_backlight_level(std::uint8_t level, bool defer_refresh = false);
    void present(std::uint32_t owner_process_id = 0);
    // Detach content produced by an exited process and submit a safe black
    // boundary. Returns false when a newer process already owns the scanout.
    bool clear_if_owner(std::uint32_t owner_process_id);

    // Capture a stable host source without invoking a CPU materializer. Native
    // surfaces retain the existing content lease until the caller reads them.
    [[nodiscard]] DisplayFrame capture_frame() const;
    [[nodiscard]] DisplayFrame snapshot() const;
    [[nodiscard]] std::uint64_t presented_frames() const;
    [[nodiscard]] std::uint64_t content_revision() const;
    [[nodiscard]] std::uint32_t content_owner_process_id() const;
    [[nodiscard]] bool powered_on() const;
    [[nodiscard]] std::uint8_t backlight_level() const;
    // The panel timer may sample this under the kernel lock. Do not take
    // the display lock in that order (the orientation resolver does the reverse).
    [[nodiscard]] std::uint8_t submitted_backlight_level() const
    {
        return submitted_backlight_level_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] DisplayGeometry geometry() const { return geometry_; }
    [[nodiscard]] std::uint32_t width() const { return geometry_.width; }
    [[nodiscard]] std::uint32_t height() const { return geometry_.height; }

private:
    [[nodiscard]] DisplayFrame presentation_frame_locked();
    void refresh_surface_content_revision();

    DisplayGeometry geometry_;
    std::chrono::nanoseconds nominal_period_;
    mutable std::mutex mutex_;
    DisplayFrame::SharedPixels black_;
    DisplayFrame::SharedPixels pixels_;
    std::shared_ptr<HostSurface> host_surface_;
    std::shared_ptr<HostSurfacePresentationLease> surface_presentation_lease_;
    std::function<std::vector<std::uint32_t>()> surface_reader_;
    std::function<std::uint64_t()> surface_content_revision_reader_;
    std::uint64_t surface_content_generation_ { };
    std::atomic<std::uint32_t> content_owner_process_id_ { };
    Presenter presenter_;
    std::function<void()> headless_observer_;
    OrientationResolver orientation_resolver_;
    std::atomic<std::uint64_t> sequence_ { };
    std::atomic<std::uint64_t> content_revision_ { };
    bool showing_boot_logo_ { };
    std::atomic<bool> powered_on_ { true };
    std::uint8_t backlight_level_ { 255 };
    std::atomic<std::uint8_t> submitted_backlight_level_ { 255 };
    DisplayOrientation content_orientation_ { DisplayOrientation::Portrait };
    bool scanout_ready_ { true };
};

} // namespace ilemu
