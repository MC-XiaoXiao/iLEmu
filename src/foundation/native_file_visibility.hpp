/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <cstdint>

namespace ilemu {
// Descriptor writes can replace resident shared and private pre-COW bytes.
[[nodiscard]] std::uint64_t native_descriptor_write_generation() noexcept;
}
