// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "foundation/host_file_pager.hpp"
#include "kernel/kernel.hpp"
#include "mach/xnu_scheduler.hpp"

#include <algorithm>
#include <chrono>
#include <optional>

namespace ilemu::runtime_detail {

// The kernel timestamps each callback once, even when another registration
// masks it. The scheduler retains only parks and resumptions for live frames.
class FrameContinuation {
    using Snapshot = CompatibilityKernel::DisplayVSyncSchedulingSnapshot;
    using Frame = Snapshot::Inflight;
    using Clock = std::chrono::steady_clock;
    struct State {
        Frame frame;
        HostCompletionTicket ticket;
        bool resumed { };
        std::shared_ptr<FilePageRead> page {};
    };
    boost::container::small_vector<State, 1> states_;

    template <class Predicate> void remove_if(Predicate predicate)
    {
        states_.erase(std::remove_if(states_.begin(), states_.end(), predicate), states_.end());
    }

    static bool active(const Frame& frame, Clock::time_point now)
    {
        return now < frame.started + std::chrono::milliseconds { 100 };
    }

public:
    std::optional<std::size_t> observe(const Snapshot& display, Clock::time_point now)
    {
        remove_if([&](const State& state) {
            return !active(state.frame, now) ||
                std::ranges::find(display.inflight, state.frame) == display.inflight.end();
        });
        for (const auto& frame : display.inflight)
            if (active(frame, now))
                return frame.processor;
        return std::nullopt;
    }

    void retire(std::size_t processor)
    {
        remove_if([processor](const State& state) {
            return state.frame.processor == processor;
        });
    }

    void park(const Snapshot& display, std::size_t processor,
        const HostCompletionTicket& ticket, Clock::time_point now,
        const std::shared_ptr<FilePageRead>& page = {})
    {
        observe(display, now);
        retire(processor);
        if (!ticket && !page)
            return;
        for (const auto& frame : display.inflight)
            if (frame.processor == processor && active(frame, now))
                states_.push_back({ frame, ticket, false, page });
    }

    [[nodiscard]] bool waiting(std::size_t processor) const
    {
        return std::ranges::any_of(states_, [processor](const State& state) {
            return state.frame.processor == processor && !state.resumed;
        });
    }

    void delivered(std::size_t processor, const HostCompletionTicket& ticket,
        EventDelivery outcome, const HostCompletionTicket& next_ticket)
    {
        remove_if([&](const State& state) {
            return state.frame.processor == processor && !state.resumed &&
                (ticket != state.ticket || outcome == EventDelivery::TopologyChanged ||
                    (outcome == EventDelivery::AdvancedReparked && !next_ticket) ||
                    (state.page && outcome == EventDelivery::CompletedRunnable && !state.page->ready()));
        });
        for (auto& state : states_) {
            if (state.frame.processor != processor || state.resumed)
                continue;
            if (outcome == EventDelivery::AdvancedReparked || outcome == EventDelivery::CompletedRunnable) {
                state.page.reset();
                state.ticket = next_ticket;
                state.resumed = outcome == EventDelivery::CompletedRunnable;
            }
        }
    }

    [[nodiscard]] bool resumed(std::size_t processor) const
    {
        return std::ranges::any_of(states_, [processor](const State& state) {
            return state.frame.processor == processor && state.resumed;
        });
    }

    [[nodiscard]] std::optional<std::size_t> preferred() const
    {
        for (const auto& state : states_)
            if (state.resumed)
                return state.frame.processor;
        return std::nullopt;
    }
};

// Retain the original name for existing JIT callers.
using JitFrameContinuation = FrameContinuation;

// A guest yield belongs to the exact frame, independently of the current
// display owner. Neither a different submission nor a zero-tick dispatch
// is service by another guest thread.
class JitFrameYield {
    using Snapshot = CompatibilityKernel::DisplayVSyncSchedulingSnapshot;
    std::optional<Snapshot::Inflight> frame_;
    std::uint32_t process_ { };

public:
    void record(XnuThreadId issuer, const Snapshot& display)
    {
        // The most recently entered callback owns this thread's yield.
        // A connection's iteration order carries no scheduling meaning.
        const Snapshot::Inflight* current = nullptr;
        for (const auto& frame : display.inflight)
            if (frame.processor == issuer.thread && (!current || frame.started > current->started))
                current = &frame;
        if (current) {
            process_ = issuer.process;
            frame_ = *current;
        }
    }

    [[nodiscard]] std::optional<XnuThreadId> issuer() const
    {
        if (!frame_)
            return std::nullopt;
        return XnuThreadId { process_, static_cast<std::uint32_t>(frame_->processor) };
    }

    void observe(const Snapshot& display)
    {
        if (frame_ && std::ranges::find(display.inflight, *frame_) == display.inflight.end())
            frame_.reset();
    }

    void executed(XnuThreadId thread, std::uint64_t ticks)
    {
        if (ticks && issuer() != thread)
            frame_.reset();
    }
};

} // namespace ilemu::runtime_detail
