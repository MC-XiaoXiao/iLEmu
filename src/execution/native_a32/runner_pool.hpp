/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "runner_reaper.hpp"
#include "runner_session.hpp"

#if defined(__ANDROID__)
#include "../../foundation/include/foundation/android_thread_affinity.hpp"
#endif
#if defined(__linux__)
#include <pthread.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace ilemu::execution::native_a32 {

// One pool per executor factory and executable. Only checked-out sessions own guest state.
class RunnerPool final : public NativeMemorySession::Pool, public std::enable_shared_from_this<RunnerPool> {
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

    ~RunnerPool() override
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

    void recycle(std::unique_ptr<NativeMemorySession> session) override
    {
        {
            std::lock_guard lock(mutex_);
            pending_.push_back(std::move(session));
        }
        work_.notify_one();
    }

    void trim_idle() override
    {
        decltype(ready_) excess;
        decltype(pending_) retired;
        std::lock_guard lock(mutex_);
        retired.swap(pending_);
        ++trim_generation_;
        target_ = std::min(count_, std::size_t { 2 });
        idle_at_ = Clock::now();
        while (count_ > target_) {
            const auto index = count_ - 1;
            excess[index] = pop_oldest();
        }
    }

    // Wakes do not start a launch burst. Only take pristine workers, so a
    // previous task's retained PROT_NONE reservations cannot shadow live VM.
    std::unique_ptr<RunnerSession> take_for_wake()
    {
        std::unique_ptr<RunnerSession> spare;
        {
            std::lock_guard lock(mutex_);
            if (count_ && !ready_.front()->reused)
                spare = pop_oldest();
            // A simultaneous wake must not cancel an active launch refill.
            target_ = Clock::now() < idle_at_ ? std::max(target_, std::size_t { 2 }) : 2;
            retry_ = true;
        }
        work_.notify_all();
        return claim(std::move(spare));
    }

    std::unique_ptr<RunnerSession> take()
    {
        std::unique_ptr<RunnerSession> spare;
        {
            std::lock_guard lock(mutex_);
            const auto now = Clock::now();
            if (count_)
                spare = std::move(ready_[--count_]);
            // Recycle above the low-water mark without forking per exec.
            // Do not drain the last spares or discard a launch in progress
            // just because the most recent claim happened to be recycled.
            if (spare && spare->reused)
                target_ = now < idle_at_
                    ? std::clamp(count_ + warming_, std::size_t { 2 }, ready_.size()) : 1;
            else
                target_ = now < idle_at_ ? ready_.size() : 2;
            idle_at_ = now + burst_window;
            retry_ = true;
        }
        work_.notify_all();
        return claim(std::move(spare));
    }

    const std::shared_ptr<RunnerReaper> reaper = std::make_shared<RunnerReaper>();

    bool request_replacement(bool waking)
    {
        // A wake requires a pristine address layout. At capacity an
        // all-recycled pool would otherwise keep requesting a child that
        // can never be spawned. Drop one outside the pool lock.
        std::unique_ptr<RunnerSession> excess;
        std::lock_guard lock(mutex_);
        if (waking && !warming_ && count_ && ready_.front()->reused) {
            excess = pop_oldest();
            return true;
        }
        return count_ || warming_ || resetting_ || !pending_.empty();
    }

private:
    using Clock = std::chrono::steady_clock;
    static constexpr auto burst_window = std::chrono::seconds { 8 };

    static std::unique_ptr<RunnerSession> claim(std::unique_ptr<RunnerSession> spare)
    {
        if (!spare || !spare->runner.waiting_for_first_command())
            return {};
#if defined(__ANDROID__)
        // A warmer may have preceded mask publication. Refresh before the
        // new owner's image probes, outside the pool lock.
        ExchangeScope::place_new_runner(spare->runner.process_id());
#endif
        return spare;
    }

    std::unique_ptr<RunnerSession> pop_oldest()
    {
        auto oldest = std::move(ready_[0]);
        std::move(ready_.begin() + 1, ready_.begin() + count_, ready_.begin());
        --count_;
        return oldest;
    }

    void warm()
    {
#if defined(__linux__)
        pthread_setname_np(pthread_self(), "ilemu-rpool");
#endif
#if defined(__ANDROID__)
        ilemu::prefer_android_helper_cores();
#endif
        std::unique_lock lock(mutex_);
        while (!stopping_.load(std::memory_order_relaxed)) {
            if (target_ > 2 && Clock::now() >= idle_at_)
                target_ = 2;
            if (!pending_.empty()) {
                auto session = std::move(pending_.front());
                pending_.pop_front();
                ++resetting_;
                const auto generation = trim_generation_;
                lock.unlock();
                const bool reset = session->host_process_id() && session->reset_for_exec();
                if (reset)
                    session->trim_idle();
                lock.lock();
                --resetting_;
                std::unique_ptr<RunnerSession> excess;
                if (reset && !stopping_ && generation == trim_generation_) {
                    if (count_ == ready_.size())
                        excess = pop_oldest();
                    session->reused = true;
                    ready_[count_++].reset(static_cast<RunnerSession*>(session.release()));
                    target_ = std::max(target_, count_);
                    work_.notify_all();
                }
                lock.unlock();
                session.reset();
                excess.reset();
                lock.lock();
            } else if (count_ > target_) {
                auto excess = pop_oldest();
                lock.unlock();
                excess.reset();
                lock.lock();
            } else if (count_ + warming_ < target_ && retry_ && !RunnerReaper::at_capacity()) {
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
                if (spare && count_ < target_) {
                    // Keep recycled images ahead of fresh helpers on take().
                    std::move_backward(ready_.begin(), ready_.begin() + count_, ready_.begin() + count_ + 1);
                    ready_[0] = std::move(spare);
                    ++count_;
                    work_.notify_all();
                } else if (spare) {
                    // A reset or trim won the race. Retire outside the
                    // claim lock, just as for excess recycled sessions.
                    lock.unlock();
                    spare.reset();
                    lock.lock();
                }
            } else if (target_ > 2) {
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
    std::array<std::unique_ptr<RunnerSession>, 6> ready_;
    std::deque<std::unique_ptr<NativeMemorySession>> pending_;
    std::size_t trim_generation_ = 0;
    std::size_t warming_ = 0, resetting_ = 0, count_ = 0, target_ = ready_.size();
    Clock::time_point idle_at_ = Clock::now() + burst_window;
    std::atomic_bool stopping_ = false;
    bool retry_ = true;
    std::thread worker_, burst_worker_;
};

} // namespace ilemu::execution::native_a32
