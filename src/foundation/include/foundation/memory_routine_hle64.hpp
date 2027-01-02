// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstdint>

namespace ilemu {
class AddressSpace64;
class DyldSharedCache;
class UserlandHleRegistry64;

using MemoryRoutineFunctions64 = std::array<std::uint64_t, 5>;
[[nodiscard]] MemoryRoutineFunctions64 resolve_memory_routines64(const DyldSharedCache&);
void register_memory_routines64(UserlandHleRegistry64&, AddressSpace64&,
    const MemoryRoutineFunctions64&, std::uint32_t slide);
} // namespace ilemu
