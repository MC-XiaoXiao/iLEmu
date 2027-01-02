// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <optional>

namespace ilemu {

// Only CompletedRunnable authorizes a scheduler wake. Retained waits must
// have their dependencies published before the serial delivery batch ends.
enum class EventDelivery : std::uint8_t {
    CompletedRunnable,
    AdvancedReparked,
    NegativeCached,
    TopologyChanged,
    ProducerRace,
};

// Only an explicit publisher invalidation is a self-rearm. A producer
// may independently dirty the gate at any point, including after return.
struct EventPublication {
    EventDelivery outcome { EventDelivery::CompletedRunnable };
    std::optional<EventDelivery> retry { };
};

} // namespace ilemu
