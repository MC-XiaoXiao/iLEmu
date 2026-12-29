// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include <cstddef>

namespace ilemu {

// Capabilities of the pinned Dynarmic backend, independent of guest firmware.
// Other backends use executor-local caches and the normal demand compiler.
struct JitBackendCapabilities {
#if defined(__aarch64__) || defined(_M_ARM64)
    static constexpr bool native_code_versions = true;
#else
    static constexpr bool native_code_versions = false;
#endif
#if defined(__x86_64__) || defined(_M_X64)
    static constexpr bool shared_native_cache = true;
    static constexpr bool portable_ir = true;
    static constexpr bool precompile = true;
    static constexpr bool dispatch_counters = true;
#else
#if defined(__aarch64__) || defined(_M_ARM64)
    static constexpr bool shared_native_cache = true;
    static constexpr bool portable_ir = true;
    static constexpr bool precompile = true;
#else
    static constexpr bool shared_native_cache = false;
    static constexpr bool portable_ir = false;
    static constexpr bool precompile = false;
#endif
    static constexpr bool dispatch_counters = false;
#endif
    // Both native backends refill the existing cycle countdown inside Run.
    static constexpr bool cycle_budget_replenishment = shared_native_cache;
    // Runtime links allow guarded page-table views to change between entries.
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
    static constexpr bool runtime_memory_table_links = true;
#else
    static constexpr bool runtime_memory_table_links = false;
#endif
    // Run/Step, cold lookup and exclusive callbacks coordinate the native
    // lease with the existing checked-memory and reservation boundaries.
    static constexpr bool parallel_memory_leases = runtime_memory_table_links;
    // Shared slabs retain the measured demand working set. Local emitters
    // need room for their prelude and the 1 MiB emission reserve, but multiply
    // capacity (and block metadata) across every initialized executor.
    static constexpr std::size_t minimum_native_cache_bytes =
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
        32U * 1024U * 1024U; // Eight 4 MiB demand-paged segments.
#else
        (shared_native_cache ? 64U : 2U) * 1024U * 1024U;
#endif
};

} // namespace ilemu
