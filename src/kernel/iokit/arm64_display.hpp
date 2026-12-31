// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "kernel/kernel_shared_state.hpp"

namespace ilemu {

class AddressSpace64;

namespace kernel_iokit {

    // Callers hold state.mach_mutex.
    std::vector<std::byte> matching_xml(std::span<const std::byte> binary);
    std::deque<std::uint32_t> matching_services_locked(KernelSharedState& state,
        std::span<const std::byte> matching, std::uint32_t pid);
    std::vector<std::byte> serialize_registry_property_locked(
        const KernelSharedState& state, std::uint32_t object,
        std::string_view name, std::string_view plane = { },
        std::uint32_t options = 0, bool binary = false);
    struct RegistryPropertyBytes {
        std::uint32_t status;
        std::vector<std::byte> bytes;
    };
    RegistryPropertyBytes registry_property_bytes_locked(const KernelSharedState& state,
        std::uint32_t object, std::string_view name, std::size_t capacity);
    struct SerializedRegistryProperties {
        std::vector<std::byte> bytes;
        std::size_t count;
    };
    std::optional<SerializedRegistryProperties> serialize_registry_properties_locked(
        const KernelSharedState& state, std::uint32_t object,
        std::uint32_t options_object, bool binary = false);

    bool dispatch_arm64_display_locked(AddressSpace64& memory,
        KernelSharedState& state, const ProcessContext& process,
        KernelSharedState::MachMessage& request);

} // namespace kernel_iokit
} // namespace ilemu
