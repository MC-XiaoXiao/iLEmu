/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <cstdint>

namespace ilemu::execution {

// A unit-rate clock on the host monotonic timeline. Before host_ns the
// result stays at value_ns. Subsequent nanosecond additions saturate.
struct ClockOrigin {
    std::uint64_t host_ns;
    std::uint64_t value_ns;
};

} // namespace ilemu::execution
