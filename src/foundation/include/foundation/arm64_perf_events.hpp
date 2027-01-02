// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

namespace ilemu {

// The ARM64 session runs all guest CPUs and kernel dispatch on one host
// thread. Count events at their source without polling each guest process.
struct Arm64PerfEvents {
    std::uint64_t cache_clears {};
    std::uint64_t generation_clears {}, guest_icache_clears {}, private_capacity_clears {};
    std::uint64_t journal_overflows {};
    std::uint64_t shared_code_syncs {}, shared_coverage_clears {}, image_clears {}, verification_clears {};
    std::uint64_t initial_code_syncs {}, range_invalidations {}, fetch_bypasses {};
    std::uint64_t vsync_sent {};
};

inline thread_local Arm64PerfEvents* arm64_perf_events {};

} // namespace ilemu
