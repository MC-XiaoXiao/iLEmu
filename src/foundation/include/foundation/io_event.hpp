// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "foundation/deadline_queue.hpp"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_set>
#include <vector>

namespace ilemu {

class IoEventQueue {
public:
    using Clock = std::chrono::steady_clock;

    void set_wake(std::function<void()> wake)
    {
        std::lock_guard lock { mutex_ };
        wake_ = std::move(wake);
    }
    void publish(std::uint64_t object)
    {
        std::lock_guard lock { mutex_ };
        if (!posted_.insert(object).second)
            return;
        pending_.push_back(object);
        update_work_locked();
        if (wake_)
            wake_();
    }
    void schedule(std::uint64_t object, std::optional<Clock::time_point> deadline)
    {
        std::lock_guard lock { mutex_ };
        const auto previous = deadlines_.next_deadline();
        if (deadline)
            deadlines_.upsert(object, *deadline);
        else
            deadlines_.erase(object);
        if (previous != deadlines_.next_deadline()) {
            update_work_locked();
            if (wake_)
                wake_();
        }
    }
    [[nodiscard]] bool pending() const
    {
        return (work_.load(std::memory_order_acquire) & posted_events) != 0;
    }
    [[nodiscard]] std::optional<Clock::time_point> next_deadline() const
    {
        if ((work_.load(std::memory_order_acquire) & scheduled_deadlines) == 0)
            return std::nullopt;
        std::lock_guard lock { mutex_ };
        return deadlines_.next_deadline();
    }
    std::vector<std::uint64_t> take()
    {
        if (work_.load(std::memory_order_acquire) == 0)
            return {};
        std::lock_guard lock { mutex_ };
        if (deadlines_.size() != 0) {
            for (const auto object : deadlines_.keys_due(Clock::now())) {
                deadlines_.erase(object);
                if (posted_.insert(object).second)
                    pending_.push_back(object);
            }
        }
        if (pending_.empty())
            return {};
        std::vector<std::uint64_t> result;
        result.swap(pending_);
        posted_.clear();
        update_work_locked();
        return result;
    }

private:
    static constexpr unsigned posted_events = 1U;
    static constexpr unsigned scheduled_deadlines = 2U;

    // Publish both sources together before waking the serial event consumer.
    void update_work_locked()
    {
        const unsigned work = (pending_.empty() ? 0U : posted_events) |
            (deadlines_.size() == 0 ? 0U : scheduled_deadlines);
        if (work != work_.load(std::memory_order_relaxed))
            work_.store(work, std::memory_order_release);
    }

    mutable std::mutex mutex_;
    std::vector<std::uint64_t> pending_;
    std::unordered_set<std::uint64_t> posted_;
    DeadlineQueue<std::uint64_t, Clock::time_point> deadlines_;
    std::atomic<unsigned> work_ { };
    std::function<void()> wake_;
};

class IoEventSource {
public:
    [[nodiscard]] std::uint64_t object() const { return state_->object; }
    void bind(const std::shared_ptr<IoEventQueue>& queue) const
    {
        std::lock_guard lock { state_->mutex };
        if (auto bound = state_->queue.lock()) {
            assert(bound == queue);
            return;
        }
        state_->queue = queue;
        if (state_->deadline)
            queue->schedule(state_->object, state_->deadline);
    }
    std::shared_ptr<void> observe(std::function<void()> callback) const
    {
        auto subscription = std::make_shared<std::function<void()>>(std::move(callback));
        std::lock_guard lock { state_->mutex };
        std::erase_if(state_->observers, [](const auto& observer) { return observer.expired(); });
        state_->observers.push_back(subscription);
        return subscription;
    }
    void signal() const
    {
        std::lock_guard lock { state_->mutex };
        for (const auto& observer : state_->observers)
            if (const auto callback = observer.lock())
                (*callback)();
        if (auto queue = state_->queue.lock())
            queue->publish(state_->object);
    }
    void schedule(std::optional<IoEventQueue::Clock::time_point> deadline) const
    {
        std::lock_guard lock { state_->mutex };
        if (state_->deadline == deadline)
            return;
        state_->deadline = deadline;
        if (auto queue = state_->queue.lock())
            queue->schedule(state_->object, deadline);
    }

private:
    struct State {
        ~State()
        {
            if (deadline)
                if (auto bound = queue.lock())
                    bound->schedule(object, std::nullopt);
        }
        inline static std::atomic<std::uint64_t> next_object { 1 };
        const std::uint64_t object { next_object.fetch_add(1, std::memory_order_relaxed) };
        std::mutex mutex;
        std::weak_ptr<IoEventQueue> queue;
        std::vector<std::weak_ptr<std::function<void()>>> observers;
        std::optional<IoEventQueue::Clock::time_point> deadline;
    };
    std::shared_ptr<State> state_ { std::make_shared<State>() };
};

} // namespace ilemu
