// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
#include "foundation/host_completion.hpp"
#include <cassert>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace ilemu {

// Native receivers leave the wait queue at post time, before their thread runs.
// Selected messages survive suspension independently of the port queue.
// All ticket access holds mach_mutex; completion tokens cross to kernel
// dispatch.
template <class Message, class Receive> class MachReceiveWaitQueue {
public:
    enum class State {
        Waiting,
        MessageReady,
        TooLarge,
        TimedOut,
        Interrupted,
        PortChanged
    };
    struct Ticket {
        Ticket(std::uint32_t owner, const Receive& pending,
            std::shared_ptr<HostCompletionQueue> queue,
            HostCompletionToken token)
            : task { owner }
            , receive { pending }
            , completions { std::move(queue) }
            , completion { token }
        {
        }
        std::uint32_t task;
        Receive receive;
        State state { State::Waiting };
        std::optional<Message> message;
        std::uint32_t destination { };
        std::uint32_t sequence_number { };
        std::uint32_t message_size { };
        std::shared_ptr<HostCompletionQueue> completions;
        HostCompletionToken completion;
    };
    struct WaitingReceivers {
        std::mutex mutex;
        std::map<std::uint64_t, Ticket*> tickets;
    };
    using QueueResolver = std::function<WaitingReceivers*(std::uint32_t)>;
    void set_queue_resolver(QueueResolver resolve)
    {
        waiting_ = std::move(resolve);
    }
    void wait(std::uint32_t task, const Receive& receive,
        std::shared_ptr<HostCompletionQueue> queue, HostCompletionToken token)
    {
        auto [it, inserted] = tickets_.try_emplace(receive.wait_queue_sequence,
            task, receive, std::move(queue), token);
        assert(inserted);
        auto* receivers = waiting_(*receive.receive_object);
        assert(receivers);
        const std::lock_guard lock { receivers->mutex };
        receivers->tickets.emplace(receive.wait_queue_sequence, &it->second);
    }
    Ticket* find(std::uint64_t sequence)
    {
        const auto it = tickets_.find(sequence);
        return it == tickets_.end() ? nullptr : &it->second;
    }
    Ticket* first(std::uint32_t object)
    {
        auto* queue = waiting_(object);
        if (!queue)
            return nullptr;
        const std::lock_guard lock { queue->mutex };
        return queue->tickets.empty() ? nullptr
                                      : queue->tickets.begin()->second;
    }
    void complete(Ticket& ticket, State state)
    {
        assert(ticket.state == State::Waiting);
        detach(ticket);
        ticket.state = state;
        ticket.completions->publish(ticket.completion);
    }
    void changed(std::uint32_t object)
    {
        while (auto* ticket = first(object))
            complete(*ticket, State::PortChanged);
    }
    template <class Validate>
    void validate(std::uint32_t object, Validate valid)
    {
        auto* queue = waiting_(object);
        if (!queue)
            return;
        std::vector<Ticket*> changed;
        {
            const std::lock_guard lock { queue->mutex };
            for (const auto& [sequence, ticket] : queue->tickets) {
                static_cast<void>(sequence);
                if (!valid(*ticket))
                    changed.push_back(ticket);
            }
        }
        for (auto* ticket : changed)
            complete(*ticket, State::PortChanged);
    }
    void retire(std::uint64_t sequence)
    {
        const auto it = tickets_.find(sequence);
        if (it == tickets_.end())
            return;
        detach(it->second);
        tickets_.erase(it);
    }
    template <class Discard>
    void cancel(std::uint32_t task, std::optional<std::uint32_t> processor,
        Discard discard)
    {
        // Rights destruction can reenter IPC. Detach first, then destroy.
        std::vector<Message> messages;
        for (auto it = tickets_.begin(); it != tickets_.end();) {
            auto& ticket = it->second;
            if (ticket.task != task ||
                (processor && ticket.receive.processor != *processor)) {
                ++it;
                continue;
            }
            detach(ticket);
            if (ticket.message)
                messages.push_back(std::move(*ticket.message));
            it = tickets_.erase(it);
        }
        for (auto& message : messages)
            discard(message);
    }

private:
    void detach(const Ticket& ticket)
    {
        if (ticket.state != State::Waiting)
            return;
        auto* queue = waiting_(*ticket.receive.receive_object);
        assert(queue);
        const std::lock_guard lock { queue->mutex };
        queue->tickets.erase(ticket.receive.wait_queue_sequence);
    }
    std::map<std::uint64_t, Ticket> tickets_;
    QueueResolver waiting_;
};
} // namespace ilemu
