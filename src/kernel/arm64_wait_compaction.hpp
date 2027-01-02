// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "kernel/arm64_darwin_kernel.hpp"

#include <span>
#include <utility>

namespace ilemu {

// Each collector appends its own sorted subsequence of slots. Compact the
// flat map once after probing, never moving a wait while a callback uses it.
template<class WaitMap>
void erase_woken_slots(WaitMap& waits, std::span<const Arm64ThreadWake> wakes)
{
    if (wakes.empty())
        return;
    if (wakes.size() == waits.size()) {
        waits.clear();
        return;
    }
    auto out = waits.lower_bound(wakes.front().slot);
    for (auto it = out; it != waits.end(); ++it) {
        if (!wakes.empty() && it->first == wakes.front().slot) {
            wakes = wakes.subspan(1);
        } else {
            *out++ = std::move(*it);
        }
    }
    waits.erase(out, waits.end());
}

} // namespace ilemu
