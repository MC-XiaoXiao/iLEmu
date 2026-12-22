// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Parse local modem configuration commands for the offline baseband
// endpoint.

#include "kernel/offline_baseband_control.hpp"

#include <algorithm>
#include <cctype>
#include <string_view>
#include <utility>

namespace ilemu::bsd::baseband_device {
namespace {

    constexpr std::size_t maximum_command_size = 256U;
    constexpr std::size_t maximum_basic_payload = 1500U;
    constexpr std::uint8_t flag = 0xf9;
    constexpr std::uint8_t address_extension = 0x01;
    constexpr std::uint8_t command_bit = 0x02;
    constexpr std::uint8_t poll_final = 0x10;
    constexpr std::uint8_t sabm = 0x2f;
    constexpr std::uint8_t ua = 0x63;
    constexpr std::uint8_t disc = 0x43;
    constexpr std::uint8_t dm = 0x0f;
    constexpr std::uint8_t uih = 0xef;
    constexpr std::uint8_t modem_status = 0xe3;
    constexpr std::uint8_t power_saving = 0x43;
    constexpr std::uint8_t close_down = 0xc3;
    constexpr std::uint8_t unsupported_command = 0x11;
    constexpr std::string_view basic_mode_command { "AT+CMUX=0,0,0,1500" };
    constexpr std::string_view success_response { "\r\nOK\r\n" };
    constexpr std::string_view error_response { "\r\nERROR\r\n" };

    // TS 27.010 §5.2 and Annex B. UIH covers only the header, including length.
    std::uint8_t checksum(std::span<const std::uint8_t> bytes)
    {
        unsigned fcs = 0xff;
        for (auto byte : bytes) {
            fcs ^= byte;
            for (unsigned bit = 0; bit < 8; ++bit)
                fcs = (fcs >> 1U) ^ ((fcs & 1U) ? 0xe0U : 0U);
        }
        return static_cast<std::uint8_t>(0xffU - fcs);
    }

    void append_frame(std::vector<std::byte>& response, std::uint8_t address,
        std::uint8_t control, std::span<const std::byte> payload = {})
    {
        // Local replies fit in the one-octet length field.
        const std::array header { address, control,
            static_cast<std::uint8_t>((payload.size() << 1U) | 1U) };
        response.push_back(std::byte { flag });
        for (const auto byte : header)
            response.push_back(std::byte { byte });
        response.insert(response.end(), payload.begin(), payload.end());
        response.push_back(std::byte { checksum(header) });
        response.push_back(std::byte { flag });
    }

