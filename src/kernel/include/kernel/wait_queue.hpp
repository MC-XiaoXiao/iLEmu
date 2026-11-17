// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "foundation/deadline_queue.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ilemu {

// WaitQueue, WaitCompletionQueue and thread WaitRecords are accessed only at
// serialized kernel boundaries (Immediate on one CPU, Deferred on multiple CPUs).

enum class WaitKind : std::uint8_t {
    None,
    Semaphore,
    Psynch,
    Ulock,
    Flock,
    RecordLock,
    Child,
    MachSend,
    MachReceive,
    Kevent,
    Recvmsg,
    SocketRead,
    HostConnect,
    HostAccept,
    HostWrite,
    UnixAccept,
    Select,
    Poll,
    Timer,
    SignalSuspend,
    SignalWait,
    FileIo,
    AioSuspend,
    FileRename,
    FilesystemDispatch,
    FileMapping,
    FilePageFault,
    ProcessImage,
    Exception,
    UserlandCall,
};

enum class WaitResult : std::uint8_t {
    None,
    Waiting,
    Awakened,
    TimedOut,
    Interrupted,
    Aborted,
    Terminated,
};

struct WaitEvent {
    WaitKind kind { WaitKind::None };
    std::uint64_t object { };

    bool operator==(const WaitEvent&) const = default;
};

class WaitQueue;
class WaitList;
class WaitCompletionQueue;
class WaitEventList;
struct WaitNode;

struct WaitLink {
    WaitNode* node {};
    WaitEvent event;
    WaitLink* previous {};
    WaitLink* next {};
};

struct WaitNode {
    std::uint32_t pid { };
    std::uint32_t processor { };
    WaitKind kind { WaitKind::None };
    WaitEvent event;
    std::uint64_t generation { };
    std::optional<std::uint64_t> deadline;
    WaitResult result { WaitResult::None };
    std::uint32_t value { };
    void (*service)(WaitNode&) { };

    WaitNode() = default;
    ~WaitNode() { assert(!list_ && !wait_queue_); }
    WaitNode(const WaitNode&) = delete;
    WaitNode& operator=(const WaitNode&) = delete;

private:
    friend class WaitQueue;
    friend class WaitCompletionQueue;
    friend class WaitList;
    WaitLink event_link_ { this, {} };
    std::vector<std::unique_ptr<WaitLink>> links_;
    WaitNode* previous_ { };
    WaitNode* next_ { };
    WaitList* list_ { };
    WaitQueue* wait_queue_ { };
    WaitCompletionQueue* completion_queue_ { };
};

class WaitList {
public:
    class iterator {
    public:
        using value_type = WaitNode;
        using difference_type = std::ptrdiff_t;
        using reference = WaitNode&;
        using pointer = WaitNode*;
        using iterator_category = std::forward_iterator_tag;
        explicit iterator(WaitNode* node = nullptr) : node_ { node } {}
        WaitNode& operator*() const { return *node_; }
        WaitNode* operator->() const { return node_; }
        iterator& operator++() { node_ = node_->next_; return *this; }
        iterator operator++(int) { auto old = *this; ++*this; return old; }
        bool operator==(const iterator&) const = default;
    private:
        friend class WaitList;
        WaitNode* node_;
    };

    WaitList() = default;
    WaitList(const WaitList&) = delete;
    WaitList& operator=(const WaitList&) = delete;
    ~WaitList() { assert(empty()); }
    [[nodiscard]] bool empty() const { return first_ == nullptr; }
    [[nodiscard]] std::size_t size() const { return size_; }
    [[nodiscard]] WaitNode& front() const { assert(first_); return *first_; }
    [[nodiscard]] iterator begin() const { return iterator { first_ }; }
    [[nodiscard]] iterator end() const { return iterator {}; }
    [[nodiscard]] iterator iterator_to(WaitNode& node) const
    {
        assert(node.list_ == this);
        return iterator { &node };
    }
    void push_back(WaitNode& node)
    {
        assert(!node.list_);
        node.list_ = this;
        node.previous_ = last_;
        node.next_ = nullptr;
        if (last_)
            last_->next_ = &node;
        else
            first_ = &node;
        last_ = &node;
        ++size_;
    }
    void erase(iterator position)
    {
        auto& node = *position;
        assert(node.list_ == this);
        if (node.previous_)
            node.previous_->next_ = node.next_;
        else
            first_ = node.next_;
        if (node.next_)
            node.next_->previous_ = node.previous_;
        else
            last_ = node.previous_;
        node.previous_ = nullptr;
        node.next_ = nullptr;
        node.list_ = nullptr;
        --size_;
    }
private:
    WaitNode* first_ { };
    WaitNode* last_ { };
    std::size_t size_ { };
};

