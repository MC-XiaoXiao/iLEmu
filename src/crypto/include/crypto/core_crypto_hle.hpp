// SPDX-License-Identifier: GPL-3.0-or-later
//
// Accelerate supported guest corecrypto big-integer operations with
// firmware fallback.

#pragma once

namespace ilemu {

class UserlandHleRegistry;

void register_core_crypto_hle(UserlandHleRegistry& registry);

} // namespace ilemu
