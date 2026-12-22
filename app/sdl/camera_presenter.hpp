// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "graphics/camera_scanout.hpp"
#include "graphics/gles_renderer.hpp"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <utility>

namespace ilemu {

// The camera callback can finish after the presenter has stopped. It only
// visits this small mailbox and never holds a window, renderer or guest object.
struct NativeFrameSignal {
    std::mutex mutex;
    std::condition_variable available;
    std::uint64_t subscription { };
    // A slow panel transition must not queue old exposures behind it.
    CameraFrameSnapshot pending;
};

// Only the native presentation thread uses the two scratch surfaces. The
// guest scanout and its CPU screenshot reader remain untouched.
class CameraPresenter {
public:
    CameraPresenter(std::shared_ptr<NativeFrameSignal> signal,
        HostSurfaceKey input, HostSurfaceKey output)
        : signal_ { std::move(signal) }
        , input_key_ { input }
        , output_key_ { output }
    {
    }

    ~CameraPresenter() { disconnect(); }

    std::shared_ptr<HostSurface> compose(
        HostGraphicsDevice& graphics, const DisplayFrame& panel)
    {
        const auto camera = panel.presentation_lease && panel.backlight_level
                                ? panel.presentation_lease->camera
                                : nullptr;
        if (!camera || camera->preview.lease.expired()) {
            if (subscription_)
                disconnect();
            return { };
        }
        const auto& preview = camera->preview;
        const auto input = preview.input.lock();
        if (!input) {
            disconnect();
            return { };
        }
        if (!subscription_ || lease_.owner_before(preview.lease) ||
            preview.lease.owner_before(lease_)) {
            disconnect();
            lease_ = preview.lease;
            const auto generation = signal_->subscription;
            subscription_ = input->subscribe(preview.facing,
                [weak = std::weak_ptr { signal_ }, generation, lease = lease_](
                    CameraFrameSnapshot frame) {
                    const auto signal = weak.lock();
                    if (!signal || lease.expired())
                        return;
                    {
                        std::lock_guard lock { signal->mutex };
                        if (generation != signal->subscription)
                            return;
                        signal->pending = std::move(frame);
                    }
                    signal->available.notify_one();
                });
        }
        CameraFrameSnapshot exposure;
        {
            std::lock_guard lock { signal_->mutex };
            exposure = std::move(signal_->pending);
        }
        if (!exposure)
            exposure = input->acquire_latest(preview.facing);
        if (!exposure || exposure->facing != preview.facing ||
            exposure->pixel_format != CameraPixelFormat::Nv12 ||
            !exposure->width || !exposure->height ||
            ((exposure->width | exposure->height) & 1U) ||
            std::size_t(exposure->width) * exposure->height / 2 * 3 !=
                exposure->bytes.size() ||
            !preview.width || !preview.height)
            return { };

        // A 60 Hz panel often presents an unchanged 30 Hz video plane twice.
        // Only reuse the result if the guest overlay and geometry also match.
        if (sequence_ == exposure->sequence && scanout_.lock() == camera)
            return composed_;
        scanout_.reset();

        // Sample in sensor row order and let the GPU perform the final
        // rotation. The crop is relative to the already rotated IOSurface.
        const auto rotation = static_cast<HostRotation>(
            (preview.rotation / 90 + unsigned(camera->rotation)) % 4);
        const bool turn = rotation == HostRotation::Clockwise90 ||
                          rotation == HostRotation::Clockwise270;
        const auto& dst = camera->destination;
        const auto width = turn ? dst.height : dst.width;
        const auto height = turn ? dst.width : dst.height;
        if ((width & 1U) ||
            !ensure_surface(graphics, sensor_, input_key_, width, height) ||
            !ensure_surface(
                graphics, composed_, output_key_, panel.width, panel.height)) {
            sampled_ = { };
            return { };
        }
        sample(*exposure, *camera, width, height);
        const HostRectangle full { 0, 0, panel.width, panel.height };
        const auto encoder = graphics.create_command_encoder();
        if (!encoder)
            return { };
        if (!camera->overlay) {
            if (!encoder->copy(panel.host_surface, composed_, full, full))
                return { };
        } else if (dst != full &&
                   !encoder->fill(composed_, full, camera->background))
            return { };
        if (!encoder->copy(sensor_, composed_, { 0, 0, width, height }, dst,
                HostCompositeMode::Copy, 255, HostFilter::Nearest, rotation))
            return { };
        for (const auto& rect : camera->controls)
            if (!encoder->copy(panel.host_surface, composed_, rect, rect))
                return { };
        if ((camera->overlay &&
                !encoder->copy(camera->overlay, composed_, full, full,
                    HostCompositeMode::PremultipliedSourceOver)) ||
            !encoder->submit(PerfSubmitReason::Presentation) ||
            lease_.expired())
            return { };
        sequence_ = exposure->sequence;
        scanout_ = camera;
        return composed_;
    }

private:
    struct Axis {
        double start, end;
        Axis reversed() const { return { 1 - end, 1 - start }; }
        bool operator==(const Axis&) const = default;
    };

