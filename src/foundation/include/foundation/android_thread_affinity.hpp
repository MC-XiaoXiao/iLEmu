/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#if defined(__ANDROID__)
#include <algorithm>
#include <cstdio>
#include <sched.h>
#endif

namespace ilemu {

#if defined(__ANDROID__)
struct AndroidCpuClusters {
    cpu_set_t fast {}, prime {}, little {};

    // Reserve Prime only with three fast peers. worker_mask() can honor
    // an existing Prime-only affinity with just two fast peers.
    bool can_reserve_prime() const noexcept
    {
        return CPU_COUNT(&prime) == 1 && CPU_COUNT(&fast) >= 4;
    }

    // Use the owner's actual affinity. A requested Prime reservation can fail.
    cpu_set_t worker_mask(const cpu_set_t& allowed, const cpu_set_t& owner) const noexcept
    {
        if (CPU_COUNT(&fast) >= 2) {
            auto workers = fast;
            if (CPU_COUNT(&fast) >= 3 && CPU_COUNT(&prime) == 1 && CPU_EQUAL(&owner, &prime))
                CPU_XOR(&workers, &fast, &prime);
            return workers;
        }
        // Unknown capacities or too few fast CPUs. Preserve the old peer
        // fallback without ever adding an owner outside the session mask.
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
    return android_cpu_clusters(allowed, capacity);
}
#endif

inline void prefer_android_fast_cores() noexcept
{
#if defined(__ANDROID__)
    cpu_set_t allowed {};
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0)
        return;
    const auto clusters = android_cpu_clusters(allowed);
    const auto preferred = clusters.worker_mask(allowed,
        clusters.can_reserve_prime() ? clusters.prime : allowed);
    if (!CPU_EQUAL(&preferred, &allowed))
        sched_setaffinity(0, sizeof(preferred), &preferred);
#endif
}

} // namespace ilemu
