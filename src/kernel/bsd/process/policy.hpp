// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstdint>

namespace ilemu {
class Output;
struct KernelSharedState;
struct ProcessContext;

namespace kernel_bsd::process_policy {

std::uint32_t control(KernelSharedState& state, const ProcessContext& caller,
    Output& output, std::uint32_t scope, std::uint32_t action,
    std::uint32_t policy, std::uint32_t subtype, std::int32_t target_pid);

} // namespace kernel_bsd::process_policy
} // namespace ilemu