    struct SampleKey {
        std::uint64_t sequence;
        unsigned width, height, sensor_width, sensor_height;
        Axis x, y;
        bool operator==(const SampleKey&) const = default;
    };
    SampleKey sampled_ { };

    void disconnect()
    {
        subscription_.reset();
        scanout_.reset();
        sensor_.reset();
        sampled_ = { };
        composed_.reset();
        std::lock_guard lock { signal_->mutex };
        ++signal_->subscription;
        signal_->pending.reset();
    }

    static bool ensure_surface(HostGraphicsDevice& graphics,
        std::shared_ptr<HostSurface>& surface, HostSurfaceKey key,
        std::uint32_t width, std::uint32_t height)
    {
        if (!surface || surface->descriptor().width != width ||
            surface->descriptor().height != height) {
            // The presentation thread restarts on a guest rotation. Its
            // scratch keys survive, but a new HostSurface starts at generation
            // one. Never compare it with the old image's upload generation.
            if (auto* renderer = dynamic_cast<GlesRenderer*>(&graphics))
                renderer->invalidate(key);
            surface = graphics.create_surface(
                key, { width, height, width * 4, surface_pixel_format_bgra,
                         PerfSurfaceKind::Scanout });
        }
        return bool(surface);
    }

    void sample(const CameraFrameView& frame, const CameraScanout& camera,
        unsigned width, unsigned height)
    {
        const auto& preview = camera.preview;
        const auto& src = camera.source;
        Axis x { double(src.x) / camera.width,
            (double(src.x) + src.width) / camera.width };
        Axis y { double(src.y) / camera.height,
            (double(src.y) + src.height) / camera.height };
        if (preview.mirror)
            x = { 1 - x.start, 1 - x.end };
        // Undo the blit's crop orientation, retaining any lens reflection.
        switch (preview.rotation) {
        case 90:
            std::swap(x, y);
            y = y.reversed();
            break;
        case 180:
            x = x.reversed();
            y = y.reversed();
            break;
        case 270:
            std::swap(x, y);
            x = x.reversed();
            break;
        }
        if (preview.crop_width && preview.crop_height) {
            const auto crop = [](Axis axis, unsigned offset, unsigned size,
                                  unsigned length) {
                return Axis { (offset + size * axis.start) / length,
                    (offset + size * axis.end) / length };
            };
            x = crop(x, preview.x, preview.crop_width, preview.width);
            y = crop(y, preview.y, preview.crop_height, preview.height);
        }
        // Recompose changed controls without decoding and uploading the
        // same exposure again. Compare the final crop in sensor coordinates.
        const SampleKey key { frame.sequence, width, height, preview.width,
            preview.height, x, y };
        if (key == sampled_)
            return;
        const auto scale = std::min(double(frame.width) / preview.width,
            double(frame.height) / preview.height);
        const auto index = [&](unsigned i, unsigned count, Axis axis,
                               unsigned sensor, unsigned host) {
            const auto t =
                axis.start + (i + 0.5) * (axis.end - axis.start) / count;
            return unsigned(std::clamp(host * 0.5 + (t - 0.5) * sensor * scale,
                0.0, double(host - 1)));
        };
        columns_.resize(width);
        row_.resize(width);
        uv_.resize(width);
        for (unsigned i = 0; i < width; ++i)
            columns_[i] = index(i, width, x, preview.width, frame.width);
        auto mapping = sensor_->map_cpu(true);
        auto pixels = std::span { mapping.frame().pixels };
        const auto* bytes =
            reinterpret_cast<const std::byte*>(frame.bytes.data());
        const auto* chroma = bytes + std::size_t(frame.width) * frame.height;
        for (unsigned j = 0; j < height; ++j) {
            const auto line = index(j, height, y, preview.height, frame.height);
            const auto* luma = bytes + line * frame.width;
            const auto* uv = chroma + (line / 2) * frame.width;
            for (unsigned i = 0; i < width; i += 2) {
                row_[i] = luma[columns_[i]];
                row_[i + 1] = luma[columns_[i + 1]];
                const auto pair = ((columns_[i] + columns_[i + 1]) / 2) & ~1U;
                uv_[i] = uv[pair];
                uv_[i + 1] = uv[pair + 1];
            }
            decode_nv12_row(
                row_.data(), uv_.data(), pixels.first(width), false);
            pixels = pixels.subspan(width);
        }
        sampled_ = key;
    }

    std::shared_ptr<NativeFrameSignal> signal_;
    HostSurfaceKey input_key_, output_key_;
    std::weak_ptr<CameraStreamLease> lease_;
    std::weak_ptr<const CameraScanout> scanout_;
    std::uint64_t sequence_ { };
    std::shared_ptr<void> subscription_;
    std::shared_ptr<HostSurface> sensor_, composed_;
    std::vector<unsigned> columns_;
    std::vector<std::byte> row_, uv_;
};

} // namespace ilemu
