// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
#include "kernel/wait_queue.hpp"
#include <algorithm>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace ilemu {

// ipc_mqueue gives an awakened sender a slot before it runs. Keep that
// reservation separate from posted messages so a new sender cannot steal it.
// All mutation requires mach_mutex.
template <class Message> class MachSendWaitQueue {
public:
    enum class State { Waiting, Granted, TimedOut, Interrupted, Destroyed, Cancelled };
    struct Ticket {
        Message message;
        std::uint32_t task, processor, destination;
        WaitNode& node;
        WaitQueue& waitq;
        std::uint64_t generation;
        State state { State::Waiting };
        Ticket(Message&& value, std::uint32_t pid, std::uint32_t cpu,
            std::uint32_t object, WaitNode& wait, WaitQueue& queue)
            : message(std::move(value))
            , task(pid)
            , processor(cpu)
            , destination(object)
            , node(wait)
            , waitq(queue)
            , generation(wait.generation)
        {
        }
    };
    using Handle = std::shared_ptr<Ticket>;
    Handle wait(Message&& message, std::uint32_t task, std::uint32_t processor,
        std::uint32_t destination, WaitNode& node, WaitQueue& waitq)
    {
        auto ticket = std::make_shared<Ticket>(
            std::move(message), task, processor, destination, node, waitq);
        queues_[destination].tickets.push_back(ticket);
        return ticket;
    }
    std::size_t reserved(std::uint32_t object) const
    {
        if (queues_.empty())
            return 0;
        const auto found = queues_.find(object);
        return found == queues_.end() ? 0 : found->second.reserved;
    }
    bool empty() const { return queues_.empty(); }
    bool grant(std::uint32_t object, std::size_t count, std::uint64_t now)
    {
        const auto found = queues_.find(object);
        if (found == queues_.end())
            return false;
        bool changed = false;
        for (const auto& ticket : found->second.tickets) {
            if (ticket->state != State::Waiting)
                continue;
            if (ticket->node.deadline && now >= *ticket->node.deadline) {
                complete(*ticket, State::TimedOut, WaitResult::TimedOut);
                changed = true;
            } else if (count != 0) {
                --count;
                ++found->second.reserved;
                complete(*ticket, State::Granted, WaitResult::Awakened);
                changed = true;
            } else
                break;
        }
        return changed;
    }
    void interrupt(const Handle& ticket, State state)
    {
        assert(ticket->state == State::Waiting);
        assert(state == State::TimedOut || state == State::Interrupted);
        complete(*ticket, state, state == State::TimedOut
                ? WaitResult::TimedOut : WaitResult::Interrupted);
    }
    void retire(const Handle& ticket)
    {
        const auto found = queues_.find(ticket->destination);
        if (found == queues_.end())
            return;
        if (ticket->state == State::Granted)
            --found->second.reserved;
        found->second.tickets.remove(ticket);
        if (found->second.tickets.empty())
            queues_.erase(found);
    }
    void destroy(std::uint32_t object, std::uint64_t now)
    {
        const auto found = queues_.find(object);
        if (found == queues_.end())
            return;
        for (const auto& ticket : found->second.tickets) {
            const auto state = ticket->state;
            if (state == State::Waiting || state == State::Granted) {
                const auto expired = state == State::Waiting &&
                    ticket->node.deadline && now >= *ticket->node.deadline;
                complete(*ticket, expired ? State::TimedOut : State::Destroyed,
                    expired ? WaitResult::TimedOut : WaitResult::Awakened);
            }
        }
        // Keep ownership until the sender copies out or discards its message.
        found->second.reserved = 0;
    }
    template <class Discard>
    void cancel(std::uint32_t task, std::optional<std::uint32_t> processor,
        Discard discard)
    {
        std::vector<Handle> cancelled;
        for (auto queue = queues_.begin(); queue != queues_.end();) {
            for (auto it = queue->second.tickets.begin();
                it != queue->second.tickets.end();) {
                const auto& ticket = *it;
                if (ticket->task != task ||
                    (processor && ticket->processor != *processor)) {
                    ++it;
                    continue;
                }
                if (ticket->state == State::Granted)
                    --queue->second.reserved;
                complete(*ticket, State::Cancelled, WaitResult::Aborted);
                // Discard outside iteration: destroying a transferred receive
                // right may recursively mutate this queue collection.
                cancelled.push_back(ticket);
                it = queue->second.tickets.erase(it);
            }
            if (queue->second.tickets.empty())
                queue = queues_.erase(queue);
            else
                ++queue;
        }
        for (const auto& ticket : cancelled)
            discard(*ticket);
    }

private:
    static void complete(Ticket& ticket, State state, WaitResult result)
    {
        ticket.state = state;
        static_cast<void>(ticket.waitq.clear_wait(ticket.node, ticket.generation, result));
    }
    struct Queue {
        std::list<Handle> tickets;
        std::size_t reserved { };
    };
    std::map<std::uint32_t, Queue> queues_;
};

} // namespace ilemu
