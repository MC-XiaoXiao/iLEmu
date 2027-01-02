// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <string_view>

#include "kernel/kernel_iokit_hid.hpp"
#include "kernel/kernel_shared_state.hpp"

namespace ilemu::kernel_iokit::hid {

inline constexpr std::uint32_t event_service_client = 0x48494444U; // 'HIDD'
inline constexpr std::string_view n51_button_service_class = "AppleM68Buttons";

std::uint32_t ensure_arm64_service_locked(
    KernelSharedState& state, std::uint32_t parent, bool keyboard);
bool dispatch_arm64_request_locked(AddressSpace64& memory,
    KernelSharedState& state, const ProcessContext& process,
    KernelSharedState::MachMessage& request, std::uint32_t identifier);
MethodResult arm64_method_locked(KernelSharedState& state,
    std::uint32_t connection, std::uint32_t selector,
    std::span<const std::uint64_t> scalars, std::span<const std::byte> input,
    std::uint32_t scalar_output_capacity);
void close_arm64_connection_locked(
    AddressSpace64& memory, KernelSharedState& state, std::uint32_t connection);
void note_arm64_queue_wake_locked(
    KernelSharedState& state, std::uint32_t sender, std::uint32_t destination);

} // namespace ilemu::kernel_iokit::hid
