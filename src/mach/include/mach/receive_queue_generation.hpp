// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace ilemu::xnu::ipc {

// Conservative empty-receive invalidation without a per-poll object lookup.
// Writers hold the IPC lock; readers can check snapshots without that lock.
// Hash collisions only cause extra polling. Rights and topology changes
// invalidate every bucket so a cached empty receive cannot hide invalid rights.
class ReceiveQueueGeneration {
public:
    static constexpr std::size_t bucket_count = 4096;
    struct DependencyMask {
        std::uint64_t summary { 0 };
        DependencyMask() noexcept { }
        DependencyMask(const DependencyMask& other) noexcept { *this = other; }
        DependencyMask& operator=(const DependencyMask& other) noexcept
        {
            summary = other.summary;
            for (auto bits = summary; bits; bits &= bits - 1) {
                const auto w = static_cast<std::size_t>(std::countr_zero(bits));
                words[w] = other.words[w];
            }
            return *this;
        }
        [[nodiscard]] std::uint64_t word(std::size_t w) const noexcept
        {
            return (summary >> w) & 1U ? words[w] : 0;
        }
        void merge(const DependencyMask& other) noexcept
        {
            for (auto bits = other.summary; bits; bits &= bits - 1) {
                const auto w = static_cast<std::size_t>(std::countr_zero(bits));
                words[w] = word(w) | other.words[w];
            }
            summary |= other.summary;
        }
        void reset() noexcept { summary = 0; }
        void set(std::size_t index) noexcept
        {
            const auto w = index / 64;
            words[w] = word(w) | (std::uint64_t { 1 } << (index % 64));
            summary |= std::uint64_t { 1 } << w;
        }
        void clear(std::size_t index) noexcept
        {
            const auto w = index / 64;
            if (word(w) && !(words[w] &= ~(std::uint64_t { 1 } << (index % 64))))
                summary &= ~(std::uint64_t { 1 } << w);
        }
        [[nodiscard]] bool test(std::size_t index) const noexcept
        {
            return (word(index / 64) & (std::uint64_t { 1 } << (index % 64))) != 0;
        }
        [[nodiscard]] bool none() const noexcept { return summary == 0; }
        bool operator==(const DependencyMask& other) const noexcept
        {
            if (summary != other.summary)
                return false;
            for (auto bits = summary; bits; bits &= bits - 1) {
                const auto w = static_cast<std::size_t>(std::countr_zero(bits));
                if (words[w] != other.words[w])
                    return false;
            }
            return true;
        }
    private:
        std::array<std::uint64_t, bucket_count / 64> words;
    };

    // Called under the IPC writer lock. Implementations only signal atomics
    // and must not refer back to the subscribing kernel or take locks.
    struct Notifier {
        virtual ~Notifier() = default;
        virtual void notify() noexcept = 0;
    };
    // A bucket pins just the publication cell, never the subscription or
    // its reverse pages. Checking the weak owner's expiry needs no promotion.
    // A concurrent retirement can at most post a late, lifetime-safe signal.
    struct DirtyStamp;
    struct Publication {
        std::weak_ptr<DirtyStamp> owner;
        std::atomic_uint64_t generation { };
        std::shared_ptr<Notifier> notifier;

        void reset(std::uint64_t stamp) noexcept
        {
            generation.store(stamp, std::memory_order_release);
        }
    };
    struct DirtyStamp {
        std::shared_ptr<Publication> publication { std::make_shared<Publication>() };

        // Writer-only reverse indices follow the stamp across subscription
        // moves. A sole listener occupies slot zero, requiring no page.
        using Positions = std::array<std::size_t, 64>;
        std::array<std::unique_ptr<Positions>, bucket_count / 64> positions;
        std::size_t position(std::size_t index) const noexcept
        {
            const auto& page = positions[index / 64];
            return page ? (*page)[index % 64] : 0;
        }
        void set_position(std::size_t index, std::size_t slot)
        {
            auto& page = positions[index / 64];
            if (!page && slot)
                page = std::make_unique<Positions>();
            if (page)
                (*page)[index % 64] = slot;
        }
    };
    struct Subscription {
        DependencyMask mask;
        std::shared_ptr<DirtyStamp> dirty;
        const ReceiveQueueGeneration* source { };
        std::uint64_t source_id { };

