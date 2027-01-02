/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#if defined(__ANDROID__)
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace ilemu {

#if defined(__ANDROID__)
inline constexpr int android_control_nice = -4;
inline constexpr int android_foreground_nice = -2;

// File I/O pools, socket observers and driver threads can start lazily.
// Reset inherited negative nice at clone time, before any child work runs.
// Use only on dedicated threads: clearing the flag can require CAP_SYS_NICE.
inline void reset_android_child_nice() noexcept
{
    const int policy = sched_getscheduler(0);
    if (policy == SCHED_OTHER || policy == SCHED_BATCH) {
        const sched_param parameters {};
        sched_setscheduler(0, policy | SCHED_RESET_ON_FORK, &parameters);
    }
}

struct AndroidCpuClusters {
    cpu_set_t fast {}, prime {}, little {};
    bool prime_core_ctl_isolatable {};

    // Reserve Prime only with three fast peers. worker_mask() can honor
    // an existing Prime-only affinity with just two fast peers.
    bool can_reserve_prime() const noexcept
    {
        return CPU_COUNT(&prime) == 1 && CPU_COUNT(&fast) >= 4;
    }

    cpu_set_t prime_pair() const noexcept
    {
        auto pair = prime;
        for (int cpu = CPU_SETSIZE - 1; cpu >= 0; --cpu) {
            if (CPU_ISSET(cpu, &fast) && !CPU_ISSET(cpu, &prime)) {
                CPU_SET(cpu, &pair);
                break;
            }
        }
        return pair;
    }

    // Preparation can run on the Gold peers even when the control owner
    // needs the Prime pair. Keep it off a unique Prime whenever possible.
    cpu_set_t helper_mask() const noexcept
    {
        auto mask = fast;
        if (CPU_COUNT(&prime) == 1 && CPU_COUNT(&fast) > 1)
            CPU_XOR(&mask, &fast, &prime);
        return mask;
    }

    // Keep known efficiency cores out even on a restricted cpuset with one fast CPU.
    cpu_set_t worker_mask(const cpu_set_t& allowed, const cpu_set_t& owner) const noexcept
    {
        const auto count = CPU_COUNT(&fast);
        if (count)
            return count >= 3 && CPU_EQUAL(&owner, &prime) ? helper_mask() : fast;
        // Unknown topologies use every permitted peer.
        // Exclude only an actually pinned owner, never a guessed Prime.
        auto workers = allowed;
        if (CPU_COUNT(&allowed) > 1 && CPU_COUNT(&owner) == 1) {
            cpu_set_t common {};
            CPU_AND(&common, &allowed, &owner);
            CPU_XOR(&workers, &allowed, &common);
        }
        return workers;
    }
};

inline AndroidCpuClusters android_cpu_clusters(const cpu_set_t& allowed,
    const unsigned (&capacity)[CPU_SETSIZE]) noexcept
{
    unsigned peak = 0;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed))
            continue;
        if (!capacity[cpu])
            return {};
        peak = std::max(peak, capacity[cpu]);
    }
    AndroidCpuClusters clusters;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed))
            continue;
        if (capacity[cpu] == peak)
            CPU_SET(cpu, &clusters.prime);
        if (capacity[cpu] > peak / 2)
            CPU_SET(cpu, &clusters.fast);
        else
            CPU_SET(cpu, &clusters.little);
    }
    return clusters;
}

inline AndroidCpuClusters android_cpu_clusters(const cpu_set_t& allowed) noexcept
{
    unsigned capacity[CPU_SETSIZE] {};
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed))
            continue;
        char path[80];
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpu_capacity", cpu);
        auto* file = std::fopen(path, "re");
        if (!file)
            return {};
        const auto read = std::fscanf(file, "%u", &capacity[cpu]);
        std::fclose(file);
        if (read != 1)
            return {};
    }
    auto clusters = android_cpu_clusters(allowed, capacity);
    if (CPU_COUNT(&clusters.prime) != 1)
        return clusters;
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &clusters.prime))
            continue;
        const auto read_core_ctl = [cpu](const char* name, long long& value) noexcept {
            char path[80];
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/core_ctl/%s", cpu, name);
            auto* file = std::fopen(path, "re");
            if (!file)
                return false;
            // Bound the decimal conversion and reject any non-whitespace suffix.
            char extra;
            const bool valid = std::fscanf(file, "%18lld %c", &value, &extra) == 1 &&
                std::feof(file) && !std::ferror(file);
            std::fclose(file);
            return valid;
        };
        long long enable {}, min_cpus {};
        clusters.prime_core_ctl_isolatable = read_core_ctl("enable", enable) &&
            read_core_ctl("min_cpus", min_cpus) && enable != 0 && min_cpus == 0;
        break;
    }
    return clusters;
}

