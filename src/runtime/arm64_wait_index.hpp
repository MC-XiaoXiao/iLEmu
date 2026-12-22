// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "foundation/deadline_queue.hpp"
#include "kernel/arm64_wait_sources.hpp"

#include <cstdint>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace ilemu::runtime_detail {

// Guest deadlines are counter ticks. The session independently paces probes
// for sources without a completion callback using host monotonic time.
struct Arm64WaitIndex {
    DeadlineQueue<std::uint32_t, std::uint64_t> deadlines;
    std::unordered_map<std::uint32_t, Arm64WaitSources> sources;
    std::unordered_map<std::uint32_t, std::uint64_t> last_deadline;
    struct Wake {
        std::uint32_t pid;
        Arm64WakeMask mask;
    };
    std::size_t host_count {};
    // A source installed after a snapshot cannot use that snapshot as
    // evidence of emptiness. Check it once even if generations stay still.
    std::vector<std::uint32_t> registered;
    struct Snapshot {
        std::uint64_t io {}, mach {}, notes {}, files {};
        bool operator==(const Snapshot&) const = default;
    };
    Snapshot observed {};

    template<class Task>
    static void append(std::vector<Task>& tasks, std::uint32_t pid, Arm64WakeMask mask)
    {
        if constexpr (std::is_same_v<Task, Wake>)
            tasks.push_back({ pid, mask });
        else
            tasks.push_back(pid);
    }

    template<class Task>
    void collect_registered(std::vector<Task>& tasks)
    {
        for (const auto task : registered)
            if (sources.contains(task))
                append(tasks, task, Arm64WakeMask::All);
        registered.clear();
    }

    // Build the batch before servicing any of its entries. A callback can
    // remove or replace any source, or publish new work for an earlier task.
    template<class Task>
    void collect(Snapshot now, const Arm64WaitSources::Generation& queues,
        bool probe_host, std::vector<Task>& tasks)
    {
        collect_registered(tasks);
        if (observed == now && !(probe_host && host_count))
            return;
        for (const auto& [task, source] : sources) {
            const auto mask = source.changes(probe_host, observed.io != now.io,
                    observed.notes != now.notes, queues, observed.mach,
                    observed.files != now.files);
            if (mask != Arm64WakeMask::None)
                append(tasks, task, mask);
        }
        observed = now;
    }

    enum class Update { Guest, AfterProbe };

    void update(std::uint32_t pid, const Arm64WaitSources& current,
        std::optional<std::uint64_t> deadline, Update origin = Update::Guest)
    {
        if (const auto it = sources.find(pid); it != sources.end()) {
            host_count -= it->second.host;
            if (!current) {
                sources.erase(it);
            } else if (it->second != current) {
                // The probe covered surviving sources. Publications during
                // the probe are newer than observed and survive for collect().
                if (origin == Update::Guest || !current.is_subset_of(it->second))
                    registered.push_back(pid);
                it->second = current;
            }
        } else if (current) {
            sources.emplace(pid, current);
            registered.push_back(pid);
        }
        host_count += current.host;
        if (deadline) {
            auto [it, added] = last_deadline.try_emplace(pid, *deadline);
            if (added || it->second != *deadline) {
                deadlines.upsert(pid, *deadline);
                it->second = *deadline;
            }
        } else if (!last_deadline.empty() && last_deadline.erase(pid)) {
            deadlines.erase(pid);
        }
    }
};

} // namespace ilemu::runtime_detail
