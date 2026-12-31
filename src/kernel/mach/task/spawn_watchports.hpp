// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "../support.hpp"
#include "kernel/kernel_mach_task_identity.hpp"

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
        if (bootstrap_)
            mach_support::release_kernel_send_right_locked(*state_, bootstrap_->second);
        for (const auto object : objects_)
            mach_support::release_kernel_send_right_locked(*state_, object);
    }

    // SETEXEC retains the task namespace. Hold the object while preparing
    // file actions, then transfer this reference into the task at commit.
    void set_bootstrap_locked(std::uint32_t name, std::uint32_t object)
    {
        mach_support::retain_kernel_send_right_locked(*state_, object);
        if (bootstrap_)
            mach_support::release_kernel_send_right_locked(*state_, bootstrap_->second);
        bootstrap_.emplace(name, object);
    }

    void apply_bootstrap_locked(ProcessContext& process)
    {
        if (!bootstrap_)
            return;
        const auto task = mach_task_identity::control_port_locked(*state_, process);
        auto& slot = state_->task_special_ports[task][4U];
        const auto previous = std::exchange(slot, bootstrap_->second);
        process.bootstrap_port = bootstrap_->first;
        bootstrap_.reset();
        mach_support::release_kernel_send_right_locked(*state_, previous);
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
    std::optional<std::pair<std::uint32_t, std::uint32_t>> bootstrap_;
};

} // namespace ilemu::task_mig
