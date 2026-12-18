// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "foundation/camera_input.hpp"
#include "foundation/camera_range.hpp"
#include "media/video_encoder.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

namespace ilemu {

// The ISP and the compression engine have independent clocks. Keep the
// compressed samples (not the sensor images) until the next guest callback.
class CameraEncoder {
public:
    struct Sample {
        EncodedVideoFrame frame;
        std::uint64_t timestamp_ns;
    };

private:
    struct Queue {
        std::mutex mutex;
        std::condition_variable changed;
        std::deque<CameraFrameSnapshot> pending;
        std::deque<Sample> output;
        bool stopping { }, failed { }, keyframe { };
        std::size_t bytes { };
    };

public:
    CameraEncoder(CameraPreview source, VideoEncoderConfig config,
        std::unique_ptr<VideoEncoder> codec)
        : source_(source)
        , config_(config)
        , codec_(std::move(codec))
    {
        const auto input = source.input.lock();
        if (!input || source.lease.expired())
            return;
        subscription_ = input->subscribe(source.facing,
            [q = queue_, lease = source.lease](CameraFrameSnapshot frame) {
                std::lock_guard lock { q->mutex };
                if (q->stopping || q->failed || lease.expired())
                    return;
                if (q->pending.size() == 2)
                    q->pending.pop_front();
                q->pending.push_back(std::move(frame));
                q->changed.notify_all();
            });
        {
            std::lock_guard lock { queue_->mutex };
            if (queue_->pending.empty()) {
                if (auto frame = input->acquire_latest(source.facing))
                    queue_->pending.push_back(std::move(frame));
            }
        }
        worker_ = std::thread([this] {
            try {
                run();
            } catch (...) {
                // A codec or scratch allocation failure must not terminate
                // the process. The next callback can encode the guest buffer.
            }
            std::lock_guard lock { queue_->mutex };
            queue_->pending.clear();
            queue_->failed = true;
            queue_->changed.notify_all();
        });
    }

    ~CameraEncoder()
    {
        subscription_.reset();
        {
            std::lock_guard lock { queue_->mutex };
            queue_->stopping = true;
            queue_->changed.notify_all();
        }
        if (worker_.joinable())
            worker_.join();
    }

    bool matches(const CameraPreview& preview) const
    {
        return !source_.lease.expired() &&
               !source_.lease.owner_before(preview.lease) &&
               !preview.lease.owner_before(source_.lease) &&
               source_.facing == preview.facing &&
               source_.width == preview.width &&
               source_.height == preview.height && source_.x == preview.x &&
               source_.y == preview.y &&
               source_.crop_width == preview.crop_width &&
               source_.crop_height == preview.crop_height;
    }

    std::vector<Sample> take(unsigned limit, bool keyframe)
    {
        auto& q = *queue_;
        std::unique_lock lock { q.mutex };
        q.keyframe |= keyframe;
        if (q.output.empty() && worker_.joinable())
            q.changed.wait_for(lock, std::chrono::milliseconds(100),
                [&] { return !q.output.empty() || q.failed; });
        std::vector<Sample> frames;
        while (!q.output.empty() && frames.size() < limit) {
            q.bytes -= q.output.front().frame.sample.size();
            frames.push_back(std::move(q.output.front()));
            q.output.pop_front();
        }
        q.changed.notify_all();
        return frames;
    }

private:
    // The host frame covers the complete readout. Match the integer crop
    // applied by the guest stabilization processor, on each plane's grid.
    std::span<const std::uint8_t> crop(const CameraFrameView& frame)
    {
        const auto w = config_.width, h = config_.height;
        const auto sw = frame.width, sh = frame.height;
        const auto scale =
            std::min(double(sw) / source_.width, double(sh) / source_.height);
        if (!config_.full_range && w == sw && h == sh && scale == 1 &&
            !source_.x && !source_.y)
            return frame.bytes;
        pixels_.resize(w * h * 3 / 2);
        for (unsigned plane = 0; plane < 2; ++plane) {
            const auto step = 1U << plane;
            const auto sample = [scale, step](unsigned i, unsigned host,
                                    unsigned sensor, unsigned offset) {
                const auto start = (host - sensor * scale) / 2 + offset * scale;
                return unsigned(std::clamp(start / step + (i + 0.5) * scale,
                    0.0, double(host / step - 1)));
            };
            columns_.resize(w >> plane);
            for (unsigned i = 0; i < columns_.size(); ++i)
                columns_[i] = step * sample(i, sw, source_.width, source_.x);
            for (unsigned y = 0; y < (h >> plane); ++y) {
                const auto* row = frame.bytes.data() + plane * sw * sh +
                                  sw * sample(y, sh, source_.height, source_.y);
                auto* out = pixels_.data() + plane * w * h + y * w;
                for (auto index : columns_) {
                    *out++ = row[index];
                    if (plane)
                        *out++ = row[index + 1];
                }
            }
        }
        if (config_.full_range) {
            auto samples = std::span { pixels_ };
            for (auto& y : samples.first(w * h))
                y = full_range_luma(y);
            for (auto& uv : samples.subspan(w * h))
                uv = full_range_chroma[uv];
        }
        return pixels_;
    }

    void run()
    {
        auto& q = *queue_;
        std::unique_lock lock { q.mutex };
        std::deque<std::uint64_t> timestamps;
        std::uint64_t last = 0;
        while (!q.stopping) {
            // A guest album or audio service can stall delivery for seconds.
            // Buffer at most 12 seconds of compressed video and cap its bytes
            // separately to keep memory bounded at high bit rates.
            if (q.output.size() >= 360 || q.bytes >= 20U * 1024U * 1024U ||
                (timestamps.empty() && q.pending.empty())) {
                q.changed.wait(lock);
                continue;
            }
            CameraFrameSnapshot frame;
            if (!q.pending.empty()) {
                frame = std::move(q.pending.front());
                q.pending.pop_front();
            }
            const bool submit = frame && frame->sequence > last;
            const bool key = submit && std::exchange(q.keyframe, false);
            lock.unlock();
            if (submit) {
                last = frame->sequence;
                if (!codec_->submit(crop(*frame), key))
                    return;
                timestamps.push_back(frame->timestamp_ns);
            }
            frame.reset();
            // Some devices need a second input before the first output
            // becomes available. Leave the producer free to deliver it.
            const bool wait = timestamps.size() >= 2;
            auto result = codec_->receive(wait);
            if (!result && wait)
                return;
            lock.lock();
            if (result) {
                q.bytes += result->sample.size();
                q.output.push_back({ std::move(*result), timestamps.front() });
                timestamps.pop_front();
                q.changed.notify_all();
            } else if (!timestamps.empty() && q.pending.empty() &&
                       !q.stopping) {
                q.changed.wait_for(lock, std::chrono::milliseconds(2));
            }
        }
    }

    CameraPreview source_;
    VideoEncoderConfig config_;
    std::unique_ptr<VideoEncoder> codec_;
    std::vector<std::uint8_t> pixels_;
    std::vector<unsigned> columns_;
    std::shared_ptr<Queue> queue_ = std::make_shared<Queue>();
    std::shared_ptr<void> subscription_;
    std::thread worker_;
};
} // namespace ilemu
