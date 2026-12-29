/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#if defined(__ANDROID__)
#include "execution/factory.hpp"
#include "runner/run_exchange.h"

#include <algorithm>
#include <cstdio>
#include <dirent.h>
#include <memory>
#include <mutex>
#include <sched.h>
#include <stdlib.h>

namespace ilemu::execution::native_a32 {

// Bound speculative IPC polling across synchronous runner handoffs.
class ExchangeScope final : public ExecutorFactory::ControlScope {
public:
    using ControlMode = ExecutorFactory::ControlMode;

    static std::unique_ptr<ControlScope> enter(std::size_t channels,
        ControlMode mode = ControlMode::Interactive)
    {
        if (channels != 1 || active_)
            return {};
        // A single allowed CPU cannot make progress on both sides of
        // a polling exchange. Use blocking IPC there.
        cpu_set_t allowed {};
        if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0 || CPU_COUNT(&allowed) < 2)
            return {};
        auto scope = std::make_unique<ExchangeScope>();
        scope->mode_ = mode;
        if (mode != ControlMode::Headless)
            scope->select_cpus(allowed);
        if (CPU_COUNT(&scope->foreground_mask_)) {
            std::lock_guard lock(helper_mutex_);
            helper_mask_ = scope->foreground_mask_;
            helper_prime_ = scope->split_ ? scope->owner_ : helper_mask_;
            helper_siblings_ = scope->original_;
            if (scope->split_)
                CPU_XOR(&helper_siblings_, &scope->original_, &helper_prime_);
            helper_background_ = scope->background_mask_;
            has_helper_mask_ = true;
        }
        active_ = scope.get();
        return scope;
    }

    ~ExchangeScope() override
    {
        if (active_ == this) {
            if (CPU_COUNT(&foreground_mask_)) {
                {
                    std::lock_guard lock(helper_mutex_);
                    has_helper_mask_ = false;
                }
                sched_setaffinity(0, sizeof(original_), &original_);
            }
            active_ = nullptr;
        }
    }

    static ExchangeScope* current() noexcept { return active_; }

    template<class Spawn>
    static int spawn_helper_runner(Spawn spawn)
    {
        if (const auto* scope = current())
            return scope->spawn_runner(spawn);
        cpu_set_t mask {};
        bool has_mask;
        {
            std::lock_guard lock(helper_mutex_);
            has_mask = has_helper_mask_;
            mask = helper_mask_;
        }
        cpu_set_t saved {};
        if (!has_mask || sched_getaffinity(0, sizeof(saved), &saved) != 0 ||
            sched_setaffinity(0, sizeof(mask), &mask) != 0)
            return spawn();
        struct RestoreAffinity {
            const cpu_set_t& saved;
            ~RestoreAffinity() { sched_setaffinity(0, sizeof(saved), &saved); }
        } restore { saved };
        return spawn();
    }

    static void place_carrier(pid_t tid, bool direct, cpu_set_t& previous, unsigned& uses) noexcept
    {
        cpu_set_t mask {};
        {
            std::lock_guard lock(helper_mutex_);
            if (!has_helper_mask_) {
                uses = 0;
                return;
            }
            mask = direct ? helper_prime_ : helper_siblings_;
        }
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

    static void place_helper_runner(pid_t pid, bool background) noexcept
    {
        if (const auto* scope = current()) {
            scope->place_runner(pid, background);
            return;
        }
        cpu_set_t mask {};
        {
            std::lock_guard lock(helper_mutex_);
            if (!has_helper_mask_)
                return;
            mask = background ? helper_background_ : helper_mask_;
        }
        apply_mask_to_process(pid, mask);
    }

    // A cold runner and its worker manager inherit the spawning thread's
    // affinity. Give them the helper mask before either can start.
    template<class Spawn>
    int spawn_runner(Spawn spawn) const
    {
        if (!split_ || sched_setaffinity(0, sizeof(foreground_mask_), &foreground_mask_))
            return spawn();
        const int result = spawn();
        sched_setaffinity(0, sizeof(owner_), &owner_);
        return result;
    }

    void place_runner(pid_t pid, bool background) const noexcept
    {
        if (!CPU_COUNT(&foreground_mask_))
            return;
        apply_mask_to_process(pid, background ? background_mask_ : foreground_mask_);
    }

    // Displaced runners park independently. Keep their shared offers open.
    void track() noexcept
    {
        // Android can reset affinity when a cluster goes offline. Sample
        // placement occasionally, never on every synchronous handoff.
        if ((split_ || shared_fast_) && ++exchanges_ % 256U == 0) {
            const int cpu = sched_getcpu();
            const auto& mask = split_ ? owner_ : foreground_mask_;
            if (cpu >= 0 && cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &mask))
                sched_setaffinity(0, sizeof(mask), &mask);
        }
    }

