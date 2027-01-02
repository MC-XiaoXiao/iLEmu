/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#if defined(__ANDROID__)
#include "../../foundation/include/foundation/android_thread_affinity.hpp"
#endif
#if defined(__linux__)
#include <pthread.h>
#endif

#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <sys/wait.h>
#include <thread>
#include <utility>

#if defined(__ANDROID__)
#include <android/api-level.h>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <sys/system_properties.h>
#endif

namespace ilemu::execution::native_a32 {

// One bounded queue per executor factory. A stopped child can still hold
// physical slots until waitpid confirms its death. Never queue a bare PID
// separately from the ownership of those slots.
class RunnerReaper {
public:
    struct CapacityReached {};

#if defined(__ANDROID__)
    // Sample the platform flag at session start, before warming the pool.
    // Android 12L added the opt-out. Unknown or unreadable values retain
    // the guard. Never modify the system setting on the user's behalf.
    static void refresh_child_limit() noexcept
    {
        if (android_get_device_api_level() < 32)
            return;
        const char* monitor = std::getenv("ILEMU_ANDROID_MONITOR_PHANTOM_PROCS");
        char property[PROP_VALUE_MAX] {};
        if (!monitor || !*monitor) {
            __system_property_get("persist.sys.fflag.override.settings_enable_monitor_phantom_procs",
                property);
            monitor = property;
        }
        monitor_disabled_.store(strcasecmp(monitor, "false") == 0 || std::strcmp(monitor, "0") == 0,
            std::memory_order_relaxed);
    }
#endif

    // Android 12+ counts all app children, including warm helpers, against
    // a shared phantom-process limit (normally 32). Leave some headroom.
    static bool at_capacity() noexcept
    {
        return limit_ && children_.load(std::memory_order_relaxed) >= limit_ && !monitor_disabled_;
    }

    static bool reserve() noexcept
    {
        if (!limit_)
            return true;
        auto count = children_.load(std::memory_order_relaxed);
        // Track outstanding children even when the current session opted
        // out, since their reaper can outlive a change in platform policy.
        while (count < limit_ || monitor_disabled_) {
            if (children_.compare_exchange_weak(count, count + 1, std::memory_order_relaxed))
                return true;
        }
        return false;
    }

    static void release() noexcept
    {
        if (limit_)
            children_.fetch_sub(1, std::memory_order_relaxed);
    }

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
#if defined(__ANDROID__)
    static inline const unsigned limit_ = android_get_device_api_level() >= 31 ? 28U : 0U;
    static inline std::atomic<bool> monitor_disabled_ {};
#else
    static constexpr unsigned limit_ = 0;
    static constexpr bool monitor_disabled_ = false;
#endif
    static inline std::atomic<unsigned> children_ {};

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
            release();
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
