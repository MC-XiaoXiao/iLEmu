// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "kernel/kernel_iokit_graphics.hpp"

namespace ilemu {
class AddressSpace64;
}

namespace ilemu::kernel_iokit::graphics {

inline constexpr std::uint32_t arm64_gl_context_connection_type = 0;
inline constexpr std::uint32_t arm64_device_connection_type = 1;
inline constexpr std::uint32_t arm64_shared_connection_type = 2;

struct Arm64DeviceMemoryResult {
    std::uint32_t status;
    std::uint64_t address { };
    std::uint64_t size { };
};

[[nodiscard]] Arm64DeviceMemoryResult map_arm64_device_memory_locked(
    AddressSpace64& memory, KernelSharedState& state,
    std::uint32_t connection_object, std::uint32_t type, std::uint32_t options);

[[nodiscard]] std::uint32_t unmap_arm64_device_memory_locked(
    AddressSpace64& memory, KernelSharedState& state,
    std::uint32_t connection_object, std::uint32_t type, std::uint64_t address);

// The struct-method ABI is negotiated by IOAccelDevice's initial mapping
// request. Legacy clients share selector numbers but use a different layout.
// The caller owns state.mach_mutex.
[[nodiscard]] std::optional<MethodResult> dispatch_device_method_locked(
    AddressSpace& memory, KernelSharedState& state,
    std::uint32_t connection_object, std::uint32_t selector,
    std::span<const std::uint64_t> scalar_input,
    std::span<const std::byte> inband_input,
    std::uint32_t scalar_output_capacity,
    std::uint32_t inband_output_capacity);

[[nodiscard]] MethodResult dispatch_arm64_device_method_locked(
    AddressSpace64& memory, KernelSharedState& state,
    std::uint32_t connection_object, std::uint32_t selector,
    std::span<const std::uint64_t> scalar_input,
    std::span<const std::byte> inband_input,
    std::uint32_t scalar_output_capacity, std::uint32_t inband_output_capacity);

void close_arm64_device_locked(AddressSpace64& memory, KernelSharedState& state,
    std::uint32_t connection_object);

bool release_arm64_data_resource_locked(AddressSpace64& memory,
    KernelSharedState& state, std::uint32_t connection, std::uint32_t resource);

AddressSpace64* arm64_data_resource_owner_locked(const KernelSharedState& state,
    std::uint32_t connection);

std::uint32_t link_arm64_accelerator_client_locked(KernelSharedState& state,
    std::uint32_t context_object, std::uint32_t shared_object);

void retire_arm64_devices_locked(KernelSharedState& state, std::uint32_t pid);

} // namespace ilemu::kernel_iokit::graphics
