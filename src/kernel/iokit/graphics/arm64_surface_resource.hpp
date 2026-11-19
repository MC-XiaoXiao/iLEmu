// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "device_client.hpp"

namespace ilemu::kernel_iokit::graphics {

[[nodiscard]] MethodResult dispatch_arm64_surface_resource_locked(
    AddressSpace64& memory, KernelSharedState& state, std::uint32_t pid,
    std::uint32_t connection, std::uint32_t selector,
    std::span<const std::uint64_t> scalars, std::span<const std::byte> input,
    std::uint32_t scalar_output_capacity, std::uint32_t inband_output_capacity);

} // namespace ilemu::kernel_iokit::graphics
