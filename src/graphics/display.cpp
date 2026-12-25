// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage guest display state and frame submissions independently of
// the host presenter.

#include "graphics/display.hpp"
#include "graphics/host_graphics.hpp"
#include "foundation/performance.hpp"

#include <algorithm>
#include <array>
#include <new>
#include <utility>

namespace ilemu {
namespace {

    void attach_presentation_leases(DisplayFrame& frame)
    {
        if (frame.host_surface && !frame.presentation_lease)
            frame.presentation_lease =
                make_host_surface_presentation_lease(frame.host_surface);
        if (frame.presentation_staging_surface &&
            !frame.presentation_staging_lease) {
            frame.presentation_staging_lease =
                frame.presentation_staging_surface == frame.host_surface
                    ? frame.presentation_lease
                    : make_host_surface_presentation_lease(
                          frame.presentation_staging_surface);
        }
    }

    using Pixels = std::vector<std::uint32_t>;
    struct PixelPool {
        std::mutex mutex;
        std::array<Pixels, 4> slots;
        std::size_t victim {};
    };

    // Late frame destructors may run after other statics. Only acquisition
    // initializes the process-lifetime pool, never the noexcept return path.
    constinit std::atomic<PixelPool*> published_pool {};

    PixelPool* pixel_pool() noexcept
    {
        static auto* pool = [] {
            auto* created = new (std::nothrow) PixelPool;
            published_pool.store(created, std::memory_order_release);
            return created;
        }();
        return pool;
    }

    struct PixelOwner {
        Pixels pixels;
        ~PixelOwner() { recycle_pixel_buffer(std::move(pixels)); }
    };

    DisplayFrame::SharedPixels own_pixels(Pixels pixels)
    {
        auto owner = std::make_shared<PixelOwner>();
        owner->pixels = std::move(pixels);
        return { owner, &owner->pixels };
    }

