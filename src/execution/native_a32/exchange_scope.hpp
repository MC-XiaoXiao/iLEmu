/* SPDX-License-Identifier: GPL-3.0-or-later */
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
#include <sched.h>
#include <stdlib.h>

namespace ilemu::execution::native_a32 {

// The most latency-sensitive live lease determines the shared command owner's role.
enum class RunnerPlacement { Background, Foreground, Direct };

struct RunnerAffinity {
    cpu_set_t mask {};
    RunnerPlacement target {};
    unsigned generation {}, remaining {};
    bool failed {};
};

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
        if (!AndroidWorkerAffinity::try_enter_control())
            return {};
        errno = 0; // -1 is also a valid nice value.
        scope->original_nice_ = getpriority(PRIO_PROCESS, 0);
        scope->restore_nice_ = !errno;
        if (scope->original_nice_ != android_control_nice) {
            setpriority(PRIO_PROCESS, 0, android_control_nice);
            // A denied or clamped boost gets another check on the first
            // exchange, then follows the normal amortized retry cadence.
            if (getpriority(PRIO_PROCESS, 0) != android_control_nice)
                scope->exchanges_ = check_interval - 1;
        }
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
            prime_reserved_ = false;
            exited_boot_ = false;
            background_throttled_.store(false, std::memory_order_relaxed);
            background_isolated_.store(false, std::memory_order_relaxed);
            if (CPU_COUNT(&original_)) {
                sched_setaffinity(0, sizeof(original_), &original_);
                AndroidWorkerAffinity::publish({});
            }
            if (restore_nice_ && getpriority(PRIO_PROCESS, 0) != original_nice_)
                setpriority(PRIO_PROCESS, 0, original_nice_);
            AndroidWorkerAffinity::leave_control();
            active_ = nullptr;
        }
    }

    static ExchangeScope* current() noexcept { return active_ && active_->polling_ ? active_ : nullptr; }
    static bool single_cpu_direct() noexcept
    {
        return active_ && active_->polling_ && CPU_COUNT(&active_->owner_) == 1;
    }

    // Placement follows control ownership even on a single-CPU cpuset.
    static bool owns_control() noexcept { return active_ != nullptr; }

    void set_background_isolated(bool isolated) noexcept override
    {
        if (!interactive_mode_)
            return;
        // Boot fills the fast lanes first and isolates only overflow work.
        background_throttled_.store(isolated, std::memory_order_relaxed);
        background_isolated_.store(isolated && has_little_, std::memory_order_relaxed);
    }

    void set_prime_reserved(bool reserved) noexcept override
    {
        if (!interactive_mode_ || !polling_ || reserved == prime_reserved_ || !CPU_COUNT(&owner_))
            return;
        prime_reserved_ = reserved;
        if (reserved)
            exited_boot_ = true;
        if (prefer_peer() && !peer_pinned() && !try_pin_peer()) {
            share_fast_cores();
            return;
        }
        publish_masks();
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

    static DispatchPolicy dispatch_policy(bool background, bool direct = false) noexcept
    {
        if (direct && !background)
            return { RunnerPlacement::Direct, false };
        return { background && background_isolated() ? RunnerPlacement::Background : RunnerPlacement::Foreground,
            background && background_throttled() };
    }

    // HELLO and image reset precede potentially long layout/probe work. A
    // pooled child can sit idle afterwards, so don't seed its lease cache.
    static void place_new_runner(pid_t child) noexcept
    {
        const auto* dispatch = NativeDispatchScope::current();
        RunnerAffinity initial;
        place_carrier(child, dispatch_policy(dispatch && dispatch->background).placement, initial);
    }

    static void place_carrier(pid_t tid, RunnerPlacement placement, RunnerAffinity& previous) noexcept
    {
        refresh(placement, previous, [tid](const cpu_set_t& mask, int nice, bool moving) {
            return apply(tid, mask, nice, moving);
        });
    }

    template<class IsAsync>
    static void place_helper_runner(pid_t pid, RunnerPlacement placement, RunnerAffinity& previous,
        IsAsync is_async) noexcept
    {
        // The manager creates synchronous slots, any of which can take over
        // the command stream. Async carriers always have their own lease.
        refresh(placement, previous, [&](const cpu_set_t& mask, int nice, bool moving) {
            char path[48];
            std::snprintf(path, sizeof(path), "/proc/%d/task", static_cast<int>(pid));
            auto* dir = opendir(path);
            if (!dir)
                return false;
            bool success = true;
            for (;;) {
                errno = 0;
                const auto* entry = readdir(dir);
                if (!entry) {
                    success = success && errno == 0;
                    break;
                }
                char* end = nullptr;
                const long id = strtol(entry->d_name, &end, 10);
                if (!end || *end != '\0' || id <= 0 || id == pid)
                    continue;
                const auto tid = static_cast<pid_t>(id);
                if (!is_async(tid) && !apply(tid, mask, nice, moving))
                    success = false;
            }
            closedir(dir);
            return success;
        });
    }

    void track() noexcept
    {
        if (++exchanges_ % check_interval != 0)
            return;
        if (getpriority(PRIO_PROCESS, 0) != android_control_nice)
            setpriority(PRIO_PROCESS, 0, android_control_nice);
        // A reset can widen the mask while we still happen to be on an
        // intended CPU. Check the mask itself, amortized across handoffs.
        if (!CPU_COUNT(&owner_))
            return;
        // Recover after a temporary cpuset restriction. A control owner
        // bound to an isolated core must still have a runnable fallback.
        if (prefer_peer() && !peer_pinned() && try_pin_peer()) {
            publish_masks();
            return;
        }
        if (clusters_.can_reserve_prime() && CPU_EQUAL(&owner_, &clusters_.fast) &&
            (try_pin_prime() || pin(clusters_.prime_pair()))) {
            publish_masks();
            return;
        }
        cpu_set_t current {};
        if (sched_getaffinity(0, sizeof(current), &current) || !CPU_EQUAL(&current, &owner_)) {
            // Prime may have gone offline since the initial reservation.
            if (pin(owner_))
                return;
            if (prime_pinned())
                prime_pin_failed_ = true;
            if (prefer_peer() && try_pin_peer())
                publish_masks();
            else if (!CPU_EQUAL(&owner_, &clusters_.fast))
                share_fast_cores();
        }
    }

private:
    static constexpr unsigned check_interval = 256;

    bool pin(const cpu_set_t& mask) noexcept
    {
        if (sched_setaffinity(0, sizeof(mask), &mask))
            return false;
        if (CPU_COUNT(&mask) <= 2) {
            cpu_set_t effective {};
            if (sched_getaffinity(0, sizeof(effective), &effective) || !CPU_EQUAL(&effective, &mask))
                return false;
        }
        owner_ = mask;
        return true;
    }

    bool avoid_prime_only() const noexcept
    {
        return exited_boot_ && clusters_.prime_core_ctl_isolatable;
    }

    // Direct execution alternates between the controller and the guest
    // carrier. Give them one verified CPU so the transport parks the sender
    // instead of polling on a second core. A unique Prime may disappear
    // between frames on core_ctl systems. Prefer it during boot while it lasts.
    bool prefer_peer() const noexcept
    {
        return has_little_ && CPU_COUNT(&clusters_.fast) >= 3 &&
            (prime_pin_failed_ || (exited_boot_ &&
                (clusters_.prime_core_ctl_isolatable || CPU_COUNT(&clusters_.prime) > 1)));
    }

    bool peer_pinned() const noexcept
    {
        return CPU_COUNT(&owner_) == 1 && !prime_pinned();
    }

    bool try_pin_peer() noexcept
    {
        const auto peers = clusters_.helper_mask();
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (!CPU_ISSET(cpu, &peers))
                continue;
            cpu_set_t target {};
            CPU_SET(cpu, &target);
            if (pin(target))
                return true;
        }
        return false;
    }

    bool prime_pinned() const noexcept
    {
        return clusters_.can_reserve_prime() && CPU_COUNT(&owner_) == 1 &&
            CPU_EQUAL(&owner_, &clusters_.prime);
    }

    bool try_pin_prime() noexcept
    {
        if (avoid_prime_only() || prime_pin_failed_ || !clusters_.can_reserve_prime())
            return false;
        if (pin(clusters_.prime))
            return true;
        prime_pin_failed_ = true;
        return false;
    }

    void share_fast_cores() noexcept
    {
        // Some kernels reject Prime alone but allow it with the highest
        // numbered fast peer. A failed pair re-pin falls back to all fast CPUs.
        const auto pair = clusters_.prime_pair();
        if (!clusters_.can_reserve_prime() || !pin(pair)) {
            owner_ = clusters_.fast;
            sched_setaffinity(0, sizeof(owner_), &owner_);
        }
        publish_masks();
    }

    void publish_masks() const noexcept
    {
        if (peer_pinned() && prefer_peer()) {
            auto workers = clusters_.helper_mask();
            CPU_XOR(&workers, &workers, &owner_);
            AndroidWorkerAffinity::publish({ workers, clusters_.little, workers, owner_ });
            return;
        }
        const auto helpers = clusters_.helper_mask();
        const bool paired = clusters_.can_reserve_prime() && CPU_COUNT(&owner_) == 2 &&
            (CPU_COUNT(&clusters_.fast) == 4 || avoid_prime_only());
        // A Prime-only owner always leaves the other fast CPUs to workers.
        // The pair fallback shares Prime with workers until it is reserved.
        const auto workers = paired && prime_reserved_ ? helpers : clusters_.worker_mask(original_, owner_);
        const auto& direct = prime_pinned() || paired ? owner_ : workers;
        AndroidWorkerAffinity::publish({ workers, clusters_.little, helpers, direct });
    }

    void select_cpus(const cpu_set_t& allowed) noexcept
    {
        prime_reserved_ = false;
        exited_boot_ = false;
        clusters_ = android_cpu_clusters(allowed);
        if (!CPU_COUNT(&clusters_.fast))
            return;
        original_ = allowed;
        has_little_ = CPU_COUNT(&clusters_.little) > 0;
        background_isolated_.store(false, std::memory_order_relaxed);
        if (try_pin_prime() || (prefer_peer() && try_pin_peer()))
            publish_masks();
        else
            share_fast_cores();
    }

    static const cpu_set_t& helper_mask(RunnerPlacement placement, unsigned generation) noexcept
    {
        // A pool warmer or cold launcher can run before the first publication.
        // Derive a local fallback without migrating the spawning thread.
        struct Cache {
            unsigned generation = ~0U;
            unsigned retry {};
            AndroidWorkerMasks masks;
        };
        static thread_local Cache cache;
        if (generation != cache.generation || (cache.retry && !--cache.retry)) {
            cache.masks = AndroidWorkerAffinity::snapshot();
            cache.retry = 0;
            if (!CPU_COUNT(&cache.masks.fast)) {
                cpu_set_t allowed {};
                if (!sched_getaffinity(0, sizeof(allowed), &allowed)) {
                    const auto clusters = android_cpu_clusters(allowed);
                    cache.masks.fast = clusters.fast;
                    cache.masks.little = clusters.little;
                }
                if (!CPU_COUNT(&cache.masks.fast))
                    cache.retry = check_interval;
            }
            if (!CPU_COUNT(&cache.masks.direct))
                cache.masks.direct = cache.masks.fast;
            cache.generation = generation;
        }
        if (placement == RunnerPlacement::Direct)
            return cache.masks.direct;
        return placement == RunnerPlacement::Background ? cache.masks.little : cache.masks.fast;
    }

    static bool apply(pid_t tid, const cpu_set_t& mask, int nice, bool moving) noexcept
    {
        // A successful syscall can still leave a clamped nice or a narrower
        // cpuset. Repair the two independently and verify the effective values.
        const auto id = static_cast<id_t>(tid);
        const bool priority_ok = getpriority(PRIO_PROCESS, id) == nice ||
            (setpriority(PRIO_PROCESS, id, nice) == 0 && getpriority(PRIO_PROCESS, id) == nice);
        const auto matches = [&] {
            cpu_set_t actual {};
            return !sched_getaffinity(tid, sizeof(actual), &actual) && CPU_EQUAL(&actual, &mask);
        };
        if (!CPU_COUNT(&mask))
            return false;
        // A move from a recently verified mask needs only the post-set read.
        if (!moving && matches())
            return priority_ok;
        // On a move the kernel may already have put us on the target.
        // Without a pre-check, verify even when the set was denied.
        if (sched_setaffinity(tid, sizeof(mask), &mask) && !moving)
            return false;
        return matches() && priority_ok;
    }

    static int runner_nice(RunnerPlacement placement) noexcept
    {
        return placement == RunnerPlacement::Background ? 10 : android_foreground_nice;
    }

    template<class Apply>
    static void refresh(RunnerPlacement placement, RunnerAffinity& previous, Apply apply_placement) noexcept
    {
        const auto generation = AndroidWorkerAffinity::generation();
        const auto& mask = helper_mask(placement, generation);
        const int nice = runner_nice(placement);
        const bool same_generation = previous.generation == generation;
        const bool same_mask = CPU_EQUAL(&mask, &previous.mask);
        const bool same = same_generation && same_mask && (previous.target == placement ||
            (!previous.failed && runner_nice(previous.target) == nice));
        if (same && previous.remaining) {
            // Direct and Foreground can share a mask. Lease arbitration
            // still needs the logical role even when no syscall is needed.
            previous.target = placement;
            --previous.remaining;
            return;
        }
        const bool moving = same_generation && previous.remaining && !previous.failed && !same_mask;
        const bool verified = apply_placement(mask, nice, moving);
        // Retry a transient failure on the next lease. Back off only after
        // repeated denials for this same TID (or sweep) and target.
        const unsigned retry = same && previous.failed ? 15U : 0U;
        previous = { mask, placement, generation, verified ? check_interval - 1 : retry, !verified };
    }

    bool polling_ {}, interactive_mode_ {}, has_little_ {};
    bool prime_reserved_ {}, exited_boot_ {}, prime_pin_failed_ {};
    bool restore_nice_ {};
    int original_nice_ {};
    unsigned exchanges_ {};
    cpu_set_t original_ {}, owner_ {};
    AndroidCpuClusters clusters_;

    static inline thread_local ExchangeScope* active_ = nullptr;
    static inline std::atomic_bool background_isolated_ {}, background_throttled_ {};
};

} // namespace ilemu::execution::native_a32
#endif
