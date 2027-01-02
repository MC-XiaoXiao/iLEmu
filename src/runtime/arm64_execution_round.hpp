/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "mach/xnu_scheduler.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace ilemu::runtime_detail {

// Select an entire logical CPU round before any thread can be requeued.
// The coordinator can execute independent reservations concurrently, then
// commits their stops in this order before admitting the next batch.
class Arm64ExecutionRound {
public:
    explicit Arm64ExecutionRound(XnuScheduler& scheduler)
        : scheduler_ { scheduler }
    {
        slices_.reserve(scheduler.processor_count());
    }

    [[nodiscard]] std::span<const XnuScheduledSlice> select(
        std::optional<XnuThreadId> preferred, std::uint64_t remaining_ticks,
        std::uint64_t quantum)
    {
        slices_.clear();
        const auto count = scheduler_.processor_count();
        auto first = next_processor_;
        // Give an explicit handoff its bound CPU before an ordinary lookup
        // can take the same thread from the shared run queue.
        if (preferred) {
            const auto info = scheduler_.dispatch_info(*preferred);
            if (info && info->bound_processor)
                first = *info->bound_processor;
        }
        for (std::size_t offset = 0; offset < count && remaining_ticks && scheduler_.runnable_count();
            ++offset) {
            const auto processor = (first + offset) % count;
            const auto hint = offset == 0 ? preferred : std::nullopt;
            auto slice = scheduler_.choose_next(processor, hint);
            if (!slice && hint && count > 1)
                slice = scheduler_.choose_next(processor);
            if (!slice)
                continue;
            remaining_ticks -=
                std::min({ remaining_ticks, quantum, slice->tick_budget });
            slices_.push_back(*slice);
        }
        // Alternate the leader only when several logical CPUs had work.
        if (slices_.size() > 1)
            next_processor_ = (first + 1) % count;
        return slices_;
    }

private:
    XnuScheduler& scheduler_;
    std::vector<XnuScheduledSlice> slices_;
    std::size_t next_processor_ { };
};

} // namespace ilemu::runtime_detail
