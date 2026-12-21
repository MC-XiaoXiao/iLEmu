// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "foundation/deadline_queue.hpp"
#include "kernel/arm64_wait_sources.hpp"

#include <cstdint>
#include <map>
#include <vector>

namespace ilemu::runtime_detail {

// Guest deadlines are counter ticks. The session independently paces probes
// for sources without a completion callback using host monotonic time.
struct Arm64WaitIndex {
    DeadlineQueue<std::uint32_t, std::uint64_t> deadlines;
    std::map<std::uint32_t, Arm64WaitSources> sources;
    std::size_t host_count {};
    // A source installed after a snapshot cannot use that snapshot as
    // evidence of emptiness. Check it once even if generations stay still.
    std::vector<std::uint32_t> registered;
    struct Snapshot {
        std::uint64_t io {}, mach {}, notes {}, files {};
        bool operator==(const Snapshot&) const = default;
    };
    Snapshot observed {};

    void collect_registered(std::vector<std::uint32_t>& tasks)
    {
        for (const auto task : registered)
            if (sources.contains(task))
                tasks.push_back(task);
        registered.clear();
    }

    // Build the batch before servicing any of its entries. A callback can
    // remove or replace any source, or publish new work for an earlier task.
    void collect(Snapshot now, const Arm64WaitSources::Generation& queues,
        bool probe_host, std::vector<std::uint32_t>& tasks)
    {
        collect_registered(tasks);
        if (observed == now && !(probe_host && host_count))
            return;
        for (const auto& [task, source] : sources) {
            if (source.changed(probe_host, observed.io != now.io,
                    observed.notes != now.notes, queues, observed.mach,
                    observed.files != now.files))
                tasks.push_back(task);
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
        if (deadline)
            deadlines.upsert(pid, *deadline);
        else
            deadlines.erase(pid);
    }
};

} // namespace ilemu::runtime_detail
