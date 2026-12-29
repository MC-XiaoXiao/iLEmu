// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include "mach/xnu_scheduler.hpp"

namespace ilemu {

// Keep the executor interface while leaving lane admission and slice budgets
// to the guest scheduler. No per-thread measurements are needed.
class GuestParallelismPolicy {
public:
    GuestParallelismPolicy(
        std::uint64_t guest_ticks_per_second, std::size_t processor_count);

    [[nodiscard]] bool should_serialize(XnuThreadId) const { return false; }
    [[nodiscard]] std::optional<std::uint64_t> measurement_tick_limit(XnuThreadId) const
    {
        return std::nullopt;
    }
    void observe(XnuThreadId, std::uint64_t /*ticks_consumed*/,
        std::uint64_t /*svc_calls*/, std::uint64_t /*host_execution_ns*/,
        bool /*ran_parallel*/, bool /*translated_code*/ = false,
        std::size_t /*parallel_lanes*/ = 0U) {}
    void forget(XnuThreadId) {}
    void forget_process(std::uint32_t) {}
};

} // namespace ilemu
