// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <unordered_map>
#include <algorithm>
#include <boost/container/small_vector.hpp>
#include <optional>
#include <utility>
#include <vector>

namespace ilemu {

// Native receivers leave the wait queue at post time, before their thread runs.
// Selected messages survive suspension independently of the port queue.
// All access holds mach_mutex; polling uses the existing object generation.
template <class Message, class Receive> class MachReceiveWaitQueue {
public:
    enum class State { Waiting, MessageReady, TooLarge, TimedOut, PortChanged };
    struct Ticket {
        std::uint32_t task;
        Receive receive;
        State state { State::Waiting };
        std::optional<Message> message { };
        std::uint32_t destination { };
        std::uint32_t sequence_number { };
        std::uint32_t message_size { };
        bool wide_descriptors { };
    };
    void wait(std::uint32_t task, const Receive& receive, bool wide_descriptors = false)
    {
        auto [it, inserted] = tickets_.try_emplace(
            receive.wait_queue_sequence, Ticket { task, receive });
        if (inserted) {
            it->second.wide_descriptors = wide_descriptors;
            auto& fifo = waiting_[*receive.receive_object];
            const auto pos = std::lower_bound(fifo.begin(), fifo.end(), receive.wait_queue_sequence,
                [](const Ticket* item, auto sequence) { return item->receive.wait_queue_sequence < sequence; });
            fifo.insert(pos, &it->second);
            indexed_[*receive.receive_object].push_back(&it->second);
            by_task_[task].push_back(&it->second);
        }
    }
    Ticket* find(std::uint64_t sequence)
    {
        const auto it = tickets_.find(sequence);
        return it == tickets_.end() ? nullptr : &it->second;
    }
    Ticket* first(std::uint32_t object)
    {
        const auto it = waiting_.find(object);
        return it == waiting_.end() ? nullptr : it->second.front();
    }
    // Completed tickets remain visible until copyout or cancellation.
    template<class Visitor>
    void visit(std::uint32_t object, std::uint32_t task, Visitor visitor) const
    {
        if (const auto it = indexed_.find(object); it != indexed_.end())
            for (const auto* ticket : it->second)
                if (ticket->task == task)
                    visitor(ticket->receive);
    }
    bool empty() const { return waiting_.empty(); }
    // Runs under mach_mutex after the completed ticket leaves the wait index.
    void set_completion_handler(std::function<void(std::uint32_t)> handler)
    {
        completion_handler_ = std::move(handler);
    }
    // Darwin 13 wakes the old receive queue with THREAD_RESTART. Completed
    // handoffs have already left waiting_ and retain their selected message.
    void port_changed(std::uint32_t object)
    {
        auto waiters = waiting_.extract(object);
        if (!waiters)
            return;
        for (auto* ticket : waiters.mapped()) {
            ticket->state = State::PortChanged;
            if (completion_handler_)
                completion_handler_(ticket->task);
        }
    }
    // Membership changes can expose a message without invalidating the wait.
    void topology_changed(std::uint32_t object)
    {
        if (!completion_handler_)
            return;
        const auto notify = [&](const auto& entries) {
            for (const auto* ticket : entries)
                completion_handler_(ticket->task);
        };
        if (!object) {
            for (const auto& [name, entries] : waiting_)
                notify(entries);
        } else if (const auto it = waiting_.find(object); it != waiting_.end()) {
            notify(it->second);
        }
    }
    void complete(Ticket& ticket, State state)
    {
        detach(ticket);
        ticket.state = state;
        if (completion_handler_)
            completion_handler_(ticket.task);
    }
    template<class Discard>
    void retire(std::uint64_t sequence, Discard discard)
    {
        auto node = tickets_.extract(sequence);
        if (node.empty())
            return;
        auto& ticket = node.mapped();
        auto task = by_task_.find(ticket.task);
        auto& entries = task->second;
        entries.erase(std::find(entries.begin(), entries.end(), &ticket));
        if (entries.empty())
            by_task_.erase(task);
        remove(ticket);
        // Rights destruction can reenter IPC. The extracted node owns the
        // message until the discard finishes, outside all wait indices.
        if (ticket.message)
            discard(*ticket.message);
    }
    void retire(std::uint64_t sequence)
    {
        retire(sequence, [](Message&) { });
    }
    template <class Discard>
    void cancel(std::uint32_t task, std::optional<std::uint32_t> processor,
        Discard discard)
    {
        const auto found = by_task_.find(task);
        if (found == by_task_.end())
            return;
        // Completed tickets still own rights. Unlink the entire selection
        // before any discard can reenter IPC and register another receive.
        std::map<std::uint64_t, Message> messages;
        auto& entries = found->second;
        auto retained = entries.begin();
        for (auto* ticket : entries) {
            if (processor && ticket->receive.processor != *processor) {
                *retained++ = ticket;
                continue;
            }
            const auto sequence = ticket->receive.wait_queue_sequence;
            remove(*ticket);
            if (ticket->message)
                messages.emplace(sequence, std::move(*ticket->message));
            tickets_.erase(sequence);
        }
        entries.erase(retained, entries.end());
        if (entries.empty())
            by_task_.erase(found);
        for (auto& [sequence, message] : messages)
            discard(message);
    }

private:
    void remove(const Ticket& ticket)
    {
        if (ticket.state == State::Waiting)
            detach(ticket);
        auto it = indexed_.find(*ticket.receive.receive_object);
        auto& entries = it->second;
        entries.erase(std::find(entries.begin(), entries.end(), &ticket));
        if (entries.empty())
            indexed_.erase(it);
    }
    void detach(const Ticket& ticket)
    {
        const auto it = waiting_.find(*ticket.receive.receive_object);
        if (it == waiting_.end())
            return;
        auto& fifo = it->second;
        if (const auto pos = std::find(fifo.begin(), fifo.end(), &ticket); pos != fifo.end())
            fifo.erase(pos);
        if (it->second.empty())
            waiting_.erase(it);
    }
    std::function<void(std::uint32_t)> completion_handler_;
    std::unordered_map<std::uint64_t, Ticket> tickets_;
    std::unordered_map<std::uint32_t, boost::container::small_vector<Ticket*, 2>> waiting_, indexed_, by_task_;
};
} // namespace ilemu
