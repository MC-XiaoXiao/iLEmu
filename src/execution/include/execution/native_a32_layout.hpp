/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <cstdint>

namespace ilemu::execution::native_a32 {

// Pages below this boundary can require software assistance in the runner.
inline constexpr std::uint32_t low_address_limit = 0x10000U;

} // namespace ilemu::execution::native_a32
