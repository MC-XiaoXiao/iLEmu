// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Model virtual serial-device attributes, buffered data and offline
// controller replies.

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <string_view>
#include <vector>

#include "kernel/darwin_tty_abi.hpp"

namespace ilemu::bsd::offline_serial_device {

// Local CSR controller setup on an H4 TTY without Bluetooth radio services.
inline constexpr std::string_view descriptor_kind { "offline-serial" };
inline constexpr std::string_view directory_name { "cu.bluetooth" };
inline constexpr unsigned device_minor = 4;
inline constexpr std::string_view reset_path { "/dev/btreset" };
inline constexpr std::string_view reset_descriptor_kind { "bluetooth-reset" };
inline constexpr unsigned reset_device_minor = 7;

class State {
public:
    [[nodiscard]] darwin::tty::Arm32Attributes attributes() const;
    void set_attributes(const darwin::tty::Arm32Attributes& attributes);

    [[nodiscard]] std::size_t write(std::span<const std::byte> bytes);
    [[nodiscard]] std::vector<std::byte> read(std::size_t maximum);
    [[nodiscard]] std::size_t pending_bytes() const;

private:
    friend class ResetOpenDescription;
    void retain_reset();
    void release_reset();

    enum class LinkState { Offline, Reset, Autobaud, NeedsHciReset, Ready, Asleep };
    void consume_autobaud_byte(std::byte value);
    void consume_h4_byte(std::byte value);

    mutable std::mutex mutex_;
    darwin::tty::Arm32Attributes attributes_ {
        darwin::tty::default_attributes()
    };
    LinkState link_state_ { LinkState::Offline };
    std::size_t reset_open_count_ {};
    std::size_t autobaud_prefix_ {};
    std::vector<std::byte> command_;
    std::deque<std::byte> receive_queue_;
};

class ResetOpenDescription {
public:
    explicit ResetOpenDescription(std::shared_ptr<State> device);
    ~ResetOpenDescription();
    ResetOpenDescription(const ResetOpenDescription&) = delete;
    ResetOpenDescription& operator=(const ResetOpenDescription&) = delete;

private:
    std::shared_ptr<State> device_;
};

[[nodiscard]] bool is_path(std::string_view candidate);

} // namespace ilemu::bsd::offline_serial_device
