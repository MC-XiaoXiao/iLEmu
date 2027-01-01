// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Implement virtual HID service discovery, event queues and
// notifications.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

#include "foundation/system_button_input.hpp"
#include "foundation/touch_input.hpp"

namespace ilemu {

class AddressSpace;
class AddressSpace64;
class Output;
struct KernelSharedState;
struct ProcessContext;

namespace kernel_iokit::hid {

    inline constexpr std::string_view service_class { "AppleMultitouchSPI" };

    struct MethodResult {
        std::uint32_t return_code { };
        std::vector<std::uint64_t> scalar_output;
        std::vector<std::byte> inband_output;
    };

    [[nodiscard]] bool matches_service(std::span<const std::byte> matching);

    // The caller holds KernelSharedState::mach_mutex.
    [[nodiscard]] std::uint32_t ensure_service_locked(
        KernelSharedState& state, std::uint32_t parent_object);
    [[nodiscard]] std::uint32_t ensure_button_service_locked(
        KernelSharedState& state, std::uint32_t parent_object);

    [[nodiscard]] std::optional<MethodResult> dispatch_connect_method(
        KernelSharedState& state, const ProcessContext& process,
        std::uint32_t connection_object, std::uint32_t selector,
        std::span<const std::uint64_t> scalar_input,
        std::span<const std::byte> inband_input,
        std::uint32_t scalar_output_capacity,
        std::uint32_t inband_output_capacity);

    [[nodiscard]] std::optional<std::uint32_t> handle_mach_request(
        AddressSpace& memory, Output& output, KernelSharedState& state,
        const ProcessContext& process, std::uint32_t message_id,
        std::uint32_t message_address, std::uint32_t send_size,
        std::uint32_t receive_size, std::uint32_t connection_object,
        std::uint32_t local_port);

    void enqueue_event_report(AddressSpace& memory, KernelSharedState& state,
        std::uint32_t process, std::uint32_t service,
        std::span<const std::byte> data);
    [[nodiscard]] bool enqueue_native_report_locked(AddressSpace64& memory,
        KernelSharedState& state, std::uint64_t queue, std::uint32_t size,
        std::uint32_t notification_port, std::span<const std::byte> data);
    using Arm64Input = std::variant<TouchInput, SystemButtonInput>;
    // Sample under KernelSharedState::mach_mutex when reporting motion.
    [[nodiscard]] bool arm64_touch_backlogged_locked(
        KernelSharedState& state, std::uint32_t contact_id);
    [[nodiscard]] bool enqueue_arm64_input(KernelSharedState& state,
        const Arm64Input& input, std::uint64_t timestamp);
    // The caller holds KernelSharedState::mach_mutex. The resolver supplies
    // the live address space of each subscribed task.
    void deliver_arm64_ambient_light_locked(KernelSharedState& state,
        std::uint64_t timestamp,
        const std::function<AddressSpace64*(std::uint32_t)>& resolve_memory);
    void retire_arm64_input(KernelSharedState& state, std::uint32_t pid);

    using LegacyAmbientReport = std::array<std::byte, 60>;
    [[nodiscard]] LegacyAmbientReport legacy_ambient_light_report(
        std::uint64_t timestamp, std::uint32_t lux);

    void close_connection(AddressSpace& memory, KernelSharedState& state,
        std::uint32_t connection_object);

} // namespace kernel_iokit::hid
} // namespace ilemu