struct AndroidWorkerMasks {
    cpu_set_t fast {}, little {}, helpers {}, direct {};

    std::size_t fast_count() const noexcept
    {
        return CPU_COUNT(&little) ? static_cast<std::size_t>(CPU_COUNT(&fast)) : SIZE_MAX;
    }

    const cpu_set_t& lane(std::size_t index) const noexcept
    {
        return index < fast_count() ? fast : little;
    }
};

// Lanes, GLES and presentation can all start before the control thread.
// Register for the lifetime of the thread so a successful Prime reservation
// can update those threads too. The lock serializes publication with TID exit.
class AndroidWorkerAffinity {
public:
    enum class Kind { Lane, Graphics, Helper };

    AndroidWorkerAffinity(const AndroidWorkerMasks& initial, std::size_t index, Kind kind) noexcept
        : initial_(initial), index_(index), kind_(kind), tid_(gettid())
    {
        std::lock_guard lock(mutex_);
        next_ = head_;
        head_ = this;
        apply(0);
    }

    AndroidWorkerAffinity(const AndroidWorkerAffinity&) = delete;
    AndroidWorkerAffinity& operator=(const AndroidWorkerAffinity&) = delete;

    ~AndroidWorkerAffinity()
    {
        std::lock_guard lock(mutex_);
        auto** link = &head_;
        while (*link != this)
            link = &(*link)->next_;
        *link = next_;
    }

    static void publish(AndroidWorkerMasks masks) noexcept
    {
        std::lock_guard lock(mutex_);
        if (CPU_EQUAL(&masks.fast, &masks_.fast) && CPU_EQUAL(&masks.little, &masks_.little) &&
            CPU_EQUAL(&masks.helpers, &masks_.helpers) && CPU_EQUAL(&masks.direct, &masks_.direct))
            return;
        masks_ = masks;
        for (auto* worker = head_; worker; worker = worker->next_)
            worker->apply(worker->tid_);
        fast_count_.store(CPU_COUNT(&masks.fast) ? masks.fast_count() : 0, std::memory_order_release);
        generation_.fetch_add(1, std::memory_order_release);
    }

    static std::size_t fast_count() noexcept { return fast_count_.load(std::memory_order_acquire); }
    static unsigned generation() noexcept { return generation_.load(std::memory_order_acquire); }

    static bool try_enter_control() noexcept
    {
        // Finish any publication to a previously registered thread before
        // sampling its policy. The published worker split has one owner.
        std::lock_guard lock(mutex_);
        pid_t idle = 0;
        return control_tid_.compare_exchange_strong(idle, gettid(), std::memory_order_acq_rel);
    }

    static void leave_control() noexcept
    {
        auto tid = gettid();
        control_tid_.compare_exchange_strong(tid, 0, std::memory_order_release);
    }

    static bool is_control(pid_t tid) noexcept
    {
        return tid == control_tid_.load(std::memory_order_acquire);
    }

    static AndroidWorkerMasks snapshot() noexcept
    {
        std::lock_guard lock(mutex_);
        return masks_;
    }

    // Android can reset an individual thread's affinity independently of
    // publication. Check on the lane itself, amortized over many submissions.
    void check_lane() const noexcept
    {
        std::lock_guard lock(mutex_);
        const auto& expected = worker_mask(effective());
        cpu_set_t actual {};
        if (CPU_COUNT(&expected) && (sched_getaffinity(0, sizeof(actual), &actual) ||
                !CPU_EQUAL(&actual, &expected)))
            apply(0);
    }

private:
    const AndroidWorkerMasks& effective() const noexcept
    {
        return CPU_COUNT(&masks_.fast) ? masks_ : initial_;
    }

