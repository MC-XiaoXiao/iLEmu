/* SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include "kernel/kernel_control.hpp"
#include "kernel/kernel_network.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <array>
#include <deque>
#include <optional>

namespace ilemu {

struct Arm64SocketDescription {
    struct EventFilter {
        std::uint32_t first_identifier { };
        std::array<std::uint32_t, 3> codes { };
    };
    struct SystemEvents {
        SystemEvents() = default;
        std::uint32_t next_identifier { };
        std::deque<EventFilter> filters;
    };

    std::uint32_t family { };
    std::uint32_t type { };
    OpenFileStatusFlags status { darwin::open_flag::read_write };
    bool pipe { };
    std::shared_ptr<HostSocket> host;
    std::shared_ptr<HostSocketEvents::Subscription> host_stream_events;
    std::shared_ptr<bsd::VirtualUdpSocket> udp;
    std::shared_ptr<bsd::IsolatedStreamSocket> isolated_stream;
    std::optional<SocketPairEndpoint> local_endpoint;
    std::weak_ptr<Arm64SocketDescription> datagram_peer;
    std::deque<std::vector<std::byte>> local_datagrams;
    std::uint64_t datagram_generation { };
    // A peer may enqueue before accept, or close via the last SCM_RIGHTS
    // reference. Both endpoints therefore observe the pair lifetime.
    [[nodiscard]] std::uint64_t io_generation() const
    {
        if (local_endpoint)
            return local_endpoint->description->lifetime->readiness_generation.load(std::memory_order_acquire);
        // A bound but non-listening socket may subsequently connect.
        // Keep the two counters distinct even when both start at one.
        if (unix_listener)
            return unix_listener->readiness_generation->load(std::memory_order_acquire) |
                (std::uint64_t { 1 } << 63);
        return 0;
    }

    std::shared_ptr<SocketOptions> options { std::make_shared<SocketOptions>() };
    std::shared_ptr<KernelSharedState::UnixListener> unix_listener;
    std::vector<std::byte> local_address;
    std::vector<std::byte> peer_address;
    std::optional<std::string> local_guest_path;
    std::optional<std::string> peer_guest_path;
    std::optional<SystemEvents> system_events;
    std::unique_ptr<bsd::kernel_control::Endpoint> control;
};

} // namespace ilemu
