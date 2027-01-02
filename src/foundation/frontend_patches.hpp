// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"

#include <array>
#include <span>
#include <vector>

namespace ilemu {

// Caller holds exclusive access and keeps the frontend mapped until rollback
// completes. A failed batch may have written a prefix without notifying the CPU.
template <typename WriteBatch>
bool apply_frontend_patches(AddressSpace& memory, Cpu& cpu,
    std::span<const AddressSpace::CopyInOperation> patches, WriteBatch write_batch)
{
    std::vector<std::array<std::byte, 8>> originals(patches.size());
    for (std::size_t i = 0; i < patches.size(); ++i) {
        const auto& patch = patches[i];
        if (patch.data.size() > originals[i].size() ||
            !memory.copy_out(patch.address,
                std::span { originals[i] }.first(patch.data.size())))
            return false;
    }
    if (write_batch(patches))
        return true;
    for (std::size_t i = 0; i < patches.size(); ++i) {
        const auto& patch = patches[i];
        memory.copy_in(patch.address,
            std::span { originals[i] }.first(patch.data.size()));
        cpu.invalidate_cache_range(patch.address, patch.data.size());
    }
    return false;
}

} // namespace ilemu
