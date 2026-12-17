// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "host/video_encoder.hpp"
#include "media/video_encoder.hpp"

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#include <algorithm>
#include <cstring>

namespace ilemu {
namespace {
    constexpr auto mime = "video/avc";
    constexpr int nv12 = 21; // COLOR_FormatYUV420SemiPlanar
    using Format =
        std::unique_ptr<AMediaFormat, decltype(&AMediaFormat_delete)>;

    class AndroidVideoEncoder final : public VideoEncoder {
    public:
        static std::unique_ptr<VideoEncoder> create(VideoEncoderConfig config)
        {
            if (!config.valid())
                return { };
            // Performance hints are optional. A codec can reject a higher
            // operating point even when it supports the actual frame rate.
            if (auto realtime = open(config, true))
                return realtime;
            return open(config, false);
        }

    private:
        static std::unique_ptr<VideoEncoder> open(
            VideoEncoderConfig config, bool realtime)
        {
            auto result = std::make_unique<AndroidVideoEncoder>();
            Format format { AMediaFormat_new(), AMediaFormat_delete };
            if (!result->codec_ || !format)
                return { };
            const auto pixels = config.width * config.height;
            result->size_ = pixels * 3U / 2U;
            AMediaFormat_setString(format.get(), AMEDIAFORMAT_KEY_MIME, mime);
            AMediaFormat_setInt32(format.get(), AMEDIAFORMAT_KEY_WIDTH,
                static_cast<std::int32_t>(config.width));
            AMediaFormat_setInt32(format.get(), AMEDIAFORMAT_KEY_HEIGHT,
                static_cast<std::int32_t>(config.height));
            AMediaFormat_setInt32(
                format.get(), AMEDIAFORMAT_KEY_COLOR_FORMAT, nv12);
            AMediaFormat_setInt32(
                format.get(), AMEDIAFORMAT_KEY_FRAME_RATE, 30);
            AMediaFormat_setInt32(
                format.get(), AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 1);
            AMediaFormat_setInt32(format.get(), AMEDIAFORMAT_KEY_BIT_RATE,
                static_cast<std::int32_t>(
                    std::clamp(pixels * 5U, 256000U, 12000000U)));
            if (realtime) {
                // Reserve headroom for bursts without changing the media
                // timeline. The guest still owns sample timing.
                AMediaFormat_setInt32(format.get(), "priority", 0);
                AMediaFormat_setFloat(format.get(), "operating-rate", 60.0f);
                AMediaFormat_setInt32(format.get(), "latency", 0);
            }
            // AVC Baseline. OMX requires an explicit level with the profile.
            AMediaFormat_setInt32(format.get(), "profile", 1);
            AMediaFormat_setInt32(format.get(), "level",
                pixels <= 640U * 480U    ? 0x100
                : pixels <= 1280U * 720U ? 0x200
                                         : 0x800);
            AMediaFormat_setInt32(
                format.get(), "color-range", config.full_range ? 1 : 2);
            if (AMediaCodec_configure(result->codec_.get(), format.get(),
                    nullptr, nullptr,
                    AMEDIACODEC_CONFIGURE_FLAG_ENCODE) != AMEDIA_OK ||
                AMediaCodec_start(result->codec_.get()) != AMEDIA_OK)
                return { };
            return result;
        }

        std::optional<EncodedVideoFrame> encode(
            std::span<const std::uint8_t> frame, bool force_keyframe) override
        {
            if (submitted_ != received_ || !submit(frame, force_keyframe))
                return { };
            return receive(true);
        }

        bool pipelined() const override { return true; }

        bool submit(
            std::span<const std::uint8_t> frame, bool force_keyframe) override
        {
            auto* codec = codec_.get();
            if (!codec || frame.size() != size_)
                return false;
            if (force_keyframe && submitted_) {
                Format params { AMediaFormat_new(), AMediaFormat_delete };
                if (!params)
                    return false;
                AMediaFormat_setInt32(params.get(), "request-sync", 0);
                if (AMediaCodec_setParameters(codec, params.get()) != AMEDIA_OK)
                    return false;
            }
            const auto index = AMediaCodec_dequeueInputBuffer(codec, 100000);
            if (index < 0)
                return false;
            std::size_t capacity = 0;
            const auto input = static_cast<std::size_t>(index);
            auto* data = AMediaCodec_getInputBuffer(codec, input, &capacity);
            if (!data || capacity < size_)
                return false;
            std::memcpy(data, frame.data(), size_);
            if (AMediaCodec_queueInputBuffer(codec, input, 0, size_,
                    timestamp(submitted_), 0) != AMEDIA_OK)
                return false;
            ++submitted_;
            return true;
        }

        std::optional<EncodedVideoFrame> receive(bool wait) override
        {
            if (!codec_ || received_ == submitted_)
                return { };
            auto* codec = codec_.get();
            for (unsigned event = 0; event < 8; ++event) {
                AMediaCodecBufferInfo info { };
                const auto out = AMediaCodec_dequeueOutputBuffer(
                    codec, &info, wait ? 250000 : 0);
                if (out == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED ||
                    out == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED)
                    continue;
                if (out < 0) {
                    if (out != AMEDIACODEC_INFO_TRY_AGAIN_LATER || wait)
                        codec_.reset();
                    return { };
                }
                std::size_t capacity = 0;
                const auto index_out = static_cast<std::size_t>(out);
                const auto* buffer =
                    AMediaCodec_getOutputBuffer(codec, index_out, &capacity);
                const auto offset = static_cast<std::size_t>(info.offset);
                const auto size = static_cast<std::size_t>(info.size);
                // Keep configuration and partial buffers across nonblocking
                // polls. Do not pair a later frame with a dropped input.
                const bool config =
                    info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG;
                const bool valid =
                    buffer && info.offset >= 0 && info.size > 0 &&
                    offset <= capacity && size <= capacity - offset &&
                    output_.size() + size <= 16U * 1024U * 1024U &&
                    (config ||
                        info.presentationTimeUs ==
                            static_cast<std::int64_t>(timestamp(received_)));
                if (valid)
                    output_.insert(
                        output_.end(), buffer + offset, buffer + offset + size);
                AMediaCodec_releaseOutputBuffer(codec, index_out, false);
                if (!valid) {
                    codec_.reset();
                    return { };
                }
                if (config ||
                    (info.flags & AMEDIACODEC_BUFFER_FLAG_PARTIAL_FRAME))
                    continue;
                auto frame = package(output_);
                output_.clear();
                if (frame)
                    ++received_;
                else
                    codec_.reset();
                return frame;
            }
            return { };
        }

        static std::uint64_t timestamp(std::uint64_t frame)
        {
            return frame * 1000000 / 30;
        }

        std::unique_ptr<AMediaCodec, decltype(&AMediaCodec_delete)> codec_ {
            AMediaCodec_createEncoderByType(mime), AMediaCodec_delete
        };
        std::size_t size_ { };
        std::uint64_t submitted_ { }, received_ { };
        std::vector<std::uint8_t> output_;
    };
} // namespace

void register_host_video_encoder()
{
    configure_h264_encoder(&AndroidVideoEncoder::create);
}
} // namespace ilemu
