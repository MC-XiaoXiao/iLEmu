// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "foundation/host_completion.hpp"
#include "foundation/io_event.hpp"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace ilemu {

// ipc_mqueue owns selection, waiter identity and admission. No operation here
// reads ipc_space or modifies the scheduler's serial WaitQueue.
template <class Message, class Receive>
class IpcMqueue : public std::enable_shared_from_this<IpcMqueue<Message, Receive>> {
public:
    using Queue = IpcMqueue;
    using Handle = std::shared_ptr<Queue>;
    enum class ReceiveState { Waiting, HidReserved, MessageReady, TooLarge, TimedOut, Interrupted, PortChanged };
    enum class SendState { Waiting, Granted, TimedOut, Interrupted, Destroyed, Cancelled };
    struct Receiver {
        std::uint32_t task;
        Receive receive;
        Handle queue;
        std::atomic<ReceiveState> state { ReceiveState::Waiting };
        std::optional<Message> message { };
        std::uint32_t destination { }, sequence_number { }, message_size { };
        std::uint64_t context { };
        std::shared_ptr<HostCompletionQueue> completions;
        HostCompletionToken completion;
    };
    struct Sender {
        Message message;
        std::uint32_t task, processor, destination;
        Handle queue;
        std::optional<std::uint64_t> deadline;
        std::atomic<SendState> state { SendState::Waiting };
        std::shared_ptr<HostCompletionQueue> completions;
        HostCompletionToken completion;
    };
    using ReceiverHandle = std::shared_ptr<Receiver>;
    using SenderHandle = std::shared_ptr<Sender>;
    struct Link { Handle set; std::uint64_t sequence; };
    struct Selection {
        ReceiveState state { ReceiveState::MessageReady };
        std::optional<Message> message { };
        std::uint32_t destination { }, sequence_number { }, message_size { };
        std::uint64_t context { };
    };
    struct Actions {
        struct Completion { std::shared_ptr<HostCompletionQueue> queue; HostCompletionToken token; };
        std::vector<Completion> completions;
        std::vector<Handle> changed;
        void publish()
        {
            // Queue state and result fields are committed before any wake.
            std::sort(changed.begin(), changed.end(), [](const auto& a, const auto& b) { return a->object < b->object; });
            changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
            for (const auto& queue : changed) {
                queue->changed(queue->object);
                queue->events.signal();
            }
            for (const auto& completion : completions)
                completion.queue->publish(completion.token);
        }
    };

    IpcMqueue(std::uint32_t identity, bool set,
        std::function<std::uint32_t(const Message&, const Receive&)> size,
        std::function<void(std::uint32_t)> transition)
        : object { identity }, is_set { set }, required_size { std::move(size) }, changed { std::move(transition) }
    { }

    const std::uint32_t object;
    const bool is_set;
    mutable std::mutex mutex;
    bool active { true };
    std::deque<Message> messages;
    std::uint32_t sequence_number { }, queue_limit { 5U };
    std::uint64_t context { };
    // Includes posted messages and accepted posts not yet published. A grant
    // transfers a slot without making it available to a younger sender.
    std::size_t message_count { };
    std::map<std::uint64_t, std::weak_ptr<Receiver>> receivers;
    std::list<std::weak_ptr<Sender>> senders;
    std::vector<Link> links;
    std::deque<std::weak_ptr<Queue>> ready;
    IoEventSource events;

