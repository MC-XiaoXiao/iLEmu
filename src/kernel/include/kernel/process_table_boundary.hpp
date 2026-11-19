// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "kernel/kernel_shared_state.hpp"
#include "foundation/guest_kernel_phase.hpp"
#include <cassert>

namespace ilemu {

// Runtime commit callbacks may enter another task synchronously. They share
// the outer table transaction; only its owner publishes the immutable view.
class ProcessTableBoundary {
public:
    explicit ProcessTableBoundary(KernelSharedState& state)
        : state_ { state }, lock_ { state.process_table_mutex, std::defer_lock },
          previous_ { current_ }
    {
        assert(GuestKernelPhase::dispatch_allowed());
        if (current_ != &state_) {
            lock_.lock();
#ifndef NDEBUG
            assert(state_.kernel_commit_owner == std::thread::id {});
            state_.kernel_commit_owner = std::this_thread::get_id();
#endif
        }
        assert(state_.kernel_commit_owner == std::this_thread::get_id());
        current_ = &state_;
    }
    ~ProcessTableBoundary()
    {
        if (lock_.owns_lock()) {
            state_.publish_process_display_snapshot_locked();
#ifndef NDEBUG
            assert(state_.kernel_commit_owner == std::this_thread::get_id());
            state_.kernel_commit_owner = {};
#endif
        }
        current_ = previous_;
    }
    [[nodiscard]] static bool owns(const KernelSharedState& state)
    {
        return current_ == &state;
    }
private:
    inline static thread_local const KernelSharedState* current_ { };
    KernelSharedState& state_;
    std::unique_lock<std::mutex> lock_;
    const KernelSharedState* previous_;
};

} // namespace ilemu
