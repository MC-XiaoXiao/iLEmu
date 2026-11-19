// SPDX-License-Identifier: MPL-2.0
#pragma once

namespace ilemu {

// Deferred lanes may fault and materialize memory, but must return before
// entering shared kernel state. Immediate dispatch runs on one lane at a time.
class GuestKernelPhase {
public:
    explicit GuestKernelPhase(bool deferred) noexcept
        : previous_ { deferred_ }
    { deferred_ = deferred; }
    ~GuestKernelPhase() { deferred_ = previous_; }
    [[nodiscard]] static bool dispatch_allowed() noexcept { return !deferred_; }
private:
    inline static thread_local bool deferred_ { };
    bool previous_;
};

} // namespace ilemu
