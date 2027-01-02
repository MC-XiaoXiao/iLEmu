// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Translate guest socket operations, addresses and errors to host
// networking APIs.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/kern/uipc_syscalls.c
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/kern/uipc_socket.c

#pragma once
#include <network/socket_receive_target.hpp>
#include <network/host_socket_events.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ilemu {

enum class HostNetworkPolicy : std::uint8_t {
    Disabled,
    Isolated,
    Loopback,
    Host,
};

[[nodiscard]] constexpr bool uses_host_sockets(HostNetworkPolicy policy)
{
    return policy == HostNetworkPolicy::Loopback || policy == HostNetworkPolicy::Host;
}

[[nodiscard]] std::optional<HostNetworkPolicy> parse_host_network_policy(
    std::string_view value);
[[nodiscard]] std::string_view host_network_policy_name(
    HostNetworkPolicy policy);
[[nodiscard]] std::optional<std::array<std::byte, 4>> parse_host_ipv4_resolver(
    std::string_view configuration);

enum class HostSocketStatus : std::uint8_t {
    Success,
    WouldBlock,
    Error,
};

class HostSocket;
class WifiState;

struct HostSocketCreateResult {
    std::shared_ptr<HostSocket> socket;
    std::uint32_t darwin_error { };
};

struct HostSocketResult {
    HostSocketStatus status { HostSocketStatus::Success };
    std::uint32_t darwin_error { };
    std::size_t transferred { };
    std::vector<std::byte> bytes;
    std::vector<std::byte> address;
    std::vector<std::byte> destination_address;
    // Virtual Darwin interface index (lo0=1, en0=2), never a host ifindex.
    std::optional<std::uint32_t> interface_index;
    std::optional<std::uint32_t> hop_limit;
    std::shared_ptr<HostSocket> accepted_socket;
    bool metadata_consumed {};
};

// Owns a non-blocking host socket while keeping every host ABI detail outside
// the compatibility kernel. Guest addresses are always Darwin sockaddr byte
// sequences; no host sockaddr object crosses this boundary.
class HostSocket {
public:
    static HostSocketCreateResult create(HostNetworkPolicy policy,
        std::uint32_t darwin_family, std::uint32_t darwin_type,
        std::uint32_t protocol, std::shared_ptr<const WifiState> wifi = { });

    ~HostSocket();
    HostSocket(const HostSocket&) = delete;
    HostSocket& operator=(const HostSocket&) = delete;

    [[nodiscard]] HostSocketResult connect(
        std::span<const std::byte> darwin_address);
    [[nodiscard]] HostSocketResult finish_connect();
    [[nodiscard]] HostSocketResult bind(
        std::span<const std::byte> darwin_address, bool virtual_loopback_address = false);
    [[nodiscard]] HostSocketResult listen(std::uint32_t backlog);
    [[nodiscard]] HostSocketResult accept();
    void restore_accept(HostSocketResult accepted);
    [[nodiscard]] std::size_t preserved_accept_count() const;
    [[nodiscard]] HostSocketResult send(std::span<const std::byte> bytes,
        std::span<const std::byte> darwin_destination = { });
    [[nodiscard]] HostSocketResult receive(
        std::size_t capacity, SocketReceiveTarget* target = nullptr, bool peek = false);
    [[nodiscard]] HostSocketResult set_option(std::uint32_t darwin_level,
        std::uint32_t darwin_option, std::span<const std::byte> value);
    [[nodiscard]] HostSocketResult local_address() const;
    [[nodiscard]] HostSocketResult peer_address() const;
    [[nodiscard]] HostSocketResult pending_bytes() const;
    [[nodiscard]] HostSocketResult socket_error();
    struct ConnectionStatus {
        bool connected {};
        bool disconnected {};
        bool read_closed {};
        bool write_closed {};
        std::uint32_t darwin_error {};
    };
    [[nodiscard]] ConnectionStatus connection_status();
    [[nodiscard]] HostSocketResult shutdown(std::uint32_t how);
    [[nodiscard]] bool readable() const;
    [[nodiscard]] bool writable() const;
    [[nodiscard]] std::uint8_t readiness() const;
    [[nodiscard]] std::shared_ptr<HostSocketEvents::Subscription> observe(
        std::uint8_t events) const;

    [[nodiscard]] HostNetworkPolicy policy() const { return policy_; }
    [[nodiscard]] std::uint32_t darwin_family() const { return darwin_family_; }
    [[nodiscard]] std::uint32_t darwin_type() const { return darwin_type_; }

private:
    enum class StreamState : std::uint8_t {
        Initial,
        Connecting,
        Connected,
        Disconnected,
        Listening,
    };

    HostSocket(int descriptor, HostNetworkPolicy policy,
        std::uint32_t darwin_family, std::uint32_t darwin_type,
        std::shared_ptr<const WifiState> wifi,
        StreamState stream_state = StreamState::Initial);

    [[nodiscard]] HostSocketResult receive_locked(std::size_t capacity, int flags);

    [[nodiscard]] HostSocketResult accept_locked();
    [[nodiscard]] int take_socket_error_locked();

    int descriptor_ { -1 };
    std::uint64_t event_resource_ {};
    mutable std::mutex accept_mutex_;
    std::unique_ptr<std::deque<HostSocketResult>> preserved_accepts_;
    bool listener_shutdown_ {};
    std::mutex receive_mutex_;
    bool receive_metadata_consumed_ {};
    HostNetworkPolicy policy_ { HostNetworkPolicy::Isolated };
    std::shared_ptr<const WifiState> wifi_;
    std::atomic<bool> peer_uses_wifi_ { false };
    std::uint32_t darwin_family_ { };
    std::uint32_t darwin_type_ { };
    std::atomic<StreamState> stream_state_ { StreamState::Initial };
    std::mutex connection_mutex_;
    int observed_error_ {};
    bool read_closed_ {}, write_closed_ {};
    std::atomic<bool> connected_to_dns_proxy_ { false };
    std::atomic<bool> sent_to_dns_proxy_ { false };
    bool presents_virtual_local_ipv4_address_ { };
    bool receive_destination_address_ { };
    bool receive_interface_ { };
    bool receive_hop_limit_ { };
};

} // namespace ilemu
