// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Expose the offline Bluetooth controller state at the guest session
// API boundary.

#pragma once

#include "foundation/darwin_version.hpp"

#include <cstdint>
#include <optional>

namespace ilemu {

class DyldSharedCache;
class UserlandHleRegistry;
class UserlandHleRegistry64;

// Reports the absence of a controller at the MobileBluetooth session and
// CoreBluetooth transport boundaries.
void register_bluetooth_manager_hle(
    UserlandHleRegistry& registry, DarwinVersion version);

struct CoreBluetoothTransport64 {
    std::uint64_t send_async;
    std::uint64_t connection_ivar;
    std::uint64_t barrier_ivar;
};

[[nodiscard]] std::optional<CoreBluetoothTransport64> resolve_core_bluetooth64(
    const DyldSharedCache& cache, DarwinVersion version);
void register_bluetooth_manager_hle64(UserlandHleRegistry64& registry,
    CoreBluetoothTransport64 transport, std::uint32_t slide);

} // namespace ilemu
