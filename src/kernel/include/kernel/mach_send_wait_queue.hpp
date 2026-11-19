// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
#include "mach/ipc_mqueue.hpp"
#include "mach/mach_message.hpp"

namespace ilemu {
// Serial cancellation index. Admission, FIFO and reservations belong to the
// destination mqueue; producer completion only publishes a host token.
template <class Message> class MachSendWaitQueue {
public:
    using Queue = IpcMqueue<Message, PendingMachReceive>;
    using State = typename Queue::SendState;
    using Ticket = typename Queue::Sender;
    using Handle = typename Queue::SenderHandle;
    using QueueResolver = std::function<std::shared_ptr<Queue>(std::uint32_t)>;
    void set_queue_resolver(QueueResolver resolve) { queues_ = std::move(resolve); }
    Handle wait(Message&& message, std::uint32_t task, std::uint32_t processor,
        std::uint32_t destination, std::optional<std::uint64_t> deadline,
        std::shared_ptr<HostCompletionQueue> completions, HostCompletionToken token,
        std::uint64_t now)
    {
        auto ticket = std::make_shared<Ticket>();
        ticket->message = std::move(message);
        ticket->task = task;
        ticket->processor = processor;
        ticket->destination = destination;
        ticket->queue = queues_(destination);
        assert(ticket->queue);
        ticket->deadline = deadline;
        ticket->completions = std::move(completions);
        ticket->completion = token;
        tickets_.push_back(ticket);
        ticket->queue->add_sender(ticket, now);
        return ticket;
    }
    bool empty() const { return tickets_.empty(); }
    void grant(std::uint32_t object, std::uint64_t now)
    {
        const auto queue = queues_(object);
        if (queue)
            queue->grant(now);
    }
    bool interrupt(const Handle& ticket, State state, std::uint64_t now)
    {
        assert(state == State::TimedOut || state == State::Interrupted);
        return ticket->queue->interrupt_sender(*ticket, state, now);
    }
    void retire(const Handle& ticket)
    {
        assert(ticket->state.load(std::memory_order_acquire) != State::Waiting);
        tickets_.remove(ticket);
        // Granted ownership follows ticket.message into post. Never expose
        // its slot to a younger sender between retirement and publication.
    }
    void destroy(std::uint32_t object, std::uint64_t now)
    {
        for (const auto& ticket : tickets_) {
            if (ticket->destination == object)
                ticket->queue->cancel_sender(*ticket, State::Destroyed, now);
        }
    }
    template <class Discard> void cancel(std::uint32_t task,
        std::optional<std::uint32_t> processor, std::uint64_t now, Discard discard)
    {
        std::vector<Handle> discarded;
        for (auto it = tickets_.begin(); it != tickets_.end();) {
            auto ticket = *it;
            if (ticket->task != task || (processor && ticket->processor != *processor)) { ++it; continue; }
            ticket->queue->cancel_sender(*ticket, State::Cancelled, now);
            discarded.push_back(ticket);
            it = tickets_.erase(it);
        }
        for (const auto& ticket : discarded) discard(*ticket);
    }
private:
    QueueResolver queues_;
    std::list<Handle> tickets_;
};
} // namespace ilemu
