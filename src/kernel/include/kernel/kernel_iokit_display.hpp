// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Schedule virtual display vertical-sync notifications and callback
// delivery.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ilemu {

class AddressSpace;
class Output;
struct KernelSharedState;
struct ProcessContext;

namespace kernel_iokit::display {

    struct MethodResult {
        std::uint32_t return_code { };
        std::vector<std::uint64_t> scalar_output;
        std::vector<std::byte> inband_output { };
    };

    [[nodiscard]] std::optional<MethodResult> dispatch_frame_info_method(
        std::uint32_t selector, std::span<const std::uint64_t> scalar_input,
        std::span<const std::byte> inband_input,
        std::uint32_t scalar_output_capacity,
        std::uint32_t inband_output_capacity);

    [[nodiscard]] std::optional<MethodResult> dispatch_connect_method(
        KernelSharedState& state, const ProcessContext& process,
        std::uint32_t connection_object, std::uint32_t selector,
        std::span<const std::uint64_t> scalar_input,
        std::span<const std::byte> inband_input,
        std::uint32_t scalar_output_capacity,
        std::uint32_t inband_output_capacity = 0U);

    // The queued Mach transport has already acquired mach_mutex.
    [[nodiscard]] std::optional<MethodResult> dispatch_connect_method_locked(
        KernelSharedState& state, const ProcessContext& process,
        std::uint32_t connection_object, std::uint32_t selector,
        std::span<const std::uint64_t> scalar_input,
        std::span<const std::byte> inband_input,
        std::uint32_t scalar_output_capacity,
        std::uint32_t inband_output_capacity);

    [[nodiscard]] std::optional<std::uint32_t> handle_notification_port_request(
        AddressSpace& memory, Output& output, KernelSharedState& state,
        ProcessContext& process, std::uint32_t message_id,
        std::uint32_t message_address, std::uint32_t send_size,
        std::uint32_t receive_size, std::uint32_t connection_object,
        std::uint32_t local_port);

    // Callers hold KernelSharedState::mach_mutex for connection lifetime and
    // scheduler helpers.
    void open_connection_locked(KernelSharedState& state,
        std::uint32_t connection_object, std::uint32_t requested_type);
    [[nodiscard]] bool register_notification_port_locked(
        KernelSharedState& state, const ProcessContext& process,
        std::uint32_t connection_object, std::uint32_t notification_port,
        std::uint32_t notification_type, std::uint64_t reference,
        bool wide_notification);
    [[nodiscard]] std::optional<std::uint64_t> next_vsync_deadline_locked(
        const KernelSharedState& state);
    [[nodiscard]] std::optional<std::uint64_t>
    next_vsync_receiver_deadline_locked(KernelSharedState& state);
    void remove_vsync_deadline_index_locked(
        KernelSharedState& state, std::uint32_t connection_object);
    void index_vsync_deadline_locked(
        KernelSharedState& state, std::uint32_t connection_object);
    void deliver_due_vsync_locked(KernelSharedState& state,
        std::uint64_t deadline, std::uint32_t panel_owner = 0);
    [[nodiscard]] std::optional<std::uint64_t>
    next_arm64_swap_wait_deadline_locked(const KernelSharedState& state);
    void deliver_due_arm64_swap_waits_locked(
        KernelSharedState& state, std::uint64_t now);
    [[nodiscard]] std::uint32_t signal_arm64_swap_locked(
        KernelSharedState& state, std::uint32_t display_service,
        std::uint32_t token, std::uint32_t layer);
    void fail_arm64_swap_locked(KernelSharedState& state, std::uint32_t display_service,
        std::uint32_t token, std::uint32_t layer);
    void discard_arm64_swap_waits_for_reply_locked(
        KernelSharedState& state, std::uint32_t object);
    [[nodiscard]] bool has_arm64_swap_waits_for_connection_locked(
        const KernelSharedState& state, std::uint32_t connection);
    void close_connection_locked(
        KernelSharedState& state, std::uint32_t connection_object);

} // namespace kernel_iokit::display
} // namespace ilemu
