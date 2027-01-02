// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <cstdint>
#include <memory>

namespace ilemu {
class DyldSharedCache;
class UserlandHleRegistry64;
struct CoreTelephonyFunctions64;

// Resolve the offline radio interface once per cache. Each process supplies
// its own slide and reads the relocated CF objects from its address space.
[[nodiscard]] std::shared_ptr<const CoreTelephonyFunctions64>
resolve_core_telephony64(const DyldSharedCache& cache);
void register_core_telephony_hle64(UserlandHleRegistry64& registry,
    const CoreTelephonyFunctions64& functions, std::uint32_t slide);
} // namespace ilemu