        Subscription() = default;
        Subscription(const Subscription&) = delete;
        Subscription& operator=(const Subscription&) = delete;
        Subscription(Subscription&&) noexcept = default;
        Subscription& operator=(Subscription&&) noexcept = default;

        void set_notifier(const std::shared_ptr<Notifier>& notifier)
        {
            if (!dirty) {
                // A moved-from subscription no longer owns its old mask.
                dirty = std::make_shared<DirtyStamp>();
                source = nullptr;
                source_id = 0;
                mask.reset();
            }
            dirty->publication->notifier = notifier;
        }
    };

    [[nodiscard]] bool matches(const Subscription& task) const noexcept
    {
        return task.source == this && task.source_id == instance_id_ && task.dirty != nullptr;
    }

    [[nodiscard]] bool subscribed(const Subscription& task, const DependencyMask& mask) const noexcept
    {
        return matches(task) && (&task.mask == &mask || task.mask == mask);
    }

    void update_subscription(Subscription& task, const DependencyMask& mask)
    {
        const auto stamp = snapshot();
        if (subscribed(task, mask)) {
            task.dirty->publication->reset(stamp);
            return;
        }
        update_subscription(task, mask, stamp);
    }

    // Writers can supply the bucket watermark sampled under the same lock.
    // The caller already checked for an unchanged mask before taking it.
    void update_subscription(Subscription& task, const DependencyMask& mask, std::uint64_t stamp)
    {
        if (matches(task))
            apply_mask(task, mask, stamp);
        else
            bind_subscription(task, mask, stamp);
    }

    void subscribe(Subscription& task, const DependencyMask& mask)
    {
        update_subscription(task, mask);
    }

    [[nodiscard]] bool topology_changed_since(std::uint64_t observed) const noexcept
    {
        return topology_.load(std::memory_order_acquire) > observed;
    }

    [[nodiscard]] bool dirty_since(const Subscription& task,
        std::uint64_t observed) const
    {
        return !matches(task) ||
            topology_.load(std::memory_order_acquire) > observed ||
            task.dirty->publication->generation.load(std::memory_order_acquire) > observed;
    }

    void note_enqueue(std::uint32_t object)
    {
        const auto next = global_.load(std::memory_order_relaxed) + 1U;
        const auto changed_bucket = bucket(object);
        // One atomic record includes sequence identity and bucket. A reader
        // racing ring overwrite rejects the record rather than missing a wake.
        changes_[next % journal_size].store(
            (next << bucket_bits) | changed_bucket, std::memory_order_release);
        objects_[changed_bucket].store(next, std::memory_order_release);
        // Inner caches must see the stamp before acknowledging the global
        // generation. A scheduler consuming a dirty bit must see both.
        auto& listeners = subscribers_[changed_bucket];
        for (std::size_t i = 0; i < listeners.size();) {
            const auto& cell = listeners[i];
            if (!cell->owner.expired()) {
                cell->generation.store(next, std::memory_order_release);
                ++i;
            } else {
                remove_listener(changed_bucket, i);
            }
        }
        global_.store(next, std::memory_order_release);
        for (const auto& listener : listeners) {
            if (const auto& notifier = listener->notifier)
                notifier->notify();
        }
        completed_global_.store(next, std::memory_order_release);
    }

    void note_topology_change()
    {
        const auto next = global_.load(std::memory_order_relaxed) + 1U;
        topology_.store(next, std::memory_order_release);
        global_.store(next, std::memory_order_release);
        completed_global_.store(next, std::memory_order_release);
    }

