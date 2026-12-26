/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "runner_reaper.hpp"
#include "runner_session.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace ilemu::execution::native_a32 {

// HELLO and private layout only. An address space takes ownership before any mapping or RUN.
class RunnerPool {
public:
    explicit RunnerPool(const std::filesystem::path& path)
        : path_(path), worker_(&RunnerPool::warm, this)
    {
        try {
            burst_worker_ = std::thread(&RunnerPool::warm, this);
        } catch (...) {
            // One warmer is sufficient when the host is thread-limited.
        }
    }

    ~RunnerPool()
    {
        {
            std::lock_guard lock(mutex_);
            stopping_.store(true, std::memory_order_relaxed);
        }
        work_.notify_all();
        worker_.join();
        if (burst_worker_.joinable())
            burst_worker_.join();
    }

    std::unique_ptr<RunnerSession> take()
    {
        std::unique_ptr<RunnerSession> spare;
        {
            std::lock_guard lock(mutex_);
            const auto now = Clock::now();
            target_ = now < idle_at_ ? ready_.size() : 1;
            idle_at_ = now + burst_window;
            if (count_)
                spare = std::move(ready_[--count_]);
            retry_ = true;
        }
        work_.notify_all();
        if (spare && !spare->runner.waiting_for_first_command())
            return {};
        return spare;
    }

    const std::shared_ptr<RunnerReaper> reaper = std::make_shared<RunnerReaper>();

private:
    using Clock = std::chrono::steady_clock;
    static constexpr auto burst_window = std::chrono::seconds { 1 };

    void warm()
    {
        std::unique_lock lock(mutex_);
        while (!stopping_.load(std::memory_order_relaxed)) {
            if (target_ > 1 && Clock::now() >= idle_at_)
                target_ = 1;
            if (count_ > target_) {
                auto excess = std::move(ready_[--count_]);
                lock.unlock();
                excess.reset();
                lock.lock();
            } else if (count_ + warming_ < target_ && retry_) {
                ++warming_;
                lock.unlock();
                std::unique_ptr<RunnerSession> spare;
                try {
                    spare = std::make_unique<RunnerSession>(path_, &stopping_, nullptr, reaper);
                    spare->load_private_layout();
                } catch (...) {
                    spare.reset();
                    // Retry on demand. A cold claim reports actual launch errors.
                }
                lock.lock();
                --warming_;
                retry_ = !!spare;
                if (spare) {
                    ready_[count_++] = std::move(spare);
                    work_.notify_all();
                }
            } else if (target_ > 1) {
                const auto deadline = idle_at_;
                work_.wait_until(lock, deadline);
            } else {
                work_.wait(lock);
            }
        }
    }

    const std::filesystem::path path_;
    std::mutex mutex_;
    std::condition_variable work_;
    std::array<std::unique_ptr<RunnerSession>, 8> ready_;
    std::size_t warming_ = 0, count_ = 0, target_ = ready_.size();
    Clock::time_point idle_at_ = Clock::now() + burst_window;
    std::atomic_bool stopping_ = false;
    bool retry_ = true;
    std::thread worker_, burst_worker_;
};

} // namespace ilemu::execution::native_a32
