// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Parse local modem configuration commands for the offline baseband
// endpoint.

#pragma once

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

namespace ilemu::bsd::baseband_device {

inline constexpr std::uint32_t offline_mux_channel_capacity = 16;

// Local AT and basic CMUX control for an offline serial endpoint.
class OfflineControlPlane {
public:
    [[nodiscard]] std::vector<std::byte> consume(
        std::uint32_t channel, std::span<const std::byte> bytes);
    void reset();
    void reset(std::uint32_t channel);

private:
    struct AtLine {
        std::string consume(std::uint8_t character);
        std::string text;
        bool invalid {};
    };

    void consume_mux_byte(std::uint8_t byte, std::vector<std::byte>& response);
    void reply_to_frame(unsigned header_size, std::vector<std::byte>& response);
    void reply_to_mux_control(std::span<const std::uint8_t> payload,
        std::vector<std::byte>& response);
    void close_mux();

    std::map<std::uint32_t, AtLine> lines_;
    std::array<AtLine, offline_mux_channel_capacity + 1> mux_lines_;
    std::bitset<offline_mux_channel_capacity + 1> open_channels_;
    std::vector<std::uint8_t> frame_;
    bool mux_enabled_ {};
    bool have_flag_ {};
};

} // namespace ilemu::bsd::baseband_device