    // Writers serialize under the IPC lock. Acquire before draining dirty
    // words so the sampled generation covers every subscriber notification.
    [[nodiscard]] bool notification_complete_for(std::uint64_t sampled) const noexcept
    {
        return completed_global_.load(std::memory_order_acquire) >= sampled;
    }

    [[nodiscard]] std::uint64_t snapshot() const
    {
        return global_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::uint64_t topology_snapshot() const noexcept
    {
        return topology_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::uint64_t snapshot_with_topology(
        std::uint32_t object, std::uint64_t topology) const noexcept
    {
        return bucket_snapshot(bucket(object), topology);
    }

    [[nodiscard]] std::uint64_t bucket_snapshot(
        std::size_t index, std::uint64_t topology) const noexcept
    {
        const auto stamp = objects_[index].load(std::memory_order_acquire);
        return stamp > topology ? stamp : topology;
    }

    // A cached negative stamp is max(topology, bucket). Once topology
    // exceeds the observation there is no reason to touch the bucket.
    [[nodiscard]] bool bucket_current(std::size_t index, std::uint64_t topology,
        std::uint64_t observed) const noexcept
    {
        return observed >= topology && bucket_snapshot(index, topology) == observed;
    }

    [[nodiscard]] std::uint64_t snapshot(std::uint32_t object) const
    {
        return bucket_snapshot(bucket(object), topology_snapshot());
    }

    [[nodiscard]] std::uint64_t latest(const DependencyMask& mask) const noexcept
    {
        auto latest = topology_.load(std::memory_order_acquire);
        for (auto active = mask.summary; active; active &= active - 1) {
            const auto w = static_cast<std::size_t>(std::countr_zero(active));
            for (auto bits = mask.word(w); bits; bits &= bits - 1U) {
                const auto i = w * 64 + static_cast<std::size_t>(std::countr_zero(bits));
                latest = std::max(latest, objects_[i].load(std::memory_order_acquire));
            }
        }
        return latest;
    }

    [[nodiscard]] bool collect_changed_buckets_since(
        std::uint64_t observed, std::array<std::uint16_t, 256>& buckets,
        std::size_t& count) const noexcept
    {
        count = 0;
        return visit_changed_buckets(observed, snapshot(), [&](std::uint16_t bucket) {
            if (count == buckets.size())
                return false;
            buckets[count++] = bucket;
            return true;
        });
    }

    // The visitor only gathers candidate indices. A failed traversal must
    // discard the entire list, including any prefix delivered to the visitor.
    template<class Visitor>
    [[nodiscard]] bool visit_changed_buckets(std::uint64_t observed,
        std::uint64_t sampled, Visitor&& visit) const noexcept
    {
        if (sampled == observed)
            return true;
        const auto distance = sampled - observed;
        if (sampled < observed || distance > journal_size || topology_changed_since(observed))
            return false;
        DependencyMask seen;
        for (std::uint64_t offset = 1; offset <= distance; ++offset) {
            const auto sequence = observed + offset;
            const auto record = changes_[sequence % journal_size].load(std::memory_order_acquire);
            if ((record & ~std::uint64_t { bucket_count - 1 }) !=
                    (sequence << bucket_bits))
                return false;
            const auto changed = static_cast<std::uint16_t>(record & (bucket_count - 1));
            if (!seen.test(changed)) {
                seen.set(changed);
                if (!visit(changed))
                    return false;
            }
        }
        return true;
    }

    static void add_dependency(DependencyMask& mask, std::uint32_t object)
    {
        mask.set(bucket(object));
    }

    // A bounded journal lets a group of negative observations reject unrelated
    // IPC without walking every knote. Overflow, topology changes and a racing
    // overwrite all conservatively request the existing per-object probe.
    [[nodiscard]] bool changed_since(std::uint64_t observed,
        const DependencyMask& dependencies, std::size_t maximum_changes) const
    {
        const auto current = snapshot();
        if (current == observed)
            return false;
        if (current < observed ||
            topology_.load(std::memory_order_acquire) > observed)
            return true;
        const auto distance = current - observed;
        if (distance > std::min(journal_size, maximum_changes))
            return !dependencies.none();
        constexpr auto bucket_mask = bucket_count - 1U;
        for (std::uint64_t offset = 1; offset <= distance; ++offset) {
            const auto sequence = observed + offset;
            const auto record = changes_[sequence % journal_size].load(
                std::memory_order_acquire);
            if ((record & ~std::uint64_t { bucket_mask }) !=
                    (sequence << bucket_bits) ||
                dependencies.test(record & bucket_mask))
                return true;
        }
        return false;
    }

private:
    static constexpr unsigned bucket_bits = 12;
    static_assert(bucket_count == (1U << bucket_bits));
    static constexpr std::size_t journal_size = 256;

public:
    [[nodiscard]] static constexpr std::size_t bucket(std::uint32_t object)
    {
        return (object * 0x9e3779b1U) >> (32U - bucket_bits);
    }

private:
    // A new IPC space needs a fresh weak identity. Copy only on this path:
    // the requested mask may alias task.mask, including after a move.
    void bind_subscription(Subscription& task, DependencyMask mask, std::uint64_t stamp)
    {
        if (!task.dirty || task.source) {
            auto fresh = std::make_shared<DirtyStamp>();
            if (task.dirty)
                fresh->publication->notifier = task.dirty->publication->notifier;
            task.dirty = std::move(fresh);
        }
        task.dirty->publication->owner = task.dirty;
        task.mask.reset();
        task.source = this;
        task.source_id = instance_id_;
        apply_mask(task, mask, stamp);
    }

    void apply_mask(Subscription& task, const DependencyMask& mask, std::uint64_t stamp)
    {
        task.dirty->publication->reset(stamp);
        for (auto active = mask.summary | task.mask.summary; active; active &= active - 1) {
            const auto w = static_cast<std::size_t>(std::countr_zero(active));
            const auto old = task.mask.word(w);
            const auto desired = mask.word(w);
            if (old == desired)
                continue;
            for (auto removed = old & ~desired; removed; removed &= removed - 1U) {
                const auto index = 64 * w + static_cast<std::size_t>(std::countr_zero(removed));
                remove_listener(index, task.dirty->position(index));
                task.mask.clear(index);
            }
            for (auto added = desired & ~old; added; added &= added - 1U)
                add_listener(task, 64 * w + static_cast<std::size_t>(std::countr_zero(added)));
        }
    }

    void add_listener(Subscription& task, std::size_t index)
    {
        auto& listeners = subscribers_[index];
        if (listeners.size() >= 16 && listeners.size() == listeners.capacity()) {
            // Bound expired entries even for buckets never enqueued.
            for (auto i = listeners.size(); i-- > 0;)
                if (listeners[i]->owner.expired())
                    remove_listener(index, i);
        }
        task.dirty->set_position(index, listeners.size());
        listeners.push_back(task.dirty->publication);
        // Each set bit owns exactly one slot, even if a later allocation fails.
        task.mask.set(index);
    }

    void remove_listener(std::size_t index, std::size_t slot)
    {
        auto& listeners = subscribers_[index];
        if (slot != listeners.size() - 1) {
            listeners[slot] = std::move(listeners.back());
            // The old tail had a nonzero index, so its page already exists.
            if (const auto moved = listeners[slot]->owner.lock())
                moved->set_position(index, slot);
        }
        listeners.pop_back();
    }

    static inline std::atomic_uint64_t next_instance_id_ { 1 };
    std::uint64_t instance_id_ { next_instance_id_.fetch_add(1U, std::memory_order_relaxed) };
    std::array<std::vector<std::shared_ptr<Publication>>, bucket_count> subscribers_;
    std::atomic_uint64_t global_ { 1 };
    std::atomic_uint64_t completed_global_ { 1 };
    std::atomic_uint64_t topology_ { 1 };
    std::array<std::atomic_uint64_t, bucket_count> objects_ { };
    std::array<std::atomic_uint64_t, journal_size> changes_ { };
};

} // namespace ilemu::xnu::ipc
