/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#if defined(__ANDROID__)
#include "execution/factory.hpp"
#include "execution/native_dispatch.hpp"
#include "../../foundation/include/foundation/android_thread_affinity.hpp"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <dirent.h>
#include <memory>
#include <mutex>
#include <sched.h>
#include <stdlib.h>

namespace ilemu::execution::native_a32 {

enum class RunnerPlacement { Foreground, Background };

// Bound speculative IPC polling across synchronous runner handoffs.
class ExchangeScope final : public ExecutorFactory::ControlScope {
public:
    using ControlMode = ExecutorFactory::ControlMode;

    static std::unique_ptr<ControlScope> enter(std::size_t channels,
        ControlMode mode = ControlMode::Interactive)
    {
        if (channels != 1 || active_)
            return {};
        auto scope = std::make_unique<ExchangeScope>();
        scope->interactive_mode_ = mode != ControlMode::Headless;
        // Keep the policy hint even when a single CPU requires blocking IPC.
        cpu_set_t allowed {};
        scope->polling_ = sched_getaffinity(0, sizeof(allowed), &allowed) == 0 &&
            CPU_COUNT(&allowed) >= 2;
        if (scope->polling_)
            scope->select_cpus(allowed);
        active_ = scope.get();
        return scope;
    }

    ~ExchangeScope() override
    {
        if (active_ == this) {
            {
                std::lock_guard lock(helper_mutex_);
                background_throttled_.store(false, std::memory_order_relaxed);
                background_isolated_.store(false, std::memory_order_relaxed);
                helper_mask_ = helper_little_ = {};
            }
            if (CPU_COUNT(&foreground_mask_))
                sched_setaffinity(0, sizeof(original_), &original_);
            active_ = nullptr;
        }
    }

    static ExchangeScope* current() noexcept { return active_ && active_->polling_ ? active_ : nullptr; }

    void set_background_isolated(bool isolated) noexcept override
    {
        if (!interactive_mode_)
            return;
        // Isolate background runners to little cores only after boot UI settles
        // so boot-critical XPC dependencies keep full fast-cluster throughput.
        background_throttled_.store(isolated, std::memory_order_relaxed);
        background_isolated_.store(isolated && has_little_, std::memory_order_relaxed);
    }

    static bool background_throttled() noexcept
    {
        return background_throttled_.load(std::memory_order_relaxed);
    }

    static bool background_isolated() noexcept
    {
        return background_isolated_.load(std::memory_order_relaxed);
    }

    struct DispatchPolicy {
        RunnerPlacement placement;
        bool host_background;
    };

    static DispatchPolicy dispatch_policy(bool background) noexcept
    {
        return { background && background_isolated() ? RunnerPlacement::Background : RunnerPlacement::Foreground,
            background && background_throttled() };
    }

    // A cold spawn must not migrate a persistent worker. Set the child's
    // initial mask here, then verify the whole process on its first lease.
    static void place_new_runner(pid_t child) noexcept
    {
        const auto* dispatch = NativeDispatchScope::current();
        const auto mask = helper_mask(dispatch_policy(dispatch && dispatch->background).placement);
        if (CPU_COUNT(&mask))
            sched_setaffinity(child, sizeof(mask), &mask);
    }

    static void place_carrier(pid_t tid, RunnerPlacement placement, cpu_set_t& previous) noexcept
    {
        // Both direct and sibling carriers need to run alongside the polling
        // owner. Neither may inherit its dedicated Prime CPU.
        const auto mask = helper_mask(placement);
        // Reuse the placement until the role or process-wide mask changes.
        if (CPU_EQUAL(&mask, &previous))
            return;
        if (CPU_COUNT(&mask) && sched_setaffinity(tid, sizeof(mask), &mask) == 0)
            previous = mask;
    }

    static bool place_helper_runner(pid_t pid, RunnerPlacement placement) noexcept
    {
        const auto mask = helper_mask(placement);
        return CPU_COUNT(&mask) && apply_mask_to_process(pid, mask);
    }

    // Displaced runners park independently. Keep their shared offers open.
    void track() noexcept
    {
        // Android can reset affinity when a cluster goes offline. Sample
        // placement occasionally, never on every synchronous handoff.
        if (++exchanges_ % 256U == 0 && CPU_COUNT(&owner_)) {
            const int cpu = sched_getcpu();
            if (cpu >= 0 && cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &owner_))
                sched_setaffinity(0, sizeof(owner_), &owner_);
        }
    }

    void on_idle() noexcept override {}

private:
    // Short serial bursts often end before Android migrates a woken
    // helper off an efficiency core. Keep both ends of the exchange on
    // the faster clusters when the allowed set has room for both.
    void select_cpus(const cpu_set_t& allowed) noexcept
    {
        const auto clusters = android_cpu_clusters(allowed);
        if (!CPU_COUNT(&clusters.fast))
            return;
        if (clusters.can_reserve_prime() &&
            !sched_setaffinity(0, sizeof(clusters.prime), &clusters.prime)) {
            owner_ = clusters.prime;
        } else {
            // Leave homogeneous masks alone. With multiple peak CPUs, or
            // too few peers for a split, share the whole fast cluster.
            if (CPU_EQUAL(&clusters.fast, &allowed) ||
                sched_setaffinity(0, sizeof(clusters.fast), &clusters.fast))
                return;
            owner_ = clusters.fast;
        }
        original_ = allowed;
        foreground_mask_ = clusters.worker_mask(allowed, owner_);
        std::lock_guard lock(helper_mutex_);
        helper_mask_ = foreground_mask_;
        helper_little_ = clusters.little;
        has_little_ = CPU_COUNT(&clusters.little) > 0;
        background_isolated_.store(false, std::memory_order_relaxed);
    }

    static cpu_set_t helper_mask(RunnerPlacement placement) noexcept
    {
        std::lock_guard lock(helper_mutex_);
        if (placement == RunnerPlacement::Background)
            return helper_little_;
        return helper_mask_;
    }

    static bool apply_mask_to_process(pid_t pid, const cpu_set_t& allowed) noexcept
    {
        // Intersecting with the previous foreground placement would prevent widening.
        bool success = sched_setaffinity(pid, sizeof(allowed), &allowed) == 0;
        // Move runner worker threads that started before ExchangeScope::enter() too.
        char path[48];
        std::snprintf(path, sizeof(path), "/proc/%d/task", static_cast<int>(pid));
        auto* dir = opendir(path);
        if (!dir)
            return false;
        for (;;) {
            errno = 0;
            const auto* entry = readdir(dir);
            if (!entry) {
                success = success && errno == 0;
                break;
            }
            char* end = nullptr;
            const long tid = strtol(entry->d_name, &end, 10);
            if (end && *end == '\0' && tid > 0 && static_cast<pid_t>(tid) != pid &&
                sched_setaffinity(static_cast<pid_t>(tid), sizeof(allowed), &allowed) != 0 &&
                errno != ESRCH && errno != ENOENT)
                success = false;
        }
        closedir(dir);
        return success;
    }

    bool polling_ {}, interactive_mode_ {}, has_little_ {};
    unsigned exchanges_ {};
    cpu_set_t original_ {}, foreground_mask_ {}, owner_ {};

    static inline thread_local ExchangeScope* active_ = nullptr;
    static inline std::mutex helper_mutex_;
    static inline cpu_set_t helper_mask_ {}, helper_little_ {};
    static inline std::atomic_bool background_isolated_ {}, background_throttled_ {};
};

} // namespace ilemu::execution::native_a32
#endif