    void on_idle() noexcept override {}

private:
    // Short serial bursts often end before Android migrates a woken
    // helper off an efficiency core. Keep both ends of the exchange on
    // the faster clusters when the allowed set has room for both.
    void select_cpus(const cpu_set_t& allowed) noexcept
    {
        background_mask_ = allowed;
        unsigned capacity[CPU_SETSIZE] {};
        unsigned peak = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (!CPU_ISSET(cpu, &allowed))
                continue;
            char path[80];
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpu_capacity", cpu);
            auto* file = std::fopen(path, "re");
            if (!file)
                return;
            const auto read = std::fscanf(file, "%u", &capacity[cpu]);
            std::fclose(file);
            if (read != 1 || !capacity[cpu])
                return;
            peak = std::max(peak, capacity[cpu]);
        }
        cpu_set_t fast {}, prime {};
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (capacity[cpu] == peak)
                CPU_SET(cpu, &prime);
            if (capacity[cpu] > peak / 2)
                CPU_SET(cpu, &fast);
        }
        // Keep background daemons off the interactive cluster when both
        // clusters are available. Homogeneous hosts retain the allowed set.
        cpu_set_t little {};
        CPU_XOR(&little, &allowed, &fast);
        const bool separate_background = mode_ == ControlMode::Interactive && CPU_COUNT(&little);
        if (separate_background)
            background_mask_ = little;
        // Leave room for a compute peer alongside the control owner and runner.
        const int minimum = mode_ == ControlMode::InteractiveUniprocessor ? 3 : 4;
        if (CPU_COUNT(&fast) < minimum) {
            // Android may temporarily expose only part of a fast cluster.
            // Share those CPUs between the two ends of the serial exchange.
            // Leave homogeneous and single-fast-CPU masks unchanged.
            if (CPU_COUNT(&fast) < 2 || CPU_EQUAL(&fast, &allowed) ||
                sched_setaffinity(0, sizeof(fast), &fast))
                return;
            shared_fast_ = true;
            original_ = allowed;
            foreground_mask_ = fast;
            return;
        }
        // A synchronous wake can preempt the polling owner on the same
        // CPU. Use a distinct prime core when three fast peers remain.
        if (CPU_COUNT(&fast) - CPU_COUNT(&prime) >= 3 &&
            !sched_setaffinity(0, sizeof(prime), &prime)) {
            split_ = true;
            owner_ = prime;
            if (!separate_background)
                CPU_XOR(&background_mask_, &allowed, &prime);
            CPU_XOR(&fast, &fast, &prime);
        } else if (CPU_EQUAL(&fast, &allowed) || sched_setaffinity(0, sizeof(fast), &fast)) {
            return;
        }
        original_ = allowed;
        foreground_mask_ = fast;
    }

    static void apply_mask_to_process(pid_t pid, const cpu_set_t& preferred) noexcept
    {
        // Intersecting with the previous foreground placement would prevent widening.
        const auto& allowed = preferred;
        sched_setaffinity(pid, sizeof(allowed), &allowed);
        // Move runner worker threads that started before ExchangeScope::enter() too.
        char path[48];
        std::snprintf(path, sizeof(path), "/proc/%d/task", static_cast<int>(pid));
        if (auto* dir = opendir(path)) {
            while (const auto* entry = readdir(dir)) {
                char* end = nullptr;
                const long tid = strtol(entry->d_name, &end, 10);
                if (end && *end == '\0' && tid > 0 && static_cast<pid_t>(tid) != pid)
                    sched_setaffinity(static_cast<pid_t>(tid), sizeof(allowed), &allowed);
            }
            closedir(dir);
        }
    }

    bool split_ {}, shared_fast_ {};
    unsigned exchanges_ {};
    inline static cpu_set_t helper_prime_ {}, helper_siblings_ {};
    cpu_set_t original_ {}, foreground_mask_ {}, background_mask_ {}, owner_ {};

    ControlMode mode_ = ControlMode::Interactive;
    static inline thread_local ExchangeScope* active_ = nullptr;
    static inline std::mutex helper_mutex_;
    static inline cpu_set_t helper_mask_ {}, helper_background_ {};
    static inline bool has_helper_mask_ = false;
};

} // namespace ilemu::execution::native_a32
#endif
