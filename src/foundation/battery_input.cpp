// SPDX-License-Identifier: GPL-3.0-or-later
#include "foundation/battery_input.hpp"

#include <algorithm>

namespace ilemu {

void BatteryInput::reset()
{
    const std::lock_guard lock { mutex_ };
    status_.reset();
}

bool BatteryInput::publish(BatteryStatus status)
{
    status.max_capacity = 100U;
    status.current_capacity =
        std::min(status.current_capacity, status.max_capacity);
    const std::lock_guard lock { mutex_ };
    if (status_ == status)
        return false;
    status_ = status;
    return true;
}

std::optional<BatteryStatus> BatteryInput::status() const
{
    const std::lock_guard lock { mutex_ };
    return status_;
}

} // namespace ilemu
