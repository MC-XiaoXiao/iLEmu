// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "../support.hpp"

namespace ilemu::task_mig {

// Keep the copied send rights until image preparation commits or rolls back.
// Release the final holder outside mach_mutex.
class SpawnWatchports {
public:
    explicit SpawnWatchports(std::shared_ptr<KernelSharedState> state)
        : state_ { std::move(state) }
    {
    }
    SpawnWatchports(const SpawnWatchports&) = delete;
    SpawnWatchports& operator=(const SpawnWatchports&) = delete;
    ~SpawnWatchports()
    {
        const std::lock_guard lock { state_->mach_mutex };
        for (const auto object : objects_)
            mach_support::release_kernel_send_right_locked(*state_, object);
    }

    void append_locked(std::uint32_t object)
    {
        objects_.push_back(object);
        try {
            mach_support::retain_kernel_send_right_locked(*state_, object);
        } catch (...) {
            objects_.pop_back();
            throw;
        }
    }

    void apply_locked(std::uint32_t target) const
    {
        const auto& policy = *state_->processes.at(target).execution_policy;
        if (policy.type() != DarwinProcessType::AdaptiveDaemon)
            return;
        for (const auto object : objects_) {
            const auto port = state_->mach_port_objects.lookup(object);
            if (port && port->importance->set_watch_task(policy.importance())) {
                try {
                    state_->mach_importance_watch_tasks.insert_or_assign(object, target);
                } catch (const std::bad_alloc&) {
                    // Scheduler bookkeeping is ancillary to the native spawn.
                }
            }
        }
    }

private:
    std::shared_ptr<KernelSharedState> state_;
    std::vector<std::uint32_t> objects_;
};

} // namespace ilemu::task_mig