class WaitEventList {
public:
    class iterator {
    public:
        using value_type = WaitNode;
        using difference_type = std::ptrdiff_t;
        using reference = WaitNode&;
        using pointer = WaitNode*;
        using iterator_category = std::forward_iterator_tag;
        explicit iterator(WaitLink* link = nullptr) : link_ { link } {}
        WaitNode& operator*() const { return *link_->node; }
        WaitNode* operator->() const { return link_->node; }
        iterator& operator++() { link_ = link_->next; return *this; }
        iterator operator++(int) { auto old = *this; ++*this; return old; }
        bool operator==(const iterator&) const = default;
    private:
        WaitLink* link_;
    };
    ~WaitEventList() { assert(empty()); }
    [[nodiscard]] bool empty() const { return !first_; }
    [[nodiscard]] std::size_t size() const { return size_; }
    [[nodiscard]] WaitNode& front() const { assert(first_); return *first_->node; }
    [[nodiscard]] iterator begin() const { return iterator { first_ }; }
    [[nodiscard]] iterator end() const { return iterator {}; }
private:
    friend class WaitQueue;
    void push_back(WaitLink& link)
    {
        link.previous = last_;
        link.next = nullptr;
        if (last_)
            last_->next = &link;
        else
            first_ = &link;
        last_ = &link;
        ++size_;
    }
    void erase(WaitLink& link)
    {
        if (link.previous)
            link.previous->next = link.next;
        else
            first_ = link.next;
        if (link.next)
            link.next->previous = link.previous;
        else
            last_ = link.previous;
        link.previous = nullptr;
        link.next = nullptr;
        --size_;
    }
    WaitLink* first_ {};
    WaitLink* last_ {};
    std::size_t size_ {};
};

class WaitCompletionQueue {
public:
    [[nodiscard]] const WaitList& ready() const { return ready_; }
    [[nodiscard]] std::uint64_t generation() const { return generation_; }
    [[nodiscard]] std::uint64_t deadline_generation() const
    {
        return deadline_generation_;
    }
    [[nodiscard]] std::optional<std::uint64_t> next_deadline() const
    {
        return deadlines_.next_deadline();
    }
    [[nodiscard]] std::vector<WaitNode*> due(std::uint64_t now) const
    {
        return deadlines_.keys_due(now);
    }

    void consume(WaitNode& node)
    {
        assert(node.completion_queue_ == this);
        assert(node.result != WaitResult::None &&
               node.result != WaitResult::Waiting);
        ready_.erase(ready_.iterator_to(node));
        node.completion_queue_ = nullptr;
        node.kind = WaitKind::None;
        node.result = WaitResult::None;
        node.deadline.reset();
    }

private:
    friend class WaitQueue;
    DeadlineQueue<WaitNode*, std::uint64_t> deadlines_;
    WaitList ready_;
    std::uint64_t generation_ { };
    std::uint64_t deadline_generation_ { };
};

class WaitQueue {
public:
    // Wait records, queues and completions are accessed at the serial kernel boundary.
    void notify(WaitEvent event)
    {
        const auto found = events_.find(event);
        if (found == events_.end())
            return;
        std::vector<std::pair<WaitNode*, std::uint64_t>> targets;
        targets.reserve(found->second.size());
        for (auto& node : found->second)
            targets.emplace_back(&node, node.generation);
        for (const auto& [node, generation] : targets) {
            if (node->generation != generation || node->result != WaitResult::Waiting)
                continue;
            const auto watching = node->event == event ||
                std::any_of(node->links_.begin(), node->links_.end(),
                    [&](const auto& link) { return link->event == event; });
            if (watching) {
                assert(node->service);
                node->service(*node);
            }
        }
    }

