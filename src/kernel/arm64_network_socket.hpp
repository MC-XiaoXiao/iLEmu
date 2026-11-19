/* SPDX-License-Identifier: MPL-2.0 */

#pragma once

#include "kernel/kernel_network.hpp"
#include "kernel/kernel_shared_state.hpp"

namespace ilemu {

struct Arm64SocketDescription {
    std::uint32_t family { };
    std::uint32_t type { };
    std::uint32_t status { darwin::open_flag::read_write };
    std::shared_ptr<HostSocket> host;
    std::shared_ptr<bsd::VirtualUdpSocket> udp;
    std::shared_ptr<bsd::IsolatedStreamSocket> isolated_stream;
    std::optional<SocketPairEndpoint> local_endpoint;
    std::weak_ptr<Arm64SocketDescription> datagram_peer;
    std::deque<std::vector<std::byte>> local_datagrams;
    std::uint64_t datagram_generation { };
    SocketOptions options;
};

} // namespace ilemu