    const cpu_set_t& worker_mask(const AndroidWorkerMasks& masks) const noexcept
    {
        return kind_ == Kind::Helper ? masks.helpers :
            kind_ == Kind::Graphics ? masks.fast : masks.lane(index_);
    }

    void apply(pid_t target) const noexcept
    {
        if (is_control(tid_))
            return;
        const auto& masks = effective();
        const auto& mask = worker_mask(masks);
        if (CPU_COUNT(&mask))
            sched_setaffinity(target, sizeof(mask), &mask);
        if (kind_ == Kind::Lane)
            setpriority(PRIO_PROCESS, static_cast<id_t>(target),
                index_ < masks.fast_count() ? android_foreground_nice : 8);
    }

    const AndroidWorkerMasks initial_;
    const std::size_t index_;
    const Kind kind_;
    const pid_t tid_;
    AndroidWorkerAffinity* next_ {};
    static inline std::mutex mutex_;
    static inline AndroidWorkerAffinity* head_ {};
    static inline AndroidWorkerMasks masks_ {};
    static inline std::atomic<pid_t> control_tid_ {};
    static inline std::atomic_size_t fast_count_ {};
    static inline std::atomic_uint generation_ {};
};

// Set the inherited mask and normal nice only across helper construction.
class AndroidHelperThreadStart {
public:
    explicit AndroidHelperThreadStart(bool enabled) noexcept
    {
        if (!enabled || AndroidWorkerAffinity::is_control(gettid()))
            return;
        errno = 0; // -1 is a valid nice value.
        original_nice_ = getpriority(PRIO_PROCESS, 0);
        restore_nice_ = !errno && original_nice_ != 0 && setpriority(PRIO_PROCESS, 0, 0) == 0;
        if (sched_getaffinity(0, sizeof(original_), &original_))
            return;
        auto helpers = AndroidWorkerAffinity::snapshot().helpers;
        if (!CPU_COUNT(&helpers))
            helpers = android_cpu_clusters(original_).helper_mask();
        changed_ = CPU_COUNT(&helpers) && !CPU_EQUAL(&helpers, &original_) &&
            sched_setaffinity(0, sizeof(helpers), &helpers) == 0;
    }
    ~AndroidHelperThreadStart()
    {
        if (changed_)
            sched_setaffinity(0, sizeof(original_), &original_);
        if (restore_nice_)
            setpriority(PRIO_PROCESS, 0, original_nice_);
    }
    AndroidHelperThreadStart(const AndroidHelperThreadStart&) = delete;
    AndroidHelperThreadStart& operator=(const AndroidHelperThreadStart&) = delete;

private:
    cpu_set_t original_ {};
    int original_nice_ {};
    bool changed_ {}, restore_nice_ {};
};

inline void prefer_android_helper_cores() noexcept
{
    if (AndroidWorkerAffinity::is_control(gettid()))
        return;
    // Pool threads can predate publication, or inherit the control owner's
    // narrow mask and priority. Never derive their final mask from that pin.
    static thread_local AndroidWorkerAffinity placement { [] {
        setpriority(PRIO_PROCESS, 0, 0);
        cpu_set_t allowed {};
        if (!AndroidWorkerAffinity::fast_count() && !sched_getaffinity(0, sizeof(allowed), &allowed))
            return AndroidWorkerMasks { .helpers = android_cpu_clusters(allowed).helper_mask() };
        return AndroidWorkerMasks {};
    }(), 0, AndroidWorkerAffinity::Kind::Helper };
}
#endif

inline void prefer_android_fast_cores() noexcept
{
#if defined(__ANDROID__)
    reset_android_child_nice();
    setpriority(PRIO_PROCESS, 0, android_control_nice);
    cpu_set_t allowed {};
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0)
        return;
    const auto clusters = android_cpu_clusters(allowed);
    static thread_local AndroidWorkerAffinity placement {
        { clusters.worker_mask(allowed, allowed) }, 0, AndroidWorkerAffinity::Kind::Graphics };
#endif
}

} // namespace ilemu
