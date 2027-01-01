/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#if defined(__ANDROID__)
#include "../../foundation/include/foundation/android_thread_affinity.hpp"
#endif
#if defined(__linux__)
#include <pthread.h>
#endif

#include <array>
#include <cerrno>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <sys/wait.h>
#include <thread>
#include <utility>

namespace ilemu::execution::native_a32 {

// One bounded queue per executor factory. A stopped child can still hold
// physical slots until waitpid confirms its death. Never queue a bare PID
// separately from the ownership of those slots.
class RunnerReaper {
public:
    RunnerReaper() : worker_([this] { drain(); }) {}
    ~RunnerReaper()
    {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        ready_.notify_one();
        worker_.join();
    }

    // Leave ownership with the caller on pressure, including the child
    // currently being waited on in the bound.
    bool enqueue(pid_t pid, std::shared_ptr<void>& pins) noexcept
    {
        {
            std::lock_guard lock(mutex_);
            if (stopping_ || count_ == queue_.size())
                return false;
            queue_[(head_ + count_++) % queue_.size()] = { pid, std::move(pins) };
        }
        ready_.notify_one();
        return true;
    }

    static void wait(pid_t pid) noexcept
    {
        for (;;) {
            int status = 0;
            const auto result = waitpid(pid, &status, 0);
            if ((result == pid && (WIFEXITED(status) || WIFSIGNALED(status))) ||
                (result < 0 && errno == ECHILD))
                return;
            if (result < 0 && errno != EINTR)
                std::terminate(); // Never recycle a potentially live mapping.
        }
    }

private:
    void drain()
    {
#if defined(__linux__)
        pthread_setname_np(pthread_self(), "ilemu-rreaper");
#endif
#if defined(__ANDROID__)
        ilemu::prefer_android_helper_cores();
#endif
        std::unique_lock lock(mutex_);
        for (;;) {
            ready_.wait(lock, [&] { return stopping_ || count_; });
            if (!count_)
                return;
            auto child = std::move(queue_[head_]);
            lock.unlock();
            wait(child.pid);
            child.pins.reset();
            lock.lock();
            head_ = (head_ + 1) % queue_.size();
            --count_;
        }
    }

    struct Child {
        pid_t pid;
        std::shared_ptr<void> pins;
    };
    std::mutex mutex_;
    std::condition_variable ready_;
    std::array<Child, 8> queue_ {};
    std::size_t head_ = 0, count_ = 0;
    bool stopping_ = false;
    std::thread worker_;
};

} // namespace ilemu::execution::native_a32
