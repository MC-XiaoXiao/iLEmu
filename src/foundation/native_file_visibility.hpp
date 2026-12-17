/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <cstdint>

namespace ilemu {
// Only backings with a pinned external write token participate.
[[nodiscard]] std::uint64_t native_tracked_write_generation() noexcept;
}
