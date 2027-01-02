/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "execution/arm_state.hpp"
#include "execution/context.hpp"

namespace ilemu::execution {

// Stateless guest context binding permits reuse by a runtime execution slot.
// Run calls are serialized by its owner; request_stop is thread-safe.
class ArmInterpreter final : public Executor {
public:
    ArmInterpreter();
    ~ArmInterpreter() override;
    RunResult run(CpuThreadState& state, InstructionSource& source,
        const RunRequest& request) override;
    // Internal continuation: None means the instruction limit was reached.
    // Polls and the original tick/deadline boundary precede that yield. Ticks
    // include prior slices, preserving overflow checks across backend changes.
    static RunResult run_slice(CpuThreadState&, InstructionSource&,
        const RunRequest&, ExecutorContext&, std::uint64_t instruction_limit,
        std::uint64_t ticks_consumed = 0);

    // Native fallback stays within the caller's authorized instruction region.
    RunResult run_page(CpuThreadState&, InstructionSource&, InstructionRegion,
        std::chrono::steady_clock::time_point deadline, StopRequests&);

    void request_stop(StopReason reason) noexcept override
    {
        context_.stops.request(reason);
    }

    void clear_exclusive_state() override
    { context_.clear_exclusive_state(); }

    void clear_stop() noexcept override { static_cast<void>(context_.stops.consume()); }

private:
    struct PageCache;
    std::unique_ptr<PageCache> page_cache_;
    struct PageSlice {
        PageCache& cache;
        InstructionRegion region;
        StopRequests& stops;
    };
    template<bool assisted>
    static RunResult run_slice_impl(CpuThreadState&, InstructionSource&,
        const RunRequest&, ExecutorContext&, std::uint64_t instruction_limit,
        std::uint64_t ticks_consumed, const PageSlice*);

    ExecutorContext context_;
};

}
