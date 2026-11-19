// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Declare guest sandbox query results and dispatch interfaces.

#pragma once

#include "foundation/darwin_version.hpp"
#include <cstdint>

namespace ilemu {

class AddressSpace;
class AddressSpace64;
struct KernelSharedState;

namespace bsd::sandbox {

enum class CallResult {
    Unsupported,
    Success,
    BadAddress,
    InvalidArgument,
    NoMemory,
};

[[nodiscard]] CallResult dispatch(AddressSpace& memory, DarwinVersion version,
    std::uint32_t operation, std::uint32_t argument);

inline constexpr std::uint32_t check_operation = 2U;
[[nodiscard]] std::uint32_t check_arm64(AddressSpace64& memory,
    KernelSharedState& state, std::uint32_t caller, std::uint64_t argument);

} // namespace bsd::sandbox
} // namespace ilemu
