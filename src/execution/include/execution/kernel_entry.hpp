/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "execution/kernel_entry.h"
#include <cstdint>
#include <functional>
#include <optional>
#include <utility>

namespace ilemu::execution {

// Counts are private to the executing lane until the owner joins it.
// Charge BSD entries before the next observable kernel operation.
struct KernelEntry {
    std::optional<IlemuKernelView> view;
    // A pending file operation suppresses runner shortcuts. The host lane
    // may still check a different vnode under the task and namespace locks.
    bool file_service_only {};
    std::uint32_t unix_calls {};
    std::uint32_t fast_traps {};
    std::uint32_t charged {};
    std::uint32_t serviced {};
    std::uint32_t empty_polls {};
    std::uint32_t longest_run {};

    void retire(std::uint32_t bsd, std::uint32_t fast) noexcept
    {
        unix_calls += bsd;
        fast_traps += fast;
        if (bsd + fast > longest_run)
            longest_run = bsd + fast;
    }

    std::function<bool(std::uint32_t)> service;
};

// Bound after admission, before entering an executor. CPUs and services
// stay alive until all channels in this window have returned to their owner.
class KernelEntryScope {
public:
    explicit KernelEntryScope(KernelEntry* entry) noexcept
        : previous_(std::exchange(current_, entry)) { }
    ~KernelEntryScope() { current_ = previous_; }
    KernelEntryScope(const KernelEntryScope&) = delete;
    KernelEntryScope& operator=(const KernelEntryScope&) = delete;
    static KernelEntry* current() noexcept { return current_; }

private:
    KernelEntry* previous_;
    static inline thread_local KernelEntry* current_ = nullptr;
};

} // namespace ilemu::execution
