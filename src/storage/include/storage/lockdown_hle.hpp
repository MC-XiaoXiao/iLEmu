// SPDX-License-Identifier: GPL-3.0-or-later
//
// Expose configured virtual-device activation state through guest
// liblockdown calls.

#pragma once

#include <optional>

#include "device_state/lockdown_state.hpp"

namespace ilemu {

class UserlandHleRegistry;

// Exposes an explicitly configured simulator activation state through the
// firmware's public liblockdown client boundary. Preserve mode leaves every
// request with the stock daemon.
void register_lockdown_hle(UserlandHleRegistry& registry,
    std::optional<bool> activated, LockdownCapabilities profile);

} // namespace ilemu
