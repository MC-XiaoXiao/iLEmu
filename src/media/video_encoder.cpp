// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "media/video_encoder.hpp"

#include <algorithm>
#include <array>
#include <atomic>

namespace ilemu {
namespace {
    std::atomic<H264EncoderFactory> encoder_factory;

    void append(std::vector<std::uint8_t>& destination,
        std::span<const std::uint8_t> nal, int length_bytes)
    {
        for (auto i = length_bytes - 1; i >= 0; --i)
            destination.push_back(
                static_cast<std::uint8_t>(nal.size() >> (8 * i)));
        destination.insert(destination.end(), nal.begin(), nal.end());
    }
} // namespace

void configure_h264_encoder(H264EncoderFactory factory)
{
    encoder_factory.store(factory);
}

H264EncoderFactory h264_encoder_factory() { return encoder_factory.load(); }

std::optional<EncodedVideoFrame> VideoEncoder::package(
    std::span<const std::uint8_t> bytes)
{
    constexpr std::array<std::uint8_t, 3> start { 0, 0, 1 };
    if (bytes.size() > 16U * 1024U * 1024U)
        return { };
    EncodedVideoFrame frame;
    bool picture = false;
    auto begin =
        std::search(bytes.begin(), bytes.end(), start.begin(), start.end());
    while (begin != bytes.end()) {
        begin += start.size();
        const auto next =
            std::search(begin, bytes.end(), start.begin(), start.end());
        auto end = next;
        while (end != begin && end[-1] == 0)
            --end;
        if (end == begin)
            return { };
        const std::span nal { begin, end };
        const auto type = nal.front() & 31U;
        if (type == 7 || type == 8) {
            if (nal.size() > 65535U)
                return { };
            auto& set = type == 7 ? sps_ : pps_;
            set.assign(nal.begin(), nal.end());
        } else if (type != 9) {
            picture |= type == 1 || type == 5;
            frame.sync |= type == 5;
            append(frame.sample, nal, 4);
        }
        begin = next;
    }
    if (!picture || sps_.size() < 4 || pps_.empty())
        return { };
    frame.configuration = { 1, sps_[1], sps_[2], sps_[3], 0xff, 0xe1 };
    append(frame.configuration, sps_, 2);
    frame.configuration.push_back(1);
    append(frame.configuration, pps_, 2);
    return frame;
}
} // namespace ilemu
