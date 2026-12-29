/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#if defined(__ANDROID__)
#include <algorithm>
#include <cstdio>
#include <mutex>
#include <sched.h>
#endif

namespace ilemu {

inline void prefer_android_fast_cores() noexcept
{
#if defined(__ANDROID__)
    static std::once_flag once;
    static cpu_set_t preferred {};
    std::call_once(once, [] {
        cpu_set_t allowed {};
        if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0)
            return;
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
        // Reserve a unique Prime core for the ExchangeScope control owner.
        if (CPU_COUNT(&fast) >= 4 && CPU_COUNT(&prime) == 1)
            CPU_XOR(&preferred, &fast, &prime);
        else if (CPU_COUNT(&fast) >= 2 && !CPU_EQUAL(&fast, &allowed))
            preferred = fast;
    });
    if (CPU_COUNT(&preferred))
        sched_setaffinity(0, sizeof(preferred), &preferred);
#endif
}

} // namespace ilemu
