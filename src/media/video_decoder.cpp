// SPDX-License-Identifier: GPL-3.0-or-later

#include "media/video_decoder.hpp"

#include <atomic>

namespace ilemu {
namespace {
    std::atomic<H264DecoderFactory> decoder_factory;
}

void configure_h264_decoder(H264DecoderFactory factory)
{
    decoder_factory.store(factory);
}

H264DecoderFactory h264_decoder_factory() { return decoder_factory.load(); }
} // namespace ilemu
