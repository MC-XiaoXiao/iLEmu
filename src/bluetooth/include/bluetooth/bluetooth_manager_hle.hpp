// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Expose the offline Bluetooth controller state at the guest session
// API boundary.

#pragma once

#include "foundation/darwin_version.hpp"

namespace ilemu {

class UserlandHleRegistry;

// Reports the absence of a controller at the MobileBluetooth session and
// CoreBluetooth transport boundaries.
void register_bluetooth_manager_hle(
    UserlandHleRegistry& registry, DarwinVersion version);

} // namespace ilemu