    [[nodiscard]] bool full() const
    {
        const std::lock_guard lock { mutex };
        return message_count >= queue_limit;
    }
    [[nodiscard]] bool reserve(Message& message, bool always = false)
    {
        const std::lock_guard lock { mutex };
        assert(!is_set && !message.queue_reserved);
        if (!active || (!always && (message_count >= queue_limit || !senders.empty())))
            return false;
        ++message_count;
        message.queue_reserved = true;
        return true;
    }
    [[nodiscard]] ReceiverHandle first_receiver() const
    {
        const std::lock_guard lock { mutex };
        return first_receiver_locked();
    }
    [[nodiscard]] std::vector<std::uint32_t> ready_members() const
    {
        const std::lock_guard lock { mutex };
        std::vector<std::uint32_t> result;
        for (const auto& member : ready) {
            const auto port = member.lock();
            assert(port);
            result.push_back(port->object);
        }
        return result;
    }
    void link(const Handle& set, std::uint64_t sequence)
    {
        assert(!is_set && set->is_set);
        const std::lock_guard port_lock { mutex };
        const std::lock_guard set_lock { set->mutex };
        assert(std::none_of(links.begin(), links.end(), [&](const auto& link) { return link.set == set; }));
        links.push_back({ set, sequence });
        if (!messages.empty())
            set->ready.push_back(this->shared_from_this());
    }
    void unlink(const Handle& set)
    {
        const std::lock_guard port_lock { mutex };
        const std::lock_guard set_lock { set->mutex };
        std::erase_if(links, [&](const auto& link) { return link.set == set; });
        std::erase_if(set->ready, [&](const auto& member) { return member.lock().get() == this; });
    }
    bool post(Message& message, std::uint64_t now)
    {
        Actions actions;
        {
            const std::lock_guard lock { mutex };
            assert(!is_set);
            if (!active) {
                if (message.queue_reserved) {
                    assert(message_count != 0U);
                    --message_count;
                    message.queue_reserved = false;
                }
                return false;
            }
            if (!message.queue_reserved) {
                ++message_count; // kernel-originated MACH_SEND_ALWAYS
                message.queue_reserved = true;
            }
            auto set_locks = lock_sets_locked();
            drain_locked(now, actions);
            if (messages.empty() && handoff_locked(message, now, actions)) {
                release_slot_locked(now, actions);
            } else {
                for (auto older = messages.rbegin(); older != messages.rend() &&
                        older->qos.override_tier < message.qos.override_tier; ++older)
                    older->qos.override_tier = message.qos.override_tier;
                const bool was_empty = messages.empty();
                messages.push_back(std::move(message));
                message.queue_reserved = false;
                if (was_empty)
                    add_ready_locked();
            }
            mark_changed_locked(actions);
        }
        actions.publish();
        return true;
    }
    void service(std::uint64_t now)
    {
        if (is_set) {
            std::vector<Handle> ports;
            {
                const std::lock_guard lock { mutex };
                for (const auto& member : ready) {
                    auto port = member.lock();
                    assert(port);
                    ports.push_back(std::move(port));
                }
            }
            for (const auto& port : ports)
                port->service(now);
            return;
        }
        Actions actions;
        {
            const std::lock_guard lock { mutex };
            auto set_locks = lock_sets_locked();
            drain_locked(now, actions);
        }
        actions.publish();
    }
    std::optional<Selection> select(const Receive& receive, std::uint64_t now)
    {
        Actions actions;
        std::optional<Selection> result;
        if (!is_set) {
            {
                const std::lock_guard lock { mutex };
                auto set_locks = lock_sets_locked();
                drain_locked(now, actions);
                result = select_locked(receive, now, actions);
            }
        } else {
            // Native set receive reverses producer port->set order. A failed
            // port try-lock releases the set and retries; it never blocks.
            std::unique_lock set_lock { mutex };
            if (!active)
                return Selection { ReceiveState::PortChanged };
            while (!ready.empty()) {
                auto port = ready.front().lock();
                assert(port);
                std::unique_lock port_lock { port->mutex, std::try_to_lock };
                if (!port_lock) {
                    set_lock.unlock();
                    std::this_thread::yield();
                    set_lock.lock();
                    continue;
                }
                ready.pop_front();
                if (!port->active || port->messages.empty())
                    continue;
                ready.push_back(port);
                // Release the reverse-order lock before acquiring the other
                // linked sets, always in port->set order.
                set_lock.unlock();
                auto set_locks = port->lock_sets_locked();
                if (!active) {
                    result = Selection { ReceiveState::PortChanged };
                    break;
                }
                port->drain_locked(now, actions);
                result = port->select_locked(receive, now, actions);
                if (result)
                    break;
                set_locks.clear();
                port_lock.unlock();
                set_lock.lock();
            }
        }
        actions.publish();
        return result;
    }
    void add_receiver(const ReceiverHandle& receiver, std::uint64_t now)
    {
        Actions actions;
        {
            const std::lock_guard lock { mutex };
            if (!active)
                finish_receiver_locked(*receiver, ReceiveState::PortChanged, actions);
            else {
                const auto [it, inserted] = receivers.emplace(receiver->receive.wait_queue_sequence, receiver);
                static_cast<void>(it);
                assert(inserted);
            }
        }
        actions.publish();
        service(now);
    }
    bool finish_receiver(Receiver& receiver, ReceiveState state)
    {
        Actions actions;
        {
            const std::lock_guard lock { mutex };
            if (receiver.state.load(std::memory_order_acquire) != ReceiveState::Waiting)
                return false;
            finish_receiver_locked(receiver, state, actions);
        }
        actions.publish();
        return true;
    }
    void add_sender(const SenderHandle& sender, std::uint64_t now)
    {
        Actions actions;
        {
            const std::lock_guard lock { mutex };
            if (!active)
                finish_sender_locked(*sender, SendState::Destroyed, actions);
            else {
                senders.push_back(sender);
                grant_locked(now, actions);
            }
        }
        actions.publish();
    }
    bool interrupt_sender(Sender& sender, SendState state, std::uint64_t now)
    {
        Actions actions;
        {
            const std::lock_guard lock { mutex };
            if (sender.state.load(std::memory_order_acquire) != SendState::Waiting)
                return false;
            std::erase_if(senders, [&](const auto& candidate) { return candidate.lock().get() == &sender; });
            finish_sender_locked(sender, state, actions);
            grant_locked(now, actions);
        }
        actions.publish();
        return true;
    }
    // Task cancellation/port death can retire a granted sender. Its slot and
    // state change atomically, and an already published grant is never posted
    // a second time as a cancellation completion.
    void cancel_sender(Sender& sender, SendState state, std::uint64_t now)
    {
        assert(state == SendState::Cancelled || state == SendState::Destroyed);
        Actions actions;
        {
            const std::lock_guard lock { mutex };
            const auto previous = sender.state.load(std::memory_order_relaxed);
            if (state == SendState::Destroyed && previous != SendState::Waiting &&
                previous != SendState::Granted)
                return;
            if (previous == SendState::Waiting) {
                std::erase_if(senders, [&](const auto& entry) { return entry.lock().get() == &sender; });
                finish_sender_locked(sender, state, actions);
            } else {
                sender.state.store(state, std::memory_order_release);
                if (sender.message.queue_reserved) {
                    sender.message.queue_reserved = false;
                    release_slot_locked(now, actions);
                }
            }
            grant_locked(now, actions);
        }
        actions.publish();
    }
    void deactivate(std::uint64_t now)
    {
        Actions actions;
        {
            const std::lock_guard lock { mutex };
            if (!active)
                return;
            auto set_locks = lock_sets_locked();
            active = false;
            while (auto receiver = first_receiver_locked())
                finish_receiver_locked(*receiver, ReceiveState::PortChanged, actions);
            while (!senders.empty()) {
                auto sender = senders.front().lock();
                assert(sender);
                senders.pop_front();
                const auto state = sender->deadline && now >= *sender->deadline
                    ? SendState::TimedOut : SendState::Destroyed;
                finish_sender_locked(*sender, state, actions);
            }
            remove_ready_locked();
            mark_changed_locked(actions);
        }
        actions.publish();
    }
    void release_reservation(Message& message, std::uint64_t now)
    {
        Actions actions;
        {
            const std::lock_guard lock { mutex };
            assert(message.queue_reserved);
            message.queue_reserved = false;
            release_slot_locked(now, actions);
        }
        actions.publish();
    }
    void grant(std::uint64_t now)
    {
        Actions actions;
        {
            const std::lock_guard lock { mutex };
            grant_locked(now, actions);
        }
        actions.publish();
    }
    std::deque<Message> take_messages(std::uint64_t now, bool deactivate = false)
    {
        Actions actions;
        std::deque<Message> discarded;
        {
            const std::lock_guard lock { mutex };
            auto set_locks = lock_sets_locked();
            const bool deactivated = deactivate && active;
            if (deactivate) {
                active = false;
                while (auto receiver = first_receiver_locked())
                    finish_receiver_locked(*receiver, ReceiveState::PortChanged, actions);
                while (!senders.empty()) {
                    auto sender = senders.front().lock();
                    assert(sender);
                    senders.pop_front();
                    const auto state = sender->deadline && now >= *sender->deadline
                        ? SendState::TimedOut : SendState::Destroyed;
                    finish_sender_locked(*sender, state, actions);
                }
            }
            discarded.swap(messages);
            assert(message_count >= discarded.size());
            message_count -= discarded.size();
            for (auto& message : discarded)
                message.queue_reserved = false;
            remove_ready_locked();
            if (active)
                grant_locked(now, actions);
            if (deactivated || !discarded.empty())
                mark_changed_locked(actions);
        }
        actions.publish();
        return discarded;
    }
    template <class Predicate>
    std::deque<Message> remove_messages(Predicate predicate, std::uint64_t now)
    {
        Actions actions;
        std::deque<Message> discarded;
        {
            const std::lock_guard lock { mutex };
            auto set_locks = lock_sets_locked();
            for (auto it = messages.begin(); it != messages.end();) {
                if (!predicate(*it)) { ++it; continue; }
                discarded.push_back(std::move(*it));
                discarded.back().queue_reserved = false;
                it = messages.erase(it);
                assert(message_count != 0U);
                --message_count;
            }
            if (!discarded.empty()) {
                if (messages.empty())
                    remove_ready_locked();
                grant_locked(now, actions);
                mark_changed_locked(actions);
            }
        }
        actions.publish();
        return discarded;
    }

private:
    std::function<std::uint32_t(const Message&, const Receive&)> required_size;
    std::function<void(std::uint32_t)> changed;
    ReceiverHandle first_receiver_locked() const
    {
        if (receivers.empty())
            return { };
        auto receiver = receivers.begin()->second.lock();
        assert(receiver && receiver->state.load(std::memory_order_acquire) == ReceiveState::Waiting);
        return receiver;
    }
    std::vector<std::unique_lock<std::mutex>> lock_sets_locked() const
    {
        std::vector<Handle> sets;
        for (const auto& link : links)
            sets.push_back(link.set);
        std::sort(sets.begin(), sets.end(), [](const auto& a, const auto& b) { return a->object < b->object; });
        std::vector<std::unique_lock<std::mutex>> locks;
        for (const auto& set : sets)
            locks.emplace_back(set->mutex);
        return locks;
    }
    void finish_receiver_locked(Receiver& receiver, ReceiveState state, Actions& actions)
    {
        assert(receiver.queue.get() == this);
        assert(receiver.state.load(std::memory_order_relaxed) == ReceiveState::Waiting);
        receivers.erase(receiver.receive.wait_queue_sequence);
        receiver.state.store(state, std::memory_order_release);
        actions.completions.push_back({ receiver.completions, receiver.completion });
        actions.changed.push_back(this->shared_from_this());
    }
    static void finish_sender_locked(Sender& sender, SendState state, Actions& actions)
    {
        sender.state.store(state, std::memory_order_release);
        actions.completions.push_back({ sender.completions, sender.completion });
        actions.changed.push_back(sender.queue);
    }
    void grant_locked(std::uint64_t now, Actions& actions)
    {
        while (active && !senders.empty()) {
            auto sender = senders.front().lock();
            assert(sender && sender->state.load(std::memory_order_relaxed) == SendState::Waiting);
            if (sender->deadline && now >= *sender->deadline) {
                senders.pop_front();
                finish_sender_locked(*sender, SendState::TimedOut, actions);
            } else if (message_count < queue_limit) {
                senders.pop_front();
                ++message_count;
                assert(!sender->message.queue_reserved);
                sender->message.queue_reserved = true;
                finish_sender_locked(*sender, SendState::Granted, actions);
            } else
                break;
        }
    }
    void release_slot_locked(std::uint64_t now, Actions& actions)
    {
        assert(message_count != 0U);
        --message_count;
        grant_locked(now, actions);
    }
    bool handoff_locked(Message& message, std::uint64_t now, Actions& actions)
    {
        for (;;) {
            auto receiver = first_receiver_locked();
            auto position = receiver ? receiver->receive.wait_queue_sequence : UINT64_MAX;
            for (const auto& link : links) {
                if (link.sequence >= position)
                    continue;
                if (auto candidate = link.set->first_receiver_locked()) {
                    receiver = std::move(candidate);
                    position = link.sequence;
                }
            }
            if (!receiver)
                return false;
            auto& owner = *receiver->queue;
            if (receiver->receive.deadline && now >= *receiver->receive.deadline) {
                owner.finish_receiver_locked(*receiver, ReceiveState::TimedOut, actions);
                continue;
            }
            receiver->message_size = static_cast<std::uint32_t>(message.bytes.size());
            // MACH_RCV_LARGE is part of the stable Mach ABI.
            if ((receiver->receive.options & 0x4U) != 0U && receiver->receive.receive_size < required_size(message, receiver->receive)) {
                owner.finish_receiver_locked(*receiver, ReceiveState::TooLarge, actions);
                continue;
            }
            receiver->destination = object;
            receiver->sequence_number = sequence_number++;
            receiver->context = context;
            message.queue_reserved = false;
            receiver->message.emplace(std::move(message));
            owner.finish_receiver_locked(*receiver, ReceiveState::MessageReady, actions);
            return true;
        }
    }
    void drain_locked(std::uint64_t now, Actions& actions)
    {
        while (!messages.empty() && handoff_locked(messages.front(), now, actions)) {
            messages.pop_front();
            release_slot_locked(now, actions);
            mark_changed_locked(actions);
        }
        if (messages.empty())
            remove_ready_locked();
    }
    std::optional<Selection> select_locked(const Receive& receive, std::uint64_t now, Actions& actions)
    {
        if (!active)
            return Selection { ReceiveState::PortChanged };
        if (messages.empty())
            return std::nullopt;
        auto& message = messages.front();
        Selection result;
        result.destination = object;
        result.message_size = static_cast<std::uint32_t>(message.bytes.size());
        if ((receive.options & 0x4U) != 0U && receive.receive_size < required_size(message, receive)) {
            result.state = ReceiveState::TooLarge;
            return result;
        }
        result.sequence_number = sequence_number++;
        result.context = context;
        message.queue_reserved = false;
        result.message.emplace(std::move(message));
        messages.pop_front();
        release_slot_locked(now, actions);
        if (messages.empty())
            remove_ready_locked();
        mark_changed_locked(actions);
        return result;
    }
    void add_ready_locked()
    {
        for (const auto& link : links) {
            assert(std::none_of(link.set->ready.begin(), link.set->ready.end(), [&](const auto& member) { return member.lock().get() == this; }));
            link.set->ready.push_back(this->shared_from_this());
        }
    }
    void remove_ready_locked()
    {
        for (const auto& link : links)
            std::erase_if(link.set->ready, [&](const auto& member) { return member.lock().get() == this; });
    }
    void mark_changed_locked(Actions& actions)
    {
        actions.changed.push_back(this->shared_from_this());
        for (const auto& link : links)
            actions.changed.push_back(link.set);
    }
};
} // namespace ilemu
