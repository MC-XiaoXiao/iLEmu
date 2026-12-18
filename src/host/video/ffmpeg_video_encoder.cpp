// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "host/video_encoder.hpp"
#include "media/video_encoder.hpp"

#if defined(ILEMU_HAS_FFMPEG)
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
}

#include <algorithm>
#include <cstring>

namespace ilemu {
namespace {
    void free_context(AVCodecContext* value) { avcodec_free_context(&value); }
    void free_frame(AVFrame* value) { av_frame_free(&value); }
    void free_packet(AVPacket* value) { av_packet_free(&value); }

    class FfmpegVideoEncoder final : public VideoEncoder {
    public:
        static std::unique_ptr<VideoEncoder> create(VideoEncoderConfig config)
        {
            const auto* codec = avcodec_find_encoder_by_name("libx264");
            if (!codec || !config.valid())
                return { };
            auto result = std::make_unique<FfmpegVideoEncoder>(codec);
            if (!result->context_ || !result->frame_ || !result->packet_)
                return { };
            auto& context = *result->context_;
            context.width = static_cast<int>(config.width);
            context.height = static_cast<int>(config.height);
            context.pix_fmt = AV_PIX_FMT_NV12;
            context.color_range =
                config.full_range ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
            context.time_base = { 1, 30 };
            context.framerate = { 30, 1 };
            context.gop_size = 30;
            context.max_b_frames = 0;
            context.thread_count = 2;
            context.bit_rate = std::clamp(
                config.width * config.height * 5U, 256000U, 12000000U);
            av_opt_set(context.priv_data, "preset", "ultrafast", 0);
            av_opt_set(context.priv_data, "tune", "zerolatency", 0);
            av_opt_set(context.priv_data, "profile", "baseline", 0);
            av_opt_set_int(context.priv_data, "forced-idr", 1, 0);
            if (avcodec_open2(&context, codec, nullptr) < 0)
                return { };
            auto& frame = *result->frame_;
            frame.format = context.pix_fmt;
            frame.width = context.width;
            frame.height = context.height;
            frame.color_range = context.color_range;
            if (av_frame_get_buffer(&frame, 32) < 0)
                return { };
            return result;
        }

        explicit FfmpegVideoEncoder(const AVCodec* codec)
            : context_ { avcodec_alloc_context3(codec), free_context }
        {
        }

        std::optional<EncodedVideoFrame> encode(
            std::span<const std::uint8_t> nv12, bool force_keyframe) override
        {
            auto& frame = *frame_;
            const auto width = static_cast<std::size_t>(frame.width);
            if (nv12.size() !=
                    width * static_cast<std::size_t>(frame.height) * 3U / 2U ||
                av_frame_make_writable(&frame) < 0)
                return { };
            for (int plane = 0; plane < 2; ++plane) {
                for (int row = 0; row < (frame.height >> plane); ++row) {
                    std::memcpy(frame.data[plane] + row * frame.linesize[plane],
                        nv12.data(), width);
                    nv12 = nv12.subspan(width);
                }
            }
            frame.pict_type =
                force_keyframe ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
            frame.pts = submitted_++;
            if (avcodec_send_frame(context_.get(), &frame) < 0 ||
                avcodec_receive_packet(context_.get(), packet_.get()) < 0)
                return { };
            auto output =
                package({ packet_->data, std::size_t(packet_->size) });
            av_packet_unref(packet_.get());
            return output;
        }

    private:
        std::unique_ptr<AVCodecContext, decltype(&free_context)> context_;
        std::unique_ptr<AVFrame, decltype(&free_frame)> frame_ {
            av_frame_alloc(), free_frame
        };
        std::unique_ptr<AVPacket, decltype(&free_packet)> packet_ {
            av_packet_alloc(), free_packet
        };
        std::int64_t submitted_ { };
    };
} // namespace
} // namespace ilemu
#endif

namespace ilemu {
void register_host_video_encoder()
{
#if defined(ILEMU_HAS_FFMPEG)
    if (avcodec_find_encoder_by_name("libx264"))
        configure_h264_encoder(&FfmpegVideoEncoder::create);
#endif
}
} // namespace ilemu
