/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#if defined(__ANDROID__)
#include "execution/factory.hpp"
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

enum class RunnerPlacement { Foreground, Wide, Background };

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
            scope->select_cpus(allowed, mode);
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
                helper_mask_ = helper_wide_ = helper_little_ = {};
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
        std::lock_guard lock(helper_mutex_);
        background_throttled_.store(isolated, std::memory_order_relaxed);
        background_isolated_.store(isolated && can_isolate_, std::memory_order_relaxed);
    }

    static bool background_throttled() noexcept
    {
        return background_throttled_.load(std::memory_order_relaxed);
    }

    static bool background_isolated() noexcept
    {
        return background_isolated_.load(std::memory_order_relaxed);
    }

    // Cache the effective placement so a display transition also moves an
    // already-running daemon, even if its guest scheduling class is unchanged.
    static RunnerPlacement placement(bool background, bool wide = false) noexcept
    {
        if (background)
            return background_isolated() ? RunnerPlacement::Background : RunnerPlacement::Foreground;
        return wide ? RunnerPlacement::Wide : RunnerPlacement::Foreground;
    }

    struct DispatchPolicy {
        RunnerPlacement placement;
        bool host_background;
    };

    static DispatchPolicy dispatch_policy(bool background, bool wide = false) noexcept
    {
        if (!background)
            return { placement(false, wide), false };
        // Read both hints on the same side of a display transition.
        std::lock_guard lock(helper_mutex_);
        return { placement(true, wide), background_throttled() };
    }

    template<class Spawn>
    static int spawn_helper_runner(Spawn spawn)
    {
        if (const auto* scope = current())
            return scope->spawn_runner(spawn);
        const auto mask = helper_mask(RunnerPlacement::Foreground);
        cpu_set_t saved {};
        if (!CPU_COUNT(&mask) || sched_getaffinity(0, sizeof(saved), &saved) != 0 ||
            sched_setaffinity(0, sizeof(mask), &mask) != 0)
            return spawn();
        RestoreAffinity restore { saved };
        return spawn();
    }

    static void place_carrier(pid_t tid, RunnerPlacement placement, cpu_set_t& previous, unsigned& uses) noexcept
    {
        // Both direct and sibling carriers need to run alongside the polling
        // owner. Neither may inherit its dedicated Prime CPU.
        const auto mask = helper_mask(placement);
        // A persistent carrier can be leased thousands of times on one
        // mask. Reassert it periodically for hotplug, as on the owner, and
        // retry a failed placement on the very next lease.
        if (uses && uses < 256U && CPU_EQUAL(&mask, &previous)) {
            ++uses;
            return;
        }
        uses = 0;
        if (CPU_COUNT(&mask) && sched_setaffinity(tid, sizeof(mask), &mask) == 0) {
            previous = mask;
            uses = 1;
        }
    }

    static bool place_helper_runner(pid_t pid, RunnerPlacement placement) noexcept
    {
        const auto mask = helper_mask(placement);
        return CPU_COUNT(&mask) && apply_mask_to_process(pid, mask);
    }

    // A cold runner and its worker manager inherit the spawning thread's
    // affinity. Give them the helper mask before either can start.
    template<class Spawn>
    int spawn_runner(Spawn spawn) const
    {
        if (!split_ || sched_setaffinity(0, sizeof(foreground_mask_), &foreground_mask_))
            return spawn();
        RestoreAffinity restore { owner_ };
        return spawn();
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
    struct RestoreAffinity {
        const cpu_set_t& saved;
        ~RestoreAffinity() { sched_setaffinity(0, sizeof(saved), &saved); }
    };

    // Short serial bursts often end before Android migrates a woken
    // helper off an efficiency core. Keep both ends of the exchange on
    // the faster clusters when the allowed set has room for both.
    void select_cpus(const cpu_set_t& allowed, ControlMode mode) noexcept
    {
        const auto clusters = android_cpu_clusters(allowed);
        if (CPU_COUNT(&clusters.fast) < 2)
            return;
        if (clusters.can_reserve_prime() &&
            !sched_setaffinity(0, sizeof(clusters.prime), &clusters.prime)) {
            split_ = true;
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
        can_isolate_ = mode == ControlMode::Interactive && CPU_COUNT(&clusters.little);
        std::lock_guard lock(helper_mutex_);
        helper_mask_ = foreground_mask_;
        helper_wide_ = clusters.fast;
        helper_little_ = clusters.little;
    }

    static cpu_set_t helper_mask(RunnerPlacement placement) noexcept
    {
        std::lock_guard lock(helper_mutex_);
        if (placement == RunnerPlacement::Wide)
            return helper_wide_;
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

    bool polling_ {}, split_ {}, interactive_mode_ {}, can_isolate_ {};
    unsigned exchanges_ {};
    cpu_set_t original_ {}, foreground_mask_ {}, owner_ {};

    static inline thread_local ExchangeScope* active_ = nullptr;
    static inline std::mutex helper_mutex_;
    static inline cpu_set_t helper_mask_ {}, helper_wide_ {}, helper_little_ {};
    static inline std::atomic_bool background_isolated_ {}, background_throttled_ {};
};

} // namespace ilemu::execution::native_a32
#endif