    bool equal_pixels(const Pixels& a, const Pixels& b)
    {
        if (&a == &b)
            return true;
        if (a.size() != b.size())
            return false;
        const auto n = a.size();
        if (n > 8) {
            for (auto i : { n / 2, n - n / 4, n / 4, n - n / 8, n - 1 })
                if (a[i] != b[i])
                    return false;
        }
        return a == b;
    }

} // namespace

std::vector<std::uint32_t> acquire_pixel_buffer(std::size_t count)
{
    if (auto* pool = pixel_pool(); pool && count >= 4096) {
        std::lock_guard lock { pool->mutex };
        for (auto& slot : pool->slots)
            if (slot.size() == count)
                return std::move(slot);
    }
    return Pixels(count);
}

void recycle_pixel_buffer(Pixels pixels) noexcept
{
    // Four slots of at most 4 MiB each. No allocations on the return path.
    if (pixels.size() < 4096 || pixels.capacity() > 1024 * 1024)
        return;
    if (auto* pool = published_pool.load(std::memory_order_acquire)) {
        std::lock_guard lock { pool->mutex };
        for (auto& slot : pool->slots) {
            if (slot.empty()) {
                slot.swap(pixels);
                return;
            }
        }
        // A burst of other geometries must not permanently crowd out scanout.
        pool->slots[pool->victim].swap(pixels);
        pool->victim = (pool->victim + 1) % pool->slots.size();
    }
}

DisplayState::DisplayState()
    : DisplayState(default_display_geometry)
{
}

DisplayState::DisplayState(
    DisplayGeometry geometry, std::chrono::nanoseconds nominal_period)
    : geometry_ { geometry.valid() ? geometry : default_display_geometry }
    , nominal_period_ { nominal_period }
    , black_(std::make_shared<const Pixels>(geometry_.pixel_count(), 0xff000000U))
    , pixels_(black_)
{
}

void DisplayState::set_boot_logo(std::vector<std::uint32_t> pixels)
{
    auto next = own_pixels(std::move(pixels));
    std::lock_guard lock { mutex_ };
    pixels_.swap(next);
    showing_boot_logo_ = true;
    ++content_revision_;
}

bool DisplayState::showing_boot_logo() const
{
    std::lock_guard lock { mutex_ };
    return showing_boot_logo_;
}

void DisplayState::set_presenter(Presenter presenter)
{
    std::lock_guard lock { mutex_ };
    presenter_ = std::move(presenter);
}

void DisplayState::set_headless_observer(std::function<void()> observer)
{
    std::lock_guard lock { mutex_ };
    headless_observer_ = std::move(observer);
}

void DisplayState::set_orientation_resolver(OrientationResolver resolver)
{
    std::lock_guard lock { mutex_ };
    orientation_resolver_ = std::move(resolver);
}

void DisplayState::clear(std::uint32_t argb)
{
    std::function<std::vector<std::uint32_t>()> retired_reader;
    std::function<std::uint64_t()> retired_revision;
    std::shared_ptr<HostSurfacePresentationLease> retired_lease;
    DisplayFrame::SharedPixels retired_pixels;
    std::lock_guard lock { mutex_ };
    auto next = argb == 0xff000000U ? black_
                                   : std::make_shared<const Pixels>(pixels_->size(), argb);
    retired_pixels = std::exchange(pixels_, std::move(next));
    host_surface_.reset();
    retired_reader = std::move(surface_reader_);
    retired_revision = std::move(surface_content_revision_reader_);
    retired_lease = std::move(surface_presentation_lease_);
    surface_content_generation_ = 0;
    content_owner_process_id_ = 0;
    content_orientation_ = DisplayOrientation::Portrait;
    ++content_revision_;
}

void DisplayState::replace_pixels(
    std::vector<std::uint32_t> pixels, std::uint32_t owner_process_id)
{
    if (pixels.size() == geometry_.pixel_count())
        replace_shared_pixels(own_pixels(std::move(pixels)), owner_process_id);
}

void DisplayState::replace_shared_pixels(
    DisplayFrame::SharedPixels pixels, std::uint32_t owner_process_id)
{
    if (!pixels || pixels->size() != geometry_.pixel_count())
        return;
    std::function<std::vector<std::uint32_t>()> retired_reader;
    std::function<std::uint64_t()> retired_revision;
    std::shared_ptr<HostSurfacePresentationLease> retired_lease;
    std::lock_guard lock { mutex_ };
    const auto owner_changed =
        owner_process_id != 0 && content_owner_process_id_ != owner_process_id;
    auto next_orientation = content_orientation_;
    if (owner_process_id != 0 && orientation_resolver_)
        next_orientation = orientation_resolver_(owner_process_id);
    const auto content_unchanged = !host_surface_ && !owner_changed &&
                                   equal_pixels(*pixels_, *pixels) &&
                                   next_orientation == content_orientation_;
    // Release the old publication after unlocking. Its owner may have a
    // custom deleter or release a presentation lease.
    pixels_.swap(pixels);
    host_surface_.reset();
    retired_reader = std::move(surface_reader_);
    retired_revision = std::move(surface_content_revision_reader_);
    retired_lease = std::move(surface_presentation_lease_);
    surface_content_generation_ = 0;
    if (owner_process_id != 0) {
        content_owner_process_id_ = owner_process_id;
        content_orientation_ = next_orientation;
    }
    if (!content_unchanged)
        ++content_revision_;
}

void DisplayState::replace_surface(std::shared_ptr<HostSurface> surface,
    std::function<std::vector<std::uint32_t>()> read_pixels,
    std::uint32_t owner_process_id,
    std::function<std::uint64_t()> content_revision_reader,
    std::shared_ptr<HostSurfacePresentationLease> presentation_lease)
{
    if (!surface || !read_pixels)
        return;
    if (!presentation_lease)
        presentation_lease = make_host_surface_presentation_lease(surface);
    std::function<std::vector<std::uint32_t>()> retired_reader;
    std::function<std::uint64_t()> retired_revision;
    std::shared_ptr<HostSurfacePresentationLease> retired_lease;

    const auto content_generation =
        content_revision_reader ? content_revision_reader() : 0U;
    std::lock_guard lock { mutex_ };
    const auto owner_changed =
        owner_process_id != 0 && content_owner_process_id_ != owner_process_id;
    const auto content_changed =
        host_surface_ != surface || !surface_content_revision_reader_ ||
        !content_revision_reader ||
        surface_content_generation_ != content_generation;
    host_surface_ = std::move(surface);
    retired_reader = std::move(surface_reader_);
    retired_revision = std::move(surface_content_revision_reader_);
    retired_lease = std::move(surface_presentation_lease_);
    surface_reader_ = std::move(read_pixels);
    surface_content_revision_reader_ = std::move(content_revision_reader);
    surface_presentation_lease_ = std::move(presentation_lease);
    surface_content_generation_ = content_generation;
    if (owner_process_id != 0) {
        content_owner_process_id_ = owner_process_id;
        if (orientation_resolver_)
            content_orientation_ = orientation_resolver_(owner_process_id);
    }
    if (owner_changed || content_changed)
        ++content_revision_;
}

void apply_display_backlight(
    std::span<std::uint32_t> pixels, std::uint8_t level)
{
    if (level == 255U)
        return;
    for (auto& pixel : pixels) {
        const auto red = ((pixel >> 16U) & 255U) * level;
        const auto green = ((pixel >> 8U) & 255U) * level;
        const auto blue = (pixel & 255U) * level;
        pixel = (pixel & 0xff000000U) |
                (((red + 127U) / 255U) << 16U) |
                (((green + 127U) / 255U) << 8U) |
                ((blue + 127U) / 255U);
    }
}

DisplayFrame DisplayState::presentation_frame_locked()
{
    DisplayFrame frame;
    const bool visible = powered_on_ && scanout_ready_;
    if (visible && host_surface_) {
        frame = DisplayFrame { geometry_.width, geometry_.height, sequence_,
            { }, host_surface_, surface_reader_,
            content_owner_process_id_ };
    } else {
        frame = DisplayFrame { geometry_.width, geometry_.height, sequence_,
            { }, { }, { }, content_owner_process_id_ };
        frame.shared_pixels = visible ? pixels_ : black_;
    }
    frame.orientation = content_orientation_;
    frame.backlight_level = backlight_level_;
    if (frame.host_surface)
        frame.presentation_lease = surface_presentation_lease_;
    submitted_backlight_level_.store(backlight_level_, std::memory_order_relaxed);
    return frame;
}

void DisplayState::set_backlight_level(std::uint8_t level, bool defer_refresh)
{
    Presenter presenter;
    DisplayFrame frame;
    {
        std::lock_guard lock { mutex_ };
        backlight_level_ = level;
        if (defer_refresh || !powered_on_ || !scanout_ready_ || !presenter_ ||
            level == submitted_backlight_level())
            return;
        // A scanout that already carried this level needs no second draw.
        // Otherwise retain the same source and CPU fallback as present(),
        // without submitting a new Guest frame or changing its revision.
        presenter = presenter_;
        frame = presentation_frame_locked();
        frame.nominal_period = nominal_period_;
        frame.panel_refresh = true;
    }
    attach_presentation_leases(frame);
    presenter(std::move(frame));
}

std::uint8_t DisplayState::backlight_level() const
{
    std::lock_guard lock { mutex_ };
    return backlight_level_;
}

void DisplayState::set_powered_on(bool powered_on)
{
    Presenter presenter;
    DisplayFrame frame;
    {
        std::lock_guard lock { mutex_ };
        if (powered_on_ == powered_on)
            return;
        powered_on_ = powered_on;
        // A power request is not a framebuffer swap. Keep the panel black
        // until a new scanout has been committed, in either event order.
        if (!powered_on)
            scanout_ready_ = false;
        else if (!scanout_ready_)
            return;
        ++content_revision_;
        ++sequence_;
        if (!presenter_ && headless_observer_)
            headless_observer_();
        presenter = presenter_;
        if (!presenter)
            return;
        frame = presentation_frame_locked();
    }
    attach_presentation_leases(frame);
    const PerformanceLatencyScope latency { PerfLatencyKind::DisplayPresent };
    auto& performance = performance_counters();
    if (performance.enabled()) {
        frame.submitted_at = std::chrono::steady_clock::now();
        performance.record_display_submission(
            frame.sequence, frame.owner_process_id, frame.submitted_at);
    }
    presenter(std::move(frame));
}

void DisplayState::refresh_surface_content_revision()
{
    std::function<std::uint64_t()> reader;
    std::shared_ptr<HostSurface> surface;
    {
        std::lock_guard lock { mutex_ };
        reader = surface_content_revision_reader_;
        surface = host_surface_;
    }
    if (!reader || !surface)
        return;
    const auto content_generation = reader();
    std::lock_guard lock { mutex_ };
    if (host_surface_ != surface || !surface_content_revision_reader_ ||
        content_generation == surface_content_generation_)
        return;
    surface_content_generation_ = content_generation;
    ++content_revision_;
}

void DisplayState::present(std::uint32_t owner_process_id)
{
    refresh_surface_content_revision();
    Presenter presenter;
    DisplayFrame frame;
    {
        std::lock_guard lock { mutex_ };
        showing_boot_logo_ = false;
        if (!scanout_ready_) {
            scanout_ready_ = true;
            ++content_revision_;
        }
        ++sequence_;
        if (!presenter_ && headless_observer_)
            headless_observer_();
        if (owner_process_id != 0) {
            content_owner_process_id_ = owner_process_id;
            if (orientation_resolver_)
                content_orientation_ = orientation_resolver_(owner_process_id);
        }
        presenter = presenter_;
        if (!presenter)
            return;
        frame = presentation_frame_locked();
        if (powered_on_)
            frame.nominal_period = nominal_period_;
    }
    attach_presentation_leases(frame);
    const PerformanceLatencyScope latency { PerfLatencyKind::DisplayPresent };
    auto& performance = performance_counters();
    if (performance.enabled()) {
        frame.submitted_at = std::chrono::steady_clock::now();
        performance.record_display_submission(
            frame.sequence, frame.owner_process_id, frame.submitted_at);
    }
    presenter(std::move(frame));
}

bool DisplayState::clear_if_owner(std::uint32_t owner_process_id)
{
    if (owner_process_id == 0)
        return false;
    Presenter presenter;
    DisplayFrame frame;
    std::function<std::vector<std::uint32_t>()> retired_reader;
    std::function<std::uint64_t()> retired_revision;
    std::shared_ptr<HostSurfacePresentationLease> retired_lease;
    DisplayFrame::SharedPixels retired_pixels;
    {
        std::lock_guard lock { mutex_ };
        if (content_owner_process_id_ != owner_process_id)
            return false;
        retired_pixels = std::exchange(pixels_, black_);
        host_surface_.reset();
        retired_reader = std::move(surface_reader_);
        retired_revision = std::move(surface_content_revision_reader_);
        retired_lease = std::move(surface_presentation_lease_);
        surface_content_generation_ = 0;
        content_owner_process_id_ = 0;
        content_orientation_ = DisplayOrientation::Portrait;
        ++content_revision_;
        ++sequence_;
        if (!presenter_ && headless_observer_)
            headless_observer_();
        presenter = presenter_;
        if (!presenter)
            return true;
        frame = presentation_frame_locked();
    }
    attach_presentation_leases(frame);
    const PerformanceLatencyScope latency { PerfLatencyKind::DisplayPresent };
    auto& performance = performance_counters();
    if (performance.enabled()) {
        frame.submitted_at = std::chrono::steady_clock::now();
        performance.record_display_submission(
            frame.sequence, frame.owner_process_id, frame.submitted_at);
    }
    presenter(std::move(frame));
    return true;
}

DisplayFrame DisplayState::capture_frame() const
{
    DisplayFrame frame;
    {
        std::lock_guard lock { mutex_ };
        const bool visible = powered_on_ && scanout_ready_;
        frame = DisplayFrame { geometry_.width, geometry_.height, sequence_,
            visible && host_surface_ ? std::vector<std::uint32_t> { }
                                     : *(visible ? pixels_ : black_),
            visible ? host_surface_ : nullptr, { },
            content_owner_process_id_ };
        frame.orientation = content_orientation_;
        frame.backlight_level = backlight_level_;
        if (frame.host_surface)
            frame.presentation_lease = surface_presentation_lease_;
    }
    // Match present's lock order: never take a surface lease under DisplayState
    // mutex. This lease prevents a scanout ring from recycling the source while
    // an asynchronous reader is queued; no guest/reader callback is retained.
    attach_presentation_leases(frame);
    return frame;
}

DisplayFrame DisplayState::snapshot() const
{
    std::function<std::vector<std::uint32_t>()> reader;
    std::shared_ptr<HostSurface> surface;
    std::shared_ptr<HostSurfacePresentationLease> presentation_lease;
    DisplayFrame::SharedPixels fallback;
    std::uint64_t sequence { };
    std::uint32_t owner_process_id { };
    DisplayOrientation orientation { DisplayOrientation::Portrait };
    {
        std::lock_guard lock { mutex_ };
        const bool visible = powered_on_ && scanout_ready_;
        if (visible) {
            reader = surface_reader_;
            surface = host_surface_;
            presentation_lease = surface_presentation_lease_;
        }
        fallback = visible ? pixels_ : black_;
        sequence = sequence_;
        owner_process_id = content_owner_process_id_;
        orientation = content_orientation_;
    }
    Pixels pixels;
    if (surface && reader)
        pixels = reader();
    if (pixels.size() != geometry_.pixel_count())
        pixels = *fallback;
    auto frame = DisplayFrame { geometry_.width, geometry_.height, sequence,
        std::move(pixels), std::move(surface), std::move(reader),
        owner_process_id };
    frame.orientation = orientation;
    frame.presentation_lease = std::move(presentation_lease);
    return frame;
}

std::uint64_t DisplayState::presented_frames() const
{
    std::lock_guard lock { mutex_ };
    return sequence_;
}

std::uint64_t DisplayState::content_revision() const
{
    std::lock_guard lock { mutex_ };
    return content_revision_;
}

std::uint32_t DisplayState::content_owner_process_id() const
{
    std::lock_guard lock { mutex_ };
    return content_owner_process_id_;
}

bool DisplayState::powered_on() const
{
    std::lock_guard lock { mutex_ };
    return powered_on_;
}

} // namespace ilemu
