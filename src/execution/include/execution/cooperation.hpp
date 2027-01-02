/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <atomic>
#include <cstdint>

namespace ilemu::execution {

// Host publishers only advance a generation. CPU callbacks consume it at
// existing cooperative checkpoints, without touching mutable Guest state.
class GuestCooperationSignal {
public:
    void notify(std::memory_order order = std::memory_order_release) noexcept
    {
        generation_.fetch_add(1, order);
    }
    [[nodiscard]] std::uint64_t generation(std::memory_order order = std::memory_order_acquire) const noexcept
    {
        return generation_.load(order);
    }
private:
    std::atomic<std::uint64_t> generation_ { };
};

class GuestCooperationScope {
public:
    GuestCooperationScope(const GuestCooperationSignal* signal,
        std::uint64_t observed,
        const GuestCooperationSignal* commit_signal = nullptr,
        std::uint64_t commit_observed = 0) noexcept
        : previous_signal_ { signal_ }, previous_observed_ { observed_ }
        , previous_commit_signal_ { commit_signal_ }
        , previous_commit_observed_ { commit_observed_ }
    {
        signal_ = signal;
        observed_ = observed;
        commit_signal_ = commit_signal;
        commit_observed_ = commit_observed;
    }
    ~GuestCooperationScope()
    {
        signal_ = previous_signal_;
        observed_ = previous_observed_;
        commit_signal_ = previous_commit_signal_;
        commit_observed_ = previous_commit_observed_;
    }
    GuestCooperationScope(const GuestCooperationScope&) = delete;
    GuestCooperationScope& operator=(const GuestCooperationScope&) = delete;
    [[nodiscard]] static bool requested(std::memory_order order = std::memory_order_acquire) noexcept
    {
        return (signal_ && signal_->generation(order) != observed_) ||
            (commit_signal_ && commit_signal_->generation(order) != commit_observed_);
    }
private:
    const GuestCooperationSignal* previous_signal_;
    std::uint64_t previous_observed_;
    const GuestCooperationSignal* previous_commit_signal_;
    std::uint64_t previous_commit_observed_;
    inline static thread_local const GuestCooperationSignal* signal_ { };
    inline static thread_local std::uint64_t observed_ { };
    inline static thread_local const GuestCooperationSignal* commit_signal_ { };
    inline static thread_local std::uint64_t commit_observed_ { };
};

} // namespace ilemu::execution
