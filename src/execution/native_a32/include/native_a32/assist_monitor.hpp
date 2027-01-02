/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "execution/run.hpp"

#include <atomic>

namespace ilemu::execution::native_a32 {

// Hardware reservations do not survive a runner exit. Only the software
// interpreter can leave a reservation attached to the execution slot.
class AssistMonitor : public Executor {
public:
    // Bound once on creation. The slot owns the flag across backend resets.
    void bind_monitor_flag(std::atomic_bool& flag) noexcept
    {
        slot_flag_ = &flag;
        flag.store(assist_may_have_monitor_, std::memory_order_release);
    }

protected:
    bool assist_may_have_monitor_ = false;

    void mark_assist() noexcept
    {
        assist_may_have_monitor_ = true;
        if (slot_flag_)
            slot_flag_->store(true, std::memory_order_release);
    }

    void acknowledge_clear() noexcept
    {
        assist_may_have_monitor_ = false;
        if (slot_flag_)
            slot_flag_->store(false, std::memory_order_release);
    }

private:
    std::atomic_bool* slot_flag_ = nullptr;
};

} // namespace ilemu::execution::native_a32
