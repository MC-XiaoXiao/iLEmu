/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "execution/native_memory.hpp"
#include "foundation/vm_map.hpp"

#include <algorithm>
#include <optional>
#include <span>

namespace ilemu {

inline std::optional<std::uint64_t> native_load_end(
    std::span<const execution::NativeHostLoad> loads,
    std::uint32_t first, std::uint64_t end)
{
    for (const auto& load : loads) {
        if (first < load.end && load.base < end)
            return load.end;
    }
    return {};
}

inline std::optional<std::uint32_t> native_load_conflict(
    const VmMap& vm, std::span<const execution::NativeHostLoad> loads)
{
    for (const auto& load : loads) {
        // A declared no-access guard must fault rather than expose the
        // worker's PT_LOAD/BSS. Unmapped holes (including skipped PAGEZERO)
        // are absent from VmMap and never cause a conflict here.
        const auto region = vm.region_at_or_after(load.base);
        if (region && region->address < load.end)
            return std::max(load.base, region->address);
    }
    return {};
}

} // namespace ilemu
