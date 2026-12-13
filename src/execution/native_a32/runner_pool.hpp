/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "runner_session.hpp"

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace ilemu::execution::native_a32 {

// One spare helper per executor factory. The background lane completes
// HELLO only. An address space takes ownership before any mapping or RUN.
class RunnerPool {
public:
    explicit RunnerPool(const std::filesystem::path& path)
        : path_(path), worker_(&RunnerPool::warm, this)
    {
    }

    ~RunnerPool()
    {
        {
            std::lock_guard lock(mutex_);
            stopping_.store(true, std::memory_order_relaxed);
        }
        work_.notify_one();
        worker_.join();
    }

    std::unique_ptr<RunnerSession> take()
    {
        std::unique_ptr<RunnerSession> spare;
        {
            std::lock_guard lock(mutex_);
            spare = std::move(ready_);
            requested_ = true;
        }
        work_.notify_one();
        if (spare && !spare->runner.waiting_for_first_command())
            return {};
        return spare;
    }

private:
    void warm()
    {
        std::unique_lock lock(mutex_);
        for (;;) {
            work_.wait(lock, [&] {
                return stopping_.load(std::memory_order_relaxed) || requested_;
            });
            if (stopping_.load(std::memory_order_relaxed))
                return;
            requested_ = false;
            lock.unlock();
            std::unique_ptr<RunnerSession> spare;
            try {
                spare = std::make_unique<RunnerSession>(path_, &stopping_);
            } catch (...) {
                // Retry only on demand. A cold claim uses the regular launch
                // path, which reports errors for the actual guest process.
            }
            lock.lock();
            if (spare) {
                ready_ = std::move(spare);
                requested_ = false;
            }
        }
    }

    const std::filesystem::path path_;
    std::mutex mutex_;
    std::condition_variable work_;
    std::unique_ptr<RunnerSession> ready_;
    std::atomic_bool stopping_ = false;
    bool requested_ = true;
    std::thread worker_;
};

} // namespace ilemu::execution::native_a32
