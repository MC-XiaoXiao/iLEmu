// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <mutex>
#include <optional>

namespace ilemu {

struct BatteryStatus {
    std::uint32_t current_capacity { 100U };
    std::uint32_t max_capacity { 100U };
    bool external_connected { false };
    bool external_charge_capable { false };
    bool is_charging { false };
    bool fully_charged { false };

    bool operator==(const BatteryStatus&) const = default;
};

class BatteryInput {
public:
    void reset();
    bool publish(BatteryStatus status);
    [[nodiscard]] std::optional<BatteryStatus> status() const;

private:
    mutable std::mutex mutex_;
    std::optional<BatteryStatus> status_;
};

} // namespace ilemu
