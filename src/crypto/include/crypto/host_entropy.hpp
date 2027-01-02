// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <span>

namespace ilemu {

// Host-side cryptographic entropy for virtual kernel devices and syscalls.
[[nodiscard]] bool fill_host_entropy(std::span<std::byte> bytes);

} // namespace ilemu
