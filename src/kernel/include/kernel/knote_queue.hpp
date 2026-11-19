// SPDX-License-Identifier: MPL-2.0
#pragma once
#include "foundation/deadline_queue.hpp"
#include "foundation/io_event.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include <functional>
#include <list>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace ilemu {
struct KnoteKey {
    std::uint64_t ident;
    std::int16_t filter;
    bool specific;
    std::uint64_t udata;
    auto operator<=>(const KnoteKey&) const = default;
};
struct KnoteKeyHash {
    std::size_t operator()(const KnoteKey& key) const
    {
        auto hash = std::hash<std::uint64_t>{}(key.ident);
        hash ^= std::hash<std::uint64_t>{}(key.udata) + (hash << 6U) + (hash >> 2U);
        return hash ^ (static_cast<std::size_t>(static_cast<std::uint16_t>(key.filter)) << 1U) ^ key.specific;
    }
};
struct DescriptorKnote {
    std::uint32_t pid;
    std::uint32_t fd;
    std::uint32_t queue_fd;
    std::function<void()> detach;
};

// kern_event.c: kn_hash resolves registrations; KNOTE activates only linked notes.
template<class Registration> class KnoteQueue {
    using List = std::list<Registration>;
public:
    using iterator = typename List::iterator;
    static KnoteKey key(const Registration& note)
    {
        const auto specific = (note.flags & darwin::kqueue::event_udata_specific) != 0;
        return {note.ident, note.filter, specific, specific ? note.user_data : 0U};
    }
    struct Links {
        std::vector<std::shared_ptr<void>> subscriptions;
        std::shared_ptr<DescriptorKnote> descriptor;
    };
private:
    struct State {
        List notes;
        std::unordered_map<KnoteKey, iterator, KnoteKeyHash> index;
        std::unordered_map<KnoteKey, Links, KnoteKeyHash> links;
        DeadlineQueue<KnoteKey, std::uint64_t> timers;
        std::unordered_map<std::uint32_t, DeadlineQueue<KnoteKey, std::uint64_t>> bucket_timers;
        std::unordered_map<KnoteKey, std::uint32_t, KnoteKeyHash> timer_buckets;
        std::mutex mutex;
        std::list<KnoteKey> active;
        std::unordered_map<KnoteKey, typename std::list<KnoteKey>::iterator, KnoteKeyHash> posted;
        IoEventSource events;
        void unschedule(KnoteKey key)
        {
            timers.erase(key);
            if (const auto found = timer_buckets.find(key); found != timer_buckets.end()) {
                auto bucket = bucket_timers.find(found->second);
                assert(bucket != bucket_timers.end());
                bucket->second.erase(key);
                if (bucket->second.size() == 0U)
                    bucket_timers.erase(bucket);
                timer_buckets.erase(found);
            }
        }
        bool activate(KnoteKey key)
        {
            std::lock_guard lock {mutex};
            if (!posted.contains(key)) {
                active.push_back(key);
                posted.emplace(key, std::prev(active.end()));
                return true;
            }
            return false;
        }
        void erase(KnoteKey key)
        {
            const auto found = index.find(key);
            if (found == index.end())
                return;
            unschedule(key);
            links.erase(key);
            {
                std::lock_guard lock {mutex};
                if (const auto queued = posted.find(key); queued != posted.end()) {
                    active.erase(queued->second);
                    posted.erase(queued);
                }
            }
            notes.erase(found->second);
            index.erase(found);
            events.signal();
        }
    };
public:
    iterator begin() { return state_->notes.begin(); }
    iterator end() { return state_->notes.end(); }
    auto begin() const { return state_->notes.cbegin(); }
    auto end() const { return state_->notes.cend(); }
    bool empty() const { return state_->notes.empty(); }
    std::size_t size() const { return state_->notes.size(); }
    iterator find(KnoteKey key)
    {
        const auto found = state_->index.find(key);
        return found == state_->index.end() ? end() : found->second;
    }
    void push_back(const Registration& note)
    {
        state_->notes.push_back(note);
        const auto inserted = state_->index.emplace(key(note), std::prev(end())).second;
        assert(inserted);
        (void)inserted;
    }
    iterator erase(iterator note)
    {
        const auto next = std::next(note);
        state_->erase(key(*note));
        return next;
    }
    void activate(const Registration& note) { state_->activate(key(note)); }
    std::function<void()> activator(const Registration& note) const
    {
        return [weak = std::weak_ptr<State>{state_}, key = key(note)] {
            if (const auto state = weak.lock()) {
                if (state->activate(key))
                    state->events.signal();
            }
        };
    }
    std::function<void()> detacher(const Registration& note) const
    {
        return [weak = std::weak_ptr<State>{state_}, key = key(note)] {
            if (const auto state = weak.lock())
                state->erase(key);
        };
    }
    Links& links(const Registration& note) { return state_->links[key(note)]; }
    void schedule(const Registration& note, std::optional<std::uint64_t> deadline)
    {
        const auto note_key = key(note);
        const auto bucket = darwin::kqueue::workqueue_qos_bucket(note.qos);
        const auto previous_bucket = state_->timer_buckets.find(note_key);
        if (!deadline || (previous_bucket != state_->timer_buckets.end() &&
                previous_bucket->second != bucket))
            state_->unschedule(note_key);
        if (deadline) {
            state_->timers.upsert(note_key, *deadline);
            state_->bucket_timers[bucket].upsert(note_key, *deadline);
            state_->timer_buckets.insert_or_assign(note_key, bucket);
        }
    }
    void deactivate(KnoteKey key)
    {
        std::lock_guard lock {state_->mutex};
        const auto found = state_->posted.find(key);
        if (found != state_->posted.end()) {
            state_->active.erase(found->second);
            state_->posted.erase(found);
        }
    }
    std::vector<KnoteKey> take_active(std::uint64_t now)
    {
        for (const auto key : state_->timers.keys_due(now)) {
            state_->unschedule(key);
            state_->activate(key);
        }
        std::lock_guard lock {state_->mutex};
        return {state_->active.begin(), state_->active.end()};
    }
    std::optional<std::uint64_t> next_deadline() const { return state_->timers.next_deadline(); }
    template<class EligibleBucket>
    std::optional<std::uint64_t> next_deadline(EligibleBucket eligible) const
    {
        // Servicer occupancy changes independently of knote registration.
        // Consult one indexed minimum per QoS bucket, never all knotes.
        std::optional<std::uint64_t> deadline;
        for (const auto& [bucket, timers] : state_->bucket_timers) {
            if (!eligible(bucket))
                continue;
            const auto candidate = timers.next_deadline();
            if (candidate && (!deadline || *candidate < *deadline))
                deadline = candidate;
        }
        return deadline;
    }
    const IoEventSource& events() const { return state_->events; }
private:
    std::shared_ptr<State> state_ {std::make_shared<State>()};
};
} // namespace ilemu
