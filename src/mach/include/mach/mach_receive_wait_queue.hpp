// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
#include "mach/ipc_mqueue.hpp"

namespace ilemu {
// Registry access belongs to the serial kernel boundary. Producers retain
// tickets from an mqueue, never from this index.
template <class Message, class Receive> class MachReceiveWaitQueue {
public:
    using Queue = IpcMqueue<Message, Receive>;
    using State = typename Queue::ReceiveState;
    using Ticket = typename Queue::Receiver;
    using Handle = typename Queue::ReceiverHandle;
    using WaitingReceivers = Queue;
    using QueueResolver = std::function<std::shared_ptr<Queue>(std::uint32_t)>;
    void set_queue_resolver(QueueResolver resolve) { waiting_ = std::move(resolve); }
    void wait(std::uint32_t task, const Receive& receive,
        std::shared_ptr<HostCompletionQueue> completions, HostCompletionToken token,
        std::uint64_t now)
    {
        auto ticket = std::make_shared<Ticket>();
        ticket->task = task;
        ticket->receive = receive;
        ticket->queue = waiting_(*receive.receive_object);
        assert(ticket->queue);
        ticket->completions = std::move(completions);
        ticket->completion = token;
        const auto [it, inserted] = tickets_.emplace(receive.wait_queue_sequence, ticket);
        static_cast<void>(it);
        assert(inserted);
        ticket->queue->add_receiver(ticket, now);
    }
    Handle handle(std::uint64_t sequence)
    {
        const auto it = tickets_.find(sequence);
        return it == tickets_.end() ? Handle { } : it->second;
    }
    Ticket* find(std::uint64_t sequence)
    {
        const auto it = tickets_.find(sequence);
        return it == tickets_.end() ? nullptr : it->second.get();
    }
    Handle first(std::uint32_t object)
    {
        const auto queue = waiting_(object);
        return queue ? queue->first_receiver() : Handle { };
    }
    bool complete(Ticket& ticket, State state) { return ticket.queue->finish_receiver(ticket, state); }
    void changed(std::uint32_t object)
    {
        const auto queue = waiting_(object);
        if (!queue) return;
        while (auto ticket = queue->first_receiver())
            queue->finish_receiver(*ticket, State::PortChanged);
    }
    template <class Visit> void visit_receivers(std::uint32_t object, Visit visit)
    {
        const auto queue = waiting_(object);
        if (!queue) return;
        std::vector<Handle> receivers;
        {
            const std::lock_guard lock { queue->mutex };
            for (const auto& [sequence, weak] : queue->receivers) {
                static_cast<void>(sequence);
                auto ticket = weak.lock();
                assert(ticket);
                receivers.push_back(std::move(ticket));
            }
        }
        for (const auto& ticket : receivers)
            visit(*ticket);
    }
    void retire(std::uint64_t sequence)
    {
        const auto it = tickets_.find(sequence);
        if (it == tickets_.end()) return;
        const auto& ticket = it->second;
        {
            const std::lock_guard lock { ticket->queue->mutex };
            ticket->queue->receivers.erase(sequence);
        }
        tickets_.erase(it);
    }
    template <class Discard> void cancel(std::uint32_t task,
        std::optional<std::uint32_t> processor, Discard discard)
    {
        std::vector<Message> discarded;
        for (auto it = tickets_.begin(); it != tickets_.end();) {
            const auto& ticket = it->second;
            if (ticket->task != task || (processor && ticket->receive.processor != *processor)) { ++it; continue; }
            {
                const std::lock_guard lock { ticket->queue->mutex };
                ticket->queue->receivers.erase(ticket->receive.wait_queue_sequence);
                if (ticket->state.load(std::memory_order_relaxed) == State::Waiting)
                    ticket->state.store(State::Interrupted, std::memory_order_release);
                if (ticket->message) {
                    discarded.push_back(std::move(*ticket->message));
                    ticket->message.reset();
                }
            }
            it = tickets_.erase(it);
        }
        for (auto& message : discarded) discard(message);
    }
private:
    std::map<std::uint64_t, Handle> tickets_;
    QueueResolver waiting_;
};
} // namespace ilemu
