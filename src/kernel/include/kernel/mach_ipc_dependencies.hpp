// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "mach/task_importance.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ilemu {

struct KernelSharedState;

// Observe queued calls without retaining a message, right or importance
// assertion. The existing assertion is disconnected on receive/cancellation.
// Native importance applies to async messages too; a header reply port is
// optional. When one exists, preserve its identity and ownership checks.
template<class SendWaiters>
class QueuedMachDependencies {
public:
    // These identities are always the original non-aliasing shared owners.
    // Compare control blocks without promoting the observation to an owner.
    template<class T>
    [[nodiscard]] static bool same_owner(const std::weak_ptr<T>& observed,
        const std::shared_ptr<T>& live) noexcept
    {
        return !observed.owner_before(live) && !live.owner_before(observed);
    }

    struct Entry {
        std::uint32_t destination;
        std::uint32_t reply;
        std::weak_ptr<xnu::ipc::TaskImportance> sender_task;
        std::weak_ptr<xnu::ipc::ImportancePort> reply_port;
        std::weak_ptr<xnu::ipc::ImportanceAssertion> importance;
    };

    // Optional UI recipients also cover a reply deep in a large port set.
    // A hint never retains a right or extends a queued importance grant.
    struct ReplyRecipients {
        struct Entry {
            std::uint32_t client {}, server {}, object {};
            std::weak_ptr<xnu::ipc::ImportancePort> identity;
        };
        std::array<Entry, 64> entries {};
        std::size_t next {};
        std::atomic<std::uint64_t> occupied {};
    } reply_recipients;

    [[nodiscard]] bool has_sender(std::uint32_t sender) const noexcept
    {
        return senders_.contains(sender);
    }

    [[nodiscard]] bool has_messages(std::uint32_t sender) const noexcept
    {
        const auto found = senders_.find(sender);
        return found != senders_.end() && !found->second.messages.empty();
    }

    // Only sequence numbers cross the task/IPC lock boundary. The live
    // receive ticket owns its object, deadline and completion state. A
    // cancelled ticket can safely be pruned on the next probe or insertion.
    template<class Live>
    void track_wait(std::uint32_t sender, std::uint64_t sequence,
        std::size_t prune_threshold, Live&& live)
    {
        try {
            auto& waits = senders_[sender].waits;
            if (waits.size() >= prune_threshold)
                std::erase_if(waits, [&](auto id) { return !live(id); });
            // The dense slot cache also supports overflow processors.
            // Never discard a live FIFO ticket just because all slots are busy.
            waits.push_back(sequence);
        } catch (const std::bad_alloc&) {
            // Optional scheduling metadata must never fail a registered wait.
        }
    }

    template<class Visitor>
    void visit_waits(std::uint32_t sender, Visitor&& visit)
    {
        const auto found = senders_.find(sender);
        if (found == senders_.end())
            return;
        std::erase_if(found->second.waits, [&](auto id) { return !visit(id); });
        if (found->second.empty())
            erase_sender(sender);
    }

    // A full queue blocks before enqueue, even on a non-donating port.
    // Observe the FIFO ticket without retaining its message or rights.
    void track_send_wait(const typename SendWaiters::Handle& ticket, const auto& clock)
    {
        const auto sender = ticket->task;
        try {
            auto& waits = senders_[sender].send_waits;
            // Reclaim stale observations before growing the vector. Keep a
            // hard bound even for tasks that the scheduler never probes.
            constexpr std::size_t limit = 1024;
            if (waits.size() == limit || (!waits.empty() && waits.size() == waits.capacity()))
                visit_live_sends(waits, clock, [](std::uint32_t) {});
            if (waits.size() < limit)
                waits.emplace_back(ticket);
        } catch (const std::bad_alloc&) {
            // The FIFO wait is already committed. Drop only an empty new entry.
            const auto found = senders_.find(sender);
            if (found != senders_.end() && found->second.empty())
                senders_.erase(found);
        }
    }

    void visit_send_waits(std::uint32_t sender, const auto& clock, auto&& visit)
    {
        const auto found = senders_.find(sender);
        if (found == senders_.end())
            return;
        visit_live_sends(found->second.send_waits, clock, visit);
        if (found->second.empty())
            erase_sender(sender);
    }

    void track(std::uint32_t sender, std::uint32_t destination,
        std::uint32_t reply,
        const std::shared_ptr<xnu::ipc::TaskImportance>& sender_task,
        const std::shared_ptr<xnu::ipc::ImportancePort>& reply_port,
        const std::shared_ptr<xnu::ipc::ImportanceAssertion>& importance)
    {
        if (!importance || !sender_task || (reply != 0U && !reply_port))
            return;
        try {
            auto& entries = senders_[sender].messages;
            bool duplicate = false;
            std::erase_if(entries, [&](const auto& entry) {
                const auto assertion = entry.importance.lock();
                if (!assertion || !assertion->has_source())
                    return true;
                duplicate |= assertion == importance;
                return false;
            });
            if (duplicate)
                return;
            // This bounds optional dispatch metadata, never the IPC queue itself.
            if (entries.size() == 256U)
                return;
            entries.push_back(
                { destination, reply, sender_task, reply_port, importance });
        } catch (const std::bad_alloc&) {
            // Optional host scheduling metadata must never reject a send.
        }
    }

    template<typename Visitor>
    void visit(std::uint32_t sender, Visitor&& visitor)
    {
        const auto found = senders_.find(sender);
        if (found == senders_.end())
            return;
        std::erase_if(found->second.messages, [&](const auto& entry) {
            const auto assertion = entry.importance.lock();
            return !assertion || !assertion->has_source() ||
                   !visitor(entry, *assertion);
        });
        if (found->second.empty())
            erase_sender(sender);
    }

    void erase_sender(std::uint32_t sender)
    {
        senders_.erase(sender);
    }

private:
    using SendWaits = std::vector<std::weak_ptr<typename SendWaiters::Ticket>>;

    static void visit_live_sends(SendWaits& waits, const auto& clock, auto&& visit)
    {
        std::optional<std::uint64_t> now;
        std::erase_if(waits, [&](const auto& weak) {
            const auto ticket = weak.lock();
            if (!ticket || ticket->state.load(std::memory_order_relaxed) != SendWaiters::State::Waiting)
                return true;
            if (ticket->deadline) {
                if (!now)
                    now = clock.now();
                if (*now >= *ticket->deadline)
                    return true;
            }
            visit(ticket->destination);
            return false;
        });
    }

    struct Sender {
        std::vector<Entry> messages;
        std::vector<std::uint64_t> waits;
        SendWaits send_waits;
        bool empty() const noexcept { return messages.empty() && waits.empty() && send_waits.empty(); }
    };

    // All table access holds mach_mutex, including pruning on a probe.
    std::unordered_map<std::uint32_t, Sender> senders_;
};

// Call under mach_mutex. Queued donations and live send/receive dependencies
// are independent. A worker may be waiting for a different thread's RPC.
std::vector<std::uint32_t> mach_ipc_dependency_providers_locked(
    KernelSharedState& state, std::uint32_t sender);
void mach_ipc_dependency_providers_locked(KernelSharedState& state,
    std::uint32_t sender, std::vector<std::uint32_t>& dependencies);

} // namespace ilemu
