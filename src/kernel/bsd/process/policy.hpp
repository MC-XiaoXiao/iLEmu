// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstdint>

namespace ilemu {
class AddressSpace;
class AddressSpace64;
class Output;
struct KernelSharedState;
struct ProcessContext;

namespace kernel_bsd::process_policy {

std::uint32_t control(AddressSpace& memory, KernelSharedState& state,
    const ProcessContext& caller, Output& output, std::uint32_t scope,
    std::uint32_t action, std::uint32_t policy, std::uint32_t subtype,
    std::uint32_t attributes, std::int32_t target_pid);
std::uint32_t control(AddressSpace64& memory, KernelSharedState& state,
    const ProcessContext& caller, Output& output, std::uint32_t scope,
    std::uint32_t action, std::uint32_t policy, std::uint32_t subtype,
    std::uint64_t attributes, std::int32_t target_pid);

} // namespace kernel_bsd::process_policy
} // namespace ilemu