    std::span<const std::byte> text_bytes(std::string_view text)
    {
        return std::as_bytes(std::span(text));
    }

} // namespace

std::string OfflineControlPlane::AtLine::consume(std::uint8_t character)
{
    if (character == '\r' || character == '\n') {
        if (std::exchange(invalid, false))
            text.clear();
        return std::exchange(text, {});
    }
    if (character < 0x20U || character > 0x7eU ||
        text.size() == maximum_command_size)
        invalid = true;
    if (!invalid)
        text.push_back(static_cast<char>(std::toupper(character)));
    return {};
}

std::vector<std::byte> OfflineControlPlane::consume(
    std::uint32_t channel, std::span<const std::byte> bytes)
{
    std::vector<std::byte> response;
    for (const auto byte : bytes) {
        const auto character = std::to_integer<std::uint8_t>(byte);
        if (channel == 0 && mux_enabled_) {
            consume_mux_byte(character, response);
            continue;
        }
        const auto command = lines_[channel].consume(character);
        if (!command.starts_with("AT"))
            continue;
        const bool enter_mux = channel == 0 && command == basic_mode_command;
        const auto reply = text_bytes(!enter_mux && command.starts_with("AT+CMUX")
                ? error_response : success_response);
        response.insert(response.end(), reply.begin(), reply.end());
        if (enter_mux)
            mux_enabled_ = true;
    }
    return response;
}

void OfflineControlPlane::consume_mux_byte(
    std::uint8_t byte, std::vector<std::byte>& response)
{
    if (!have_flag_ || (frame_.empty() && byte == flag)) {
        have_flag_ = byte == flag;
        return;
    }
    frame_.push_back(byte);
    if (frame_.size() < 3)
        return;
    const bool extended = (frame_[2] & 1U) == 0;
    const unsigned header_size = extended ? 4U : 3U;
    if (frame_.size() < header_size)
        return;
    const auto length = (frame_[2] >> 1U) |
        (extended ? static_cast<unsigned>(frame_[3]) << 7U : 0U);
    if (length <= maximum_basic_payload &&
        frame_.size() < header_size + length + 2U)
        return;
    if (length <= maximum_basic_payload && byte == flag)
        reply_to_frame(header_size, response);
    frame_.clear();
    have_flag_ = mux_enabled_ && byte == flag;
}

void OfflineControlPlane::reply_to_frame(
    unsigned header_size, std::vector<std::byte>& response)
{
    const auto address = frame_[0];
    if ((address & (address_extension | command_bit)) !=
        (address_extension | command_bit))
        return;
    const auto control = frame_[1] & ~poll_final;
    if (checksum(std::span(frame_).first(control == uih
            ? header_size : frame_.size() - 2)) != frame_[frame_.size() - 2])
        return;
    const auto channel = static_cast<unsigned>(address >> 2U);
    const bool open = channel < open_channels_.size() && open_channels_[channel];
    const auto payload = std::span(frame_).subspan(header_size,
        frame_.size() - header_size - 2U);

    if (control == sabm || control == disc) {
        if (!payload.empty())
            return;
        const bool accepted = control == sabm
            ? channel == 0 || (channel < open_channels_.size() && open_channels_[0])
            : open;
        append_frame(response, address, static_cast<std::uint8_t>(
            (accepted ? ua : dm) | (frame_[1] & poll_final)));
        if (!accepted)
            return;
        open_channels_[channel] = control == sabm;
        if (control == disc) {
            mux_lines_[channel] = {};
            if (channel == 0)
                close_mux();
        }
        return;
    }
    if (control != uih)
        return;
    if (!open) {
        append_frame(response, address, dm);
        return;
    }
    if (channel == 0) {
        reply_to_mux_control(payload, response);
        return;
    }
    for (auto byte : payload) {
        const auto command = mux_lines_[channel].consume(byte);
        if (!command.starts_with("AT"))
            continue;
        // A local command session is available on the DLC. Dialling, radio
        // queries and packet data have no modem peer.
        const bool local = command == "AT" || command == "ATE0" ||
            command.starts_with("AT+CMEE=") || command.starts_with("AT+CSCS=");
        append_frame(response, static_cast<std::uint8_t>(address & ~command_bit), uih,
            text_bytes(local ? success_response : error_response));
    }
}

void OfflineControlPlane::reply_to_mux_control(std::span<const std::uint8_t> payload,
    std::vector<std::byte>& response)
{
    // DLCI 0 carries separate command/response bits in the message type.
    while (payload.size() >= 2U && (payload[0] & address_extension) != 0 &&
        (payload[1] & 1U) != 0) {
        const auto type = payload[0];
        const auto length = (payload[1] >> 1U) + 2U;
        if (length > payload.size())
            return;
        const auto command = payload.first(length);
        payload = payload.subspan(length);
        if ((type & command_bit) == 0)
            continue;

        const bool supported = (type == modem_status && (length == 4U || length == 5U)) ||
            ((type == power_saving || type == close_down) && length == 2U);
        if (!supported) {
            const std::array reply { unsupported_command, std::uint8_t { 3 }, type };
            append_frame(response, address_extension, uih, std::as_bytes(std::span(reply)));
            continue;
        }
        // Acknowledge the peer's MSC without originating any signal changes.
        std::array<std::uint8_t, 5> reply {};
        std::copy(command.begin(), command.end(), reply.begin());
        reply[0] &= ~command_bit;
        append_frame(response, address_extension, uih,
            std::as_bytes(std::span(reply).first(length)));
        if (type == close_down) {
            close_mux();
            return;
        }
    }
}

void OfflineControlPlane::close_mux()
{
    mux_enabled_ = false;
    open_channels_.reset();
    mux_lines_ = {};
}

void OfflineControlPlane::reset()
{
    close_mux();
    lines_.clear();
    frame_.clear();
    have_flag_ = false;
}

void OfflineControlPlane::reset(std::uint32_t channel)
{
    lines_.erase(channel);
    if (channel == 0) {
        frame_.clear();
        have_flag_ = false;
    }
}

} // namespace ilemu::bsd::baseband_device
