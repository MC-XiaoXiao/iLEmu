/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "arm_memory/exclusive.hpp"
#include "arm_memory/multiple.hpp"
#include "arm_memory/transfer.hpp"
#include "arm_memory/vector_transfer.hpp"
#include "execution/memory.hpp"
#include <array>
#include <cstdint>
namespace ilemu::execution::arm64 {
// Plain generated-code ABI. Owners and executable allocations remain borrowed
// only during the code lease; the cache cannot mutate during native execution.
struct NativeContinuation {
    const void* entry = nullptr;
    std::uint64_t maximum_ticks = 0;
    void* owner = nullptr;
    std::uint64_t visits = 0, heat = 0;
    std::uint32_t pc = 0, status = 0, flags = 0, reserved = 0;
    const std::uint64_t* validation = nullptr;
    static constexpr std::uint32_t closed = 1, ends_with_stop = 2;
    static constexpr std::uint32_t status_mask = 0x0600fe20U;
    static constexpr unsigned set_count = 32, ways = 2;
    static constexpr unsigned slot(std::uint32_t pc, std::uint32_t status,
        unsigned way = 0)
    {
        // Independent address groups keep a primary collision from forcing
        // every participant into the same secondary slot as well.
        const auto address_shift = way == 0 ? 6U : 11U;
        return ((pc >> 1U) ^ (pc >> address_shift) ^ (status >> 5U) ^
            (status >> 10U) ^ (status >> 25U)) & (set_count - 1U);
    }
};
static_assert(sizeof(NativeContinuation) == 64);

// Plain native ABI; no backend or standard-library object layout is embedded
// in generated instructions, except the shared architectural state offsets.
struct NativeOutcome {
    std::uint64_t groups = 1;
    // Run-scoped, non-throwing control check. No guest state or memory changes
    // are permitted while native registers and the instruction lease are live.
    std::uint32_t (*poll)(void*) noexcept = nullptr;
    void* control = nullptr;
    std::uint64_t ticks = 0;
    std::uint32_t reason = 0;
    std::uint32_t pc = 0;
    std::uint32_t word = 0;
    std::uint32_t svc = 0;
    std::uint32_t has_instruction = 0;
    DirectMemory memory;
    arm_memory::Transfer transfer;
    arm_memory::MultipleTransfer multiple;
    arm_memory::VectorTransfer vector;
    arm_memory::ExclusiveTransfer exclusive;
    std::uint32_t thread_pointer_read_only = 0;
    const void* continuation_dispatch = nullptr;
    NativeContinuation* continuations = nullptr;
    NativeContinuation* active_continuation = nullptr;
    NativeContinuation root_continuation;
    std::uint64_t continuation_ticks = 0;
    std::uint64_t continuation_remaining = 0;
    std::uint32_t continuation_hops = 0;
    std::uint32_t continuation_calls = 0;
    std::uint32_t continuation_stopped = 0;
    std::uint64_t continuation_cookie = 0;
    NativeContinuation* (*resolve_continuation)(
        void*, std::uint32_t, std::uint32_t) noexcept = nullptr;
    void* continuation_context = nullptr;
    std::uint32_t cross_region_calls = 0;
    // Invocation-local biases; earlier native ABI offsets remain unchanged.
    // An exit reads a slot only after its successful address acquisition.
    std::array<std::uint64_t, 4> address_biases { };
    // Continuations retain one host frame until the whole invocation returns.
    std::uint32_t frame_live = 0;
};
inline constexpr std::uint32_t exclusive_exit = 1U << 28U;
inline constexpr std::uint32_t vector_exit = 1U << 29U;
inline constexpr std::uint32_t multiple_exit = 1U << 30U;
inline constexpr std::uint32_t memory_exit = 1U << 31U;
}
