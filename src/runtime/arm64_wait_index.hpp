// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "foundation/deadline_queue.hpp"
#include "kernel/arm64_wait_sources.hpp"

#include <bit>
#include <cstdint>
#include <type_traits>
#include <unordered_map>
#include <array>
#include <algorithm>
#include <vector>

namespace ilemu::runtime_detail {

// Guest deadlines are counter ticks. The session independently paces probes
// for sources without a completion callback using host monotonic time.
struct Arm64WaitIndex {
    DeadlineQueue<std::uint32_t, std::uint64_t> deadlines;
    struct Subscription {
        Arm64WaitSources interests;
        std::size_t wake_index {};
    };
    std::unordered_map<std::uint32_t, Subscription> sources;
    std::unordered_map<std::uint32_t, std::uint64_t> last_deadline;
    struct Wake {
        std::uint32_t pid;
        Arm64WakeMask mask;
    };
    std::size_t host_count {};
    std::vector<std::uint32_t> host_pids_, io_pids_, notes_pids_, vnode_pids_, mach_send_pids_, mach_port_pids_;
    std::array<std::vector<std::uint32_t>,
        Arm64WaitSources::Generation::bucket_count> mach_bucket_pids_;
    std::vector<Wake> wake_scratch_;
    std::unordered_map<std::uint32_t, std::size_t> port_positions_;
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
        if (registered.empty() && observed == now && !(probe_host && host_count))
            return;
        wake_scratch_.clear();
        auto add = [&](std::uint32_t pid, Arm64WakeMask mask) {
            // An index from a previous batch is valid only if the same PID
            // already occupies that slot in this batch.
            auto& index = sources.at(pid).wake_index;
            if (index < wake_scratch_.size() && wake_scratch_[index].pid == pid) {
                auto& wake = wake_scratch_[index];
                wake.mask = wake.mask | mask;
                return;
            }
            index = wake_scratch_.size();
            wake_scratch_.push_back({ pid, mask });
        };
        for (const auto pid : registered)
            if (sources.contains(pid))
                add(pid, Arm64WakeMask::All);
        registered.clear();
        auto add_all = [&](const auto& pids, Arm64WakeMask mask) {
            for (const auto pid : pids)
                add(pid, mask);
        };
        if (probe_host) add_all(host_pids_, Arm64WakeMask::Host);
        if (observed.io != now.io) add_all(io_pids_, Arm64WakeMask::Io);
        if (observed.notes != now.notes) add_all(notes_pids_, Arm64WakeMask::Notes);
        if (observed.files != now.files) add_all(vnode_pids_, Arm64WakeMask::Files);
        if (observed.mach != now.mach) {
            add_all(mach_send_pids_, Arm64WakeMask::Mach);
            std::array<std::uint16_t, 256> buckets;
            std::size_t count = 0;
            if (queues.collect_changed_buckets_since(observed.mach, buckets, count)) {
                for (std::size_t i = 0; i < count; ++i)
                    add_all(mach_bucket_pids_[buckets[i]], Arm64WakeMask::Mach);
            } else if (now.mach > observed.mach && now.mach - observed.mach > buckets.size() &&
                queues.snapshot() == now.mach && !queues.topology_changed_since(observed.mach)) {
                // The short journal wrapped, but the IPC lock still pins the
                // latest stamp of every bucket, including overwritten events.
                for (const auto pid : mach_port_pids_)
                    if (queues.latest(sources.at(pid).interests.ports) > observed.mach)
                        add(pid, Arm64WakeMask::Mach);
            } else {
                add_all(mach_port_pids_, Arm64WakeMask::Mach);
            }
        }
        for (const auto& wake : wake_scratch_) append(tasks, wake.pid, wake.mask);
        observed = now;
    }

    enum class Update { Guest, AfterProbe };

    void update(std::uint32_t pid, const Arm64WaitSources& current,
        std::optional<std::uint64_t> deadline, Update origin = Update::Guest)
    {
        const auto found = sources.find(pid);
        static const Arm64WaitSources empty {};
        const auto& old = found == sources.end() ? empty : found->second.interests;
        if (old != current) {
            const auto change = [pid](auto& list, bool before, bool after) {
                if (before == after)
                    return;
                if (after)
                    list.push_back(pid);
                else
                    std::erase(list, pid);
            };
            change(host_pids_, old.host, current.host);
            change(io_pids_, old.guest_io, current.guest_io);
            change(notes_pids_, old.notifications, current.notifications);
            change(vnode_pids_, old.vnode, current.vnode);
            change(mach_send_pids_, old.mach_send, current.mach_send);
            host_count = host_pids_.size();
            for (auto active = old.ports.summary | current.ports.summary; active; active &= active - 1) {
                const auto w = static_cast<std::size_t>(std::countr_zero(active));
                auto delta = old.ports.word(w) ^ current.ports.word(w);
                for (; delta; delta &= delta - 1) {
                    const auto bucket = w * 64 + static_cast<std::size_t>(std::countr_zero(delta));
                    change(mach_bucket_pids_[bucket], old.ports.test(bucket), current.ports.test(bucket));
                }
            }
            if (old.ports.none() != current.ports.none()) {
                if (current.ports.none()) {
                    const auto pos = port_positions_.at(pid);
                    mach_port_pids_[pos] = mach_port_pids_.back();
                    port_positions_.at(mach_port_pids_[pos]) = pos;
                    mach_port_pids_.pop_back();
                    port_positions_.erase(pid);
                } else {
                    port_positions_.emplace(pid, mach_port_pids_.size());
                    mach_port_pids_.push_back(pid);
                }
            }
            if (current) {
                if ((origin == Update::Guest || !current.is_subset_of(old)) &&
                    std::find(registered.begin(), registered.end(), pid) == registered.end())
                    registered.push_back(pid);
                sources.insert_or_assign(pid, Subscription { current });
                if (wake_scratch_.capacity() < sources.size())
                    wake_scratch_.reserve(2 * sources.size());
            } else {
                sources.erase(found);
                std::erase(registered, pid);
            }
        }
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
