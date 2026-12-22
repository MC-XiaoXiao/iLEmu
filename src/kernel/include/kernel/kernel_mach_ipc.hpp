// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Normalize Mach messages and maintain pointer and descriptor
// transport metadata.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "kernel/kernel_shared_state.hpp"

namespace ilemu::mach_ipc {

struct ReceivedMessage {
    std::span<std::byte> bytes; // Borrows the caller's copyout storage.
    std::uint32_t caller_header_size { };
    std::uint32_t message_id { };
    std::size_t message_size { };
    std::size_t trailer_size { };
};

// Mirrors ipc_kmsg_get_from_user(): the trap's send_size is trusted over the
// uninitialized msgh_size word produced by several old firmware MIG stubs.
[[nodiscard]] bool normalize_send_header(
    std::vector<std::byte>& bytes, std::size_t send_size,
    std::uint32_t copied_header_bits);

// Resolves kernel-originated pointers to storage embedded in the receiver's
// Mach message buffer. Old IOKit notifications use this for callback payloads
// whose address cannot be known until mach_msg() supplies its receive address.
[[nodiscard]] bool apply_receive_pointer_fixups(
    const KernelSharedState::MachMessage& message,
    std::uint32_t receive_address, std::span<std::byte> received_bytes);

// Allocation-free counterpart used when assigning a message to a waiter.
[[nodiscard]] std::size_t receive_buffer_size(std::size_t message_size,
    std::uint32_t receive_options, DarwinVersion version);
[[nodiscard]] std::size_t lp64_message_size(std::span<const std::byte> message);

// Format-0 trailer fields through the 64-bit port context. Callers select
// the prefix they are entitled to copy. A peek keeps the queued trailer size.
[[nodiscard]] std::array<std::uint32_t, 15> format_zero_trailer(
    const KernelSharedState::MachMessage& message, std::uint32_t sequence,
    std::uint32_t advertised_size, std::uint64_t context = 0);

// Converts a sender-form Mach header into receiver form and appends the
// format-0 trailer requested through MACH_RCV_TRAILER_ELEMENTS.
[[nodiscard]] std::optional<ReceivedMessage> prepare_received_message(
    const KernelSharedState::MachMessage& message,
    std::span<std::byte> storage, std::uint32_t destination_name,
    std::uint32_t receive_options,
    std::uint32_t sequence_number = 0, std::uint64_t context = 0,
    DarwinVersion version = { });

} // namespace ilemu::mach_ipc
