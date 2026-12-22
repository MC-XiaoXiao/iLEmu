// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Implement virtual serial attributes, buffered reads and offline
// controller replies.

#include "kernel/offline_serial_device.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <mutex>
#include <utility>

namespace ilemu::bsd::offline_serial_device {
namespace {

    constexpr std::byte h4_command_packet { 0x01 };
    constexpr std::byte h4_event_packet { 0x04 };
    constexpr std::byte command_complete_event { 0x0e };
    constexpr std::byte hardware_error_event { 0x10 };
    constexpr std::byte vendor_event { 0xff };
    constexpr std::byte csr_bccmd_channel { 0xc2 };
    constexpr std::byte success_status { 0x00 };
    constexpr std::byte hardware_failure_status { 0x03 };
    constexpr std::byte bccmd_unknown_variable_status { 0x01 };
    constexpr std::size_t command_header_size = 4;
    constexpr std::size_t maximum_command_size = 259;
    // CSR UART Baud Rate Adaptation (bcore-me-019Pd), H4 recovery. This
    // synchronisation pattern is the one sent by the original BlueTool.
    constexpr std::array autobaud_pattern {
        std::byte { 0xaa }, std::byte { 0x55 }, std::byte { 0xa5 }, std::byte { 0x5a },
        std::byte { 0xa0 }, std::byte { 0x50 }, std::byte { 0xaf }, std::byte { 0x5f },
        std::byte { 0xfa }, std::byte { 0xf5 }, std::byte { 0x8a }, std::byte { 0x85 },
        std::byte { 0x11 }, std::byte { 0x66 }, std::byte { 0x77 }, std::byte { 0x99 },
    };

} // namespace

darwin::tty::Arm32Attributes State::attributes() const
{
    const std::lock_guard lock { mutex_ };
    return attributes_;
}

void State::set_attributes(const darwin::tty::Arm32Attributes& attributes)
{
    const std::lock_guard lock { mutex_ };
    attributes_ = attributes;
}

ResetOpenDescription::ResetOpenDescription(std::shared_ptr<State> device)
    : device_(std::move(device))
{
    device_->retain_reset();
}

ResetOpenDescription::~ResetOpenDescription()
{
    device_->release_reset();
}

void State::retain_reset()
{
    const std::lock_guard lock { mutex_ };
    if (reset_open_count_++ != 0)
        return;
    link_state_ = LinkState::Reset;
    autobaud_prefix_ = 0;
    command_.clear();
    receive_queue_.clear();
}

void State::release_reset()
{
    const std::lock_guard lock { mutex_ };
    if (--reset_open_count_ == 0)
        link_state_ = LinkState::Autobaud;
}

std::size_t State::write(std::span<const std::byte> bytes)
{
    const std::lock_guard lock { mutex_ };
    if (link_state_ == LinkState::Reset)
        return bytes.size();
    for (const auto byte : bytes) {
        if (link_state_ == LinkState::Autobaud)
            consume_autobaud_byte(byte);
        else
            consume_h4_byte(byte);
    }
    return bytes.size();
}

std::vector<std::byte> State::read(std::size_t maximum)
{
    const std::lock_guard lock { mutex_ };
    const auto count = std::min(maximum, receive_queue_.size());
    std::vector<std::byte> bytes;
    bytes.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        bytes.push_back(receive_queue_.front());
        receive_queue_.pop_front();
    }
    return bytes;
}

std::size_t State::pending_bytes() const
{
    const std::lock_guard lock { mutex_ };
    return receive_queue_.size();
}

void State::consume_autobaud_byte(std::byte value)
{
    if (value != autobaud_pattern[autobaud_prefix_]) {
        autobaud_prefix_ = value == autobaud_pattern.front() ? 1U : 0U;
        return;
    }
    if (++autobaud_prefix_ != autobaud_pattern.size())
        return;
    constexpr std::array response { h4_event_packet, hardware_error_event,
        std::byte { 0x01 }, std::byte { 0xfe } };
    receive_queue_.insert(receive_queue_.end(), response.begin(), response.end());
    link_state_ = LinkState::NeedsHciReset;
}

void State::consume_h4_byte(std::byte value)
{
    if (link_state_ == LinkState::Asleep)
        link_state_ = LinkState::Ready;
    if (command_.empty()) {
        if (value == h4_command_packet) {
            command_.push_back(value);
        }
        return;
    }

    command_.push_back(value);
    if (command_.size() < command_header_size) {
        return;
    }
    const auto parameter_length = std::to_integer<std::uint8_t>(command_[3]);
    const auto command_size = command_header_size + parameter_length;
    if (command_size > maximum_command_size || command_.size() > command_size) {
        command_.clear();
        return;
    }
    if (command_.size() != command_size) {
        return;
    }

    const auto csr_bccmd = command_[1] == std::byte { 0x00 } &&
                           command_[2] == std::byte { 0xfc } &&
                           parameter_length >= 11 &&
                           command_[4] == csr_bccmd_channel;
    if (csr_bccmd) {
        const auto word = [&](std::size_t offset) {
            return std::to_integer<unsigned>(command_[offset]) |
                (std::to_integer<unsigned>(command_[offset + 1]) << 8U);
        };
        // CSR BlueCore Radiotest command: only the local deep sleep operation
        // is supported. Keep radio tests and all other BCCMD variables offline.
        const bool sleep = link_state_ == LinkState::Ready &&
            parameter_length == 19 && word(5) == 2 && word(7) == 9 &&
            word(11) == 0x5004 && word(13) == 0 && word(15) == 10 &&
            std::all_of(command_.begin() + 17, command_.end(),
                [](std::byte byte) { return byte == std::byte {}; });
        std::vector<std::byte> response(3U + parameter_length);
        response[0] = h4_event_packet;
        response[1] = vendor_event;
        response[2] = static_cast<std::byte>(parameter_length);
        response[3] = csr_bccmd_channel;
        response[4] = static_cast<std::byte>(
            std::to_integer<std::uint8_t>(command_[5]) + 1U);
        for (std::size_t index = 2; index < parameter_length; ++index) {
            response[3U + index] = command_[4U + index];
        }
        response[12] = sleep ? success_status : bccmd_unknown_variable_status;
        response[13] = std::byte { 0x00 };
        receive_queue_.insert(
            receive_queue_.end(), response.begin(), response.end());
        if (sleep)
            link_state_ = LinkState::Asleep;
    } else {
        const bool reset = command_[1] == std::byte { 0x03 } &&
            command_[2] == std::byte { 0x0c } && parameter_length == 0 &&
            (link_state_ == LinkState::NeedsHciReset || link_state_ == LinkState::Ready);
        const std::array response { h4_event_packet, command_complete_event,
            std::byte { 0x04 }, std::byte { 0x01 }, command_[1], command_[2],
            reset ? success_status : hardware_failure_status };
        receive_queue_.insert(
            receive_queue_.end(), response.begin(), response.end());
        if (reset)
            link_state_ = LinkState::Ready;
    }
    command_.clear();
}

bool is_path(std::string_view candidate)
{
    // This is the stable hardware ABI exposed by the device family, not a
    // process or firmware-version check.
    return candidate == "/dev/cu.bluetooth";
}

} // namespace ilemu::bsd::offline_serial_device
