// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Model named PF_SYSTEM control endpoints and their peer identities.

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ilemu {
struct KernelSharedState;
}

namespace ilemu::bsd::kernel_control {

inline constexpr std::string_view descriptor_kind { "system-control-socket" };
inline constexpr std::string_view ip_interface_name { "com.apple.ipif" };
inline constexpr std::uint32_t ip_interface_identifier = 1;
inline constexpr std::string_view statistics_name { "com.apple.network.statistics" };
inline constexpr std::uint32_t statistics_identifier = 2;
inline constexpr std::string_view source_name { "com.apple.netsrc" };
inline constexpr std::uint32_t source_identifier = 3;

struct Address {
    std::uint32_t identifier { };
    std::uint32_t unit { };
};

struct Endpoint {
    explicit Endpoint(std::uint32_t type) : socket_type(type) { }
    std::mutex mutex;
    std::uint32_t socket_type { };
    std::optional<Address> peer;
    std::uint64_t transmitted_bytes { };
    // The open description owns the datagrams. All providers obey the same
    // receive limit and share the queue across dup, fork and descriptor
    // passing.
    std::uint64_t read_generation { };
    [[nodiscard]] std::span<const std::byte> next() const;
    void consume();
    [[nodiscard]] std::uint32_t pending_bytes() const { return queued_bytes_; }
    [[nodiscard]] std::uint32_t send(std::span<const std::byte> bytes,
        KernelSharedState& state, bool privileged);
    [[nodiscard]] std::uint32_t send_statistics(
        std::span<const std::byte> request, bool privileged);
    [[nodiscard]] std::uint32_t select_source(
        std::span<const std::byte> request, const KernelSharedState& state);

private:
    static constexpr std::uint32_t receive_space = 8192; // CTL_RECVSIZE
    [[nodiscard]] std::uint32_t enqueue(std::vector<std::byte> reply);
    bool sysinfo_subscribed_ { };
    std::deque<std::vector<std::byte>> replies_;
    std::uint32_t queued_bytes_ { };
};

[[nodiscard]] std::optional<std::uint32_t> identifier_for_name(
    std::string_view name);
[[nodiscard]] std::optional<std::string_view> name_for_identifier(
    std::uint32_t identifier);

} // namespace ilemu::bsd::kernel_control
