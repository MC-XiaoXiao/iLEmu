/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <cstdint>
#include <span>

namespace ilemu {
// Only backings with a pinned external write token participate.
[[nodiscard]] std::uint64_t native_tracked_write_generation() noexcept;
// Copy the backing identities published between two generation samples.
[[nodiscard]] bool native_tracked_writes(std::uint64_t from, std::uint64_t to,
    std::span<std::uint64_t> storage) noexcept;
}
