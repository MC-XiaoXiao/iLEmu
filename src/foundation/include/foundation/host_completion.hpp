// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace ilemu {

struct HostCompletionToken {
    std::size_t processor;
    std::uint64_t generation;
};

class HostCompletionQueue {
public:
    void set_wake(std::function<void()> wake)
    {
        std::lock_guard lock { mutex_ };
        wake_ = std::move(wake);
    }
    void publish(HostCompletionToken token)
    {
        std::lock_guard lock { mutex_ };
        pending_.push_back(token);
        pending_count_.store(pending_.size(), std::memory_order_release);
        if (wake_)
            wake_();
    }
    [[nodiscard]] bool pending() const
    {
        return pending_count_.load(std::memory_order_acquire) != 0;
    }
    [[nodiscard]] std::vector<HostCompletionToken> take()
    {
        if (!pending())
            return {};
        std::lock_guard lock { mutex_ };
        std::vector<HostCompletionToken> result;
        result.swap(pending_);
        pending_count_.store(0, std::memory_order_release);
        return result;
    }

private:
    std::mutex mutex_;
    std::vector<HostCompletionToken> pending_;
    std::atomic<std::size_t> pending_count_ { };
    std::function<void()> wake_;
};

class HostCompletionSource {
public:
    void subscribe(const std::shared_ptr<HostCompletionQueue>& queue,
        HostCompletionToken token)
    {
        std::lock_guard lock { mutex_ };
        if (completed_)
            queue->publish(token);
        else
            listeners_.push_back({ queue, token });
    }
    void complete()
    {
        std::lock_guard lock { mutex_ };
        assert(!completed_);
        completed_ = true;
        for (const auto& listener : listeners_)
            if (auto queue = listener.queue.lock())
                queue->publish(listener.token);
        listeners_.clear();
    }

private:
    struct Listener {
        std::weak_ptr<HostCompletionQueue> queue;
        HostCompletionToken token;
    };
    std::mutex mutex_;
    bool completed_ { };
    std::vector<Listener> listeners_;
};

} // namespace ilemu
