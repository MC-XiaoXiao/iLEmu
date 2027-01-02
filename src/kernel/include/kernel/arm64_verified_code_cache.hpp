// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "kernel/kernel_shared_state.hpp"

namespace ilemu {

// Leave one slot for the most expensive image to revalidate (normally the
// dyld shared cache). The remaining slots retain the existing eviction order.
// Lookup still requires the exact vnode generation and signature range.
inline void retain_verified_code(KernelSharedState& state,
    const KernelSharedState::VerifiedCodeKey& key,
    std::shared_ptr<const GuestVerifiedCodeFile> record)
{
    auto& records = state.verified_code_files;
    constexpr std::size_t maximum_records = 64;
    if (records.size() >= maximum_records) {
        auto victim = records.begin();
        auto other = std::next(victim);
        if (victim->first.first.file_size > other->first.first.file_size)
            victim = other;
        records.erase(victim);
    }
    records.emplace(key, std::move(record));
}

} // namespace ilemu
