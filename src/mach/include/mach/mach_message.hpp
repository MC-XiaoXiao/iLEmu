// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
#include "mach/mach_namespace.hpp"
#include "mach/task_importance.hpp"
#include "mach/xnu_qos_policy.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace ilemu {

// ipc_kmsg keeps the sender's requested QoS separate from the override that
// protects earlier messages in the same FIFO (XNU ipc_kmsg_enqueue_qos).
struct MachMessageQos {
    XnuQosTier requested { };
    XnuQosTier override_tier { };
};

struct PendingMachReceive {
    std::uint32_t message_address { };
    std::uint32_t receive_size { };
    std::uint32_t receive_name { };
    std::uint32_t options { };
    std::size_t processor { };
    std::optional<std::uint64_t> deadline;
    // mach_msg resolves the task-local name when the receive starts, then
    // blocks on the ipc object rather than looking up the name on completion.
    std::optional<std::uint32_t> receive_object;
    // Preserve whether the initial lookup selected a port set. A direct waiter
    // that later joins a set remains attached to its port object, whereas a
    // waiter that started on a port set continues to use that set object after
    // its name is renamed.
    bool receive_is_port_set { };
    // XNU places a blocked receiver into a FIFO wait queue. Keep the insertion
    // order so a port linked to more than one port set wakes the same waiter
    // that ipc_mqueue_post would select, rather than whichever emulated CPU is
    // polled first.
    std::uint64_t wait_queue_sequence { };
    bool hid_delivery { };
};

struct MachMessage {
    struct ReceivePointerFixup {
        std::uint32_t value_offset { };
        std::uint32_t target_offset { };
    };
    struct OolPayload {
        std::uint32_t descriptor_offset { };
        std::vector<std::byte> bytes;
    };
    struct PortTransfer {
        std::uint32_t descriptor_offset { };
        std::uint32_t sender_name { };
        std::optional<std::uint32_t> array_index;
        std::uint32_t object { };
        xnu::ipc::Right right { xnu::ipc::Right::Send };
        std::uint32_t disposition { };
    };
    struct OolPortArray {
        std::uint32_t descriptor_offset { };
        std::uint32_t count { };
        // Literal MACH_PORT_DEAD elements carry no capability. Null
        // elements are implicit; live rights use PortTransfer instead.
        std::vector<std::uint32_t> dead_elements;
    };

    std::vector<std::byte> bytes;
    // An ipc_mqueue msgcount reservation follows the accepted message.
    bool queue_reserved { };
    std::uint32_t destination { };
    std::uint32_t sender_pid { };
    std::array<std::uint32_t, 8> sender_audit_token { };
    // Set only for Guest-originated messages while CPU diagnostics are
    // enabled. This is host monotonic time, deliberately separate from the
    // Guest mach_absolute_time domain used by the probe.
    std::uint64_t host_enqueue_nanoseconds { };
    std::uint32_t sender_uid { };
    std::uint32_t sender_gid { };
    std::shared_ptr<const std::uint64_t> observer_key;
    std::vector<OolPayload> ool_payloads;
    std::vector<OolPortArray> ool_port_arrays;
    std::optional<std::uint32_t> reply_object;
    std::optional<xnu::ipc::Right> reply_right;
    std::optional<std::uint32_t> voucher_object;
    std::optional<xnu::ipc::Right> voucher_right;
    MachMessageQos qos;
    std::shared_ptr<xnu::ipc::ImportanceAssertion> importance;
    // A MOVE_SEND used as the message's remote port has no sender ipc_entry
    // after copyin, but the queued message still keeps the destination port
    // alive until receive/discard. Record that hold explicitly.
    std::optional<std::uint32_t> destination_send_object;
    // An actual send-once destination token, distinct from synthetic wire
    // headers. Transfer to SEND_ONCE on discard; consume at receive.
    std::optional<std::uint32_t> destination_send_once_object;
    std::vector<PortTransfer> port_transfers;
    std::vector<ReceivePointerFixup> receive_pointer_fixups;
};

} // namespace ilemu