    // sys_generic.c: selrecord links each selinfo into the thread's wait queue set.
    void watch(WaitNode& node, WaitEvent event)
    {
        assert(node.wait_queue_ == this && node.result == WaitResult::Waiting);
        if (event == node.event)
            return;
        for (const auto& link : node.links_) {
            if (link->event == event)
                return;
        }
        auto link = std::make_unique<WaitLink>(WaitLink { &node, event });
        events_[event].push_back(*link);
        node.links_.push_back(std::move(link));
    }

    void unwatch(WaitNode& node)
    {
        assert(node.wait_queue_ == this && node.result == WaitResult::Waiting);
        for (const auto& link : node.links_)
            unlink_event(*link);
        node.links_.clear();
    }

    void update_deadline(WaitNode& node, std::optional<std::uint64_t> deadline)
    {
        assert(node.wait_queue_ == this && node.result == WaitResult::Waiting);
        if (node.deadline == deadline)
            return;
        node.deadline = deadline;
        auto& completions = *node.completion_queue_;
        if (deadline)
            completions.deadlines_.upsert(&node, *deadline);
        else
            completions.deadlines_.erase(&node);
        ++completions.deadline_generation_;
    }

    void assert_wait(WaitNode& node, WaitCompletionQueue& completions,
        WaitKind kind, WaitEvent event,
        std::optional<std::uint64_t> deadline = std::nullopt)
    {
        assert(node.result == WaitResult::None && !node.list_);
        assert(kind != WaitKind::None && event.kind != WaitKind::None);
        ++node.generation;
        node.kind = kind;
        node.event = event;
        node.deadline = deadline;
        node.result = WaitResult::Waiting;
        node.value = 0;
        node.wait_queue_ = this;
        node.completion_queue_ = &completions;
        node.event_link_.event = event;
        events_[event].push_back(node.event_link_);
        if (deadline) {
            completions.deadlines_.upsert(&node, *deadline);
            ++completions.deadline_generation_;
        }
    }

    [[nodiscard]] WaitNode* first(WaitEvent event)
    {
        const auto found = events_.find(event);
        return found == events_.end() ? nullptr : &found->second.front();
    }

    [[nodiscard]] const WaitEventList* waiters(WaitEvent event) const
    {
        const auto found = events_.find(event);
        return found == events_.end() ? nullptr : &found->second;
    }

    // sched_prim.c: publish wait_result before making the thread runnable.
    void clear_wait(WaitNode& node, WaitResult result,
        std::uint32_t value = 0)
    {
        assert(node.wait_queue_ == this && node.result == WaitResult::Waiting);
        assert(result != WaitResult::None && result != WaitResult::Waiting);
        unlink(node);
        auto& completions = *node.completion_queue_;
        if (completions.deadlines_.erase(&node))
            ++completions.deadline_generation_;
        node.result = result;
        node.value = value;
        completions.ready_.push_back(node);
        ++completions.generation_;
    }

    [[nodiscard]] bool clear_wait(WaitNode& node, std::uint64_t generation,
        WaitResult result, std::uint32_t value = 0)
    {
        if (node.generation != generation || node.result != WaitResult::Waiting)
            return false;
        clear_wait(node, result, value);
        return true;
    }

    void cancel(WaitNode& node)
    {
        if (node.result == WaitResult::None)
            return;
        if (node.result == WaitResult::Waiting) {
            assert(node.wait_queue_ == this);
            unlink(node);
            if (node.completion_queue_->deadlines_.erase(&node))
                ++node.completion_queue_->deadline_generation_;
        } else {
            auto& ready = node.completion_queue_->ready_;
            ready.erase(ready.iterator_to(node));
        }
        node.kind = WaitKind::None;
        node.result = WaitResult::None;
        node.deadline.reset();
        node.completion_queue_ = nullptr;
    }

private:
    struct EventHash {
        std::size_t operator()(WaitEvent event) const noexcept
        {
            return std::hash<std::uint64_t> {}(event.object) ^
                (static_cast<std::size_t>(event.kind) * 0x9e3779b9U);
        }
    };

    void unlink(WaitNode& node)
    {
        unwatch(node);
        unlink_event(node.event_link_);
        node.wait_queue_ = nullptr;
    }

    void unlink_event(WaitLink& link)
    {
        const auto found = events_.find(link.event);
        assert(found != events_.end());
        auto& waiters = found->second;
        waiters.erase(link);
        if (waiters.empty())
            events_.erase(found);
    }

    std::unordered_map<WaitEvent, WaitEventList, EventHash> events_;
};

} // namespace ilemu
