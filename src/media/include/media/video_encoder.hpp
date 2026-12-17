// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace ilemu {

struct VideoEncoderConfig {
    std::uint32_t width, height;
    bool full_range;

    [[nodiscard]] bool valid() const
    {
        return width && height && !((width | height) & 1U) && width <= 1920 &&
               height <= 1920 && width * height <= 1920U * 1080U;
    }
};

struct EncodedVideoFrame {
    // AVCC sample and AVCDecoderConfigurationRecord for the guest movie writer.
    std::vector<std::uint8_t> sample;
    std::vector<std::uint8_t> configuration;
    bool sync { };
};

class VideoEncoder {
public:
    virtual ~VideoEncoder() = default;
    // Baseline, no frame reordering. A successful input always has one output.
    [[nodiscard]] virtual std::optional<EncodedVideoFrame> encode(
        std::span<const std::uint8_t> nv12, bool force_keyframe = false) = 0;

    // A pipelined encoder copies the input before returning from submit.
    // receive(false) polls the oldest outstanding access unit. A failed
    // blocking receive after a successful submit invalidates the session.
    [[nodiscard]] virtual bool pipelined() const { return false; }
    [[nodiscard]] virtual bool submit(std::span<const std::uint8_t>, bool)
    {
        return false;
    }
    [[nodiscard]] virtual std::optional<EncodedVideoFrame> receive(bool)
    {
        return { };
    }

protected:
    [[nodiscard]] std::optional<EncodedVideoFrame> package(
        std::span<const std::uint8_t> annex_b);

private:
    std::vector<std::uint8_t> sps_, pps_;
};

using H264EncoderFactory = std::unique_ptr<VideoEncoder> (*)(
    VideoEncoderConfig);
void configure_h264_encoder(H264EncoderFactory factory);
[[nodiscard]] H264EncoderFactory h264_encoder_factory();

} // namespace ilemu
