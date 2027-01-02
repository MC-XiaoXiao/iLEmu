// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "foundation/deadline_queue.hpp"
#include "kernel/arm64_wait_sources.hpp"

#include <bit>
#include <cstdint>
#include <optional>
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
        std::size_t wake_index {}, port_position {};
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
    // PID allocation starts at one. The common case needs no hash lookup
    // while merging queue, deadline, registration and direct wake reasons.
    std::array<std::size_t, 256> small_wake_indices_ {};
    // A source installed after a snapshot cannot use that snapshot as
    // evidence of emptiness. Check it once even if generations stay still.
    std::vector<std::uint32_t> registered;
    struct Snapshot {
        std::uint64_t io {}, mach {}, notes {}, files {};
        bool operator==(const Snapshot&) const = default;
    };
    Snapshot observed {};

    // The Mach journal is atomic and detects racing overwrites. Only
    // notification stamps and the targeted wake list require mach_mutex.
    template<class Shared>
    bool changed(const Shared& shared, bool broad = true) const
    {
        return ((!mach_send_pids_.empty() || !mach_port_pids_.empty()) &&
                   shared.mach_queue_generation_snapshot() != observed.mach) ||
            (broad && !io_pids_.empty() && shared.guest_io_event_generation_snapshot() != observed.io) ||
            (broad && !vnode_pids_.empty() &&
                shared.guest_file_generation_registry->mutation_generation() != observed.files);
    }

    void add(std::vector<Wake>& tasks, std::uint32_t pid, Arm64WakeMask mask)
    {
        // A saved index is only valid if this PID occupies it in this batch.
        // Direct and deadline-only targets need not have a subscription.
        std::size_t* index = nullptr;
        if (pid < small_wake_indices_.size())
            index = &small_wake_indices_[pid];
        else if (const auto it = sources.find(pid); it != sources.end())
            index = &it->second.wake_index;
        if (index) {
            if (*index < tasks.size() && tasks[*index].pid == pid) {
                tasks[*index].mask = tasks[*index].mask | mask;
                return;
            }
            *index = tasks.size();
        }
        tasks.push_back({ pid, mask });
    }

    void collect_registered(std::vector<Wake>& tasks)
    {
        // update() removes retired subscriptions from registered.
        for (const auto pid : registered)
            add(tasks, pid, Arm64WakeMask::All);
        registered.clear();
    }

    // Build the batch before servicing any of its entries. A callback can
    // remove or replace any source, or publish new work for an earlier task.
    void collect(Snapshot now, const Arm64WaitSources::Generation& queues,
        bool probe_host, std::vector<Wake>& tasks)
    {
        if (!registered.empty())
            collect_registered(tasks);
        if (observed == now && !(probe_host && host_count))
            return;
        auto add_all = [&](const auto& pids, Arm64WakeMask mask) {
            for (const auto pid : pids)
                add(tasks, pid, mask);
        };
        if (probe_host) add_all(host_pids_, Arm64WakeMask::Host);
        if (observed.io != now.io) add_all(io_pids_, Arm64WakeMask::Io);
        if (observed.notes != now.notes) add_all(notes_pids_, Arm64WakeMask::Notes);
        if (observed.files != now.files) add_all(vnode_pids_, Arm64WakeMask::Files);
        if (observed.mach != now.mach && !mach_send_pids_.empty())
            add_all(mach_send_pids_, Arm64WakeMask::Mach);
        if (observed.mach != now.mach && !mach_port_pids_.empty()) {
            std::array<std::uint16_t, 256> buckets;
            std::size_t count = 0;
            if (queues.collect_changed_buckets_since(observed.mach, buckets, count)) {
                for (std::size_t i = 0; i < count; ++i)
                    add_all(mach_bucket_pids_[buckets[i]], Arm64WakeMask::Mach);
            } else if (now.mach > observed.mach && now.mach - observed.mach > buckets.size() &&
                queues.snapshot() == now.mach && !queues.topology_changed_since(observed.mach)) {
                // Even after wrap, each bucket retains its latest stamp.
                // Racing publications can only add work to this snapshot.
                for (const auto pid : mach_port_pids_)
                    if (queues.latest(sources.at(pid).interests.ports) > observed.mach)
                        add(tasks, pid, Arm64WakeMask::Mach);
            } else {
                add_all(mach_port_pids_, Arm64WakeMask::Mach);
            }
        }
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
            auto position = found == sources.end() ? 0U : found->second.port_position;
            if (old.ports.none() != current.ports.none()) {
                if (current.ports.none()) {
                    if (position + 1 != mach_port_pids_.size()) {
                        mach_port_pids_[position] = mach_port_pids_.back();
                        sources.at(mach_port_pids_[position]).port_position = position;
                    }
                    mach_port_pids_.pop_back();
                } else {
                    position = mach_port_pids_.size();
                    mach_port_pids_.push_back(pid);
                }
            }
            if (current) {
                if ((origin == Update::Guest || !current.is_subset_of(old)) &&
                    std::find(registered.begin(), registered.end(), pid) == registered.end())
                    registered.push_back(pid);
                if (found == sources.end())
                    sources.emplace(pid, Subscription { current, 0, position });
                else {
                    found->second.interests = current;
                    found->second.port_position = position;
                }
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
