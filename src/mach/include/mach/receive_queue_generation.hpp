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
    struct DirtyStamp {
        std::atomic_uint64_t generation { };
        std::shared_ptr<Notifier> notifier;
    };
    struct Subscription {
        DependencyMask mask;
        std::shared_ptr<DirtyStamp> dirty;
        const ReceiveQueueGeneration* source { };

        Subscription() = default;
        Subscription(const Subscription&) = delete;
        Subscription& operator=(const Subscription&) = delete;
        Subscription(Subscription&&) noexcept = default;
        Subscription& operator=(Subscription&&) noexcept = default;

        void set_notifier(const std::shared_ptr<Notifier>& notifier)
        {
            if (!dirty)
                dirty = std::make_shared<DirtyStamp>();
            dirty->notifier = notifier;
        }
    };

    void update_subscription(Subscription& task, const DependencyMask& mask)
    {
        // Changing IPC spaces retires the old weak identity. A notifier can
        // also be installed before the first observation is published.
        if (task.source != this || !task.dirty) {
            if (!task.dirty || task.source) {
                auto fresh = std::make_shared<DirtyStamp>();
                if (task.dirty)
                    fresh->notifier = task.dirty->notifier;
                task.dirty = std::move(fresh);
            }
            task.mask.reset();
            task.source = this;
        }
        // Cover any enqueue between the earlier probe and registration.
        task.dirty->generation.store(snapshot(), std::memory_order_release);
        for (auto active = mask.summary | task.mask.summary; active; active &= active - 1) {
            const auto w = static_cast<std::size_t>(std::countr_zero(active));
            const auto old = task.mask.word(w);
            for (auto delta = old ^ mask.word(w); delta; delta &= delta - 1U) {
                const auto bit = static_cast<std::size_t>(std::countr_zero(delta));
                const auto flag = std::uint64_t { 1 } << bit;
                auto& listeners = subscribers_[64 * w + bit];
                std::erase_if(listeners, [&](const auto& item) {
                    return item.expired() || (!item.owner_before(task.dirty) &&
                        !task.dirty.owner_before(item));
                });
                if (mask.word(w) & flag)
                    listeners.emplace_back(task.dirty);
            }
        }
        task.mask = mask;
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
        return task.source != this || !task.dirty ||
            topology_.load(std::memory_order_acquire) > observed ||
            task.dirty->generation.load(std::memory_order_acquire) > observed;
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
        std::erase_if(listeners, [next](const auto& listener) {
            const auto dirty = listener.lock();
            if (!dirty)
                return true;
            dirty->generation.store(next, std::memory_order_release);
            return false;
        });
        global_.store(next, std::memory_order_release);
        for (const auto& listener : listeners) {
            if (const auto dirty = listener.lock(); dirty && dirty->notifier)
                dirty->notifier->notify();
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
        return std::max(topology,
            objects_[bucket(object)].load(std::memory_order_acquire));
    }

    [[nodiscard]] std::uint64_t snapshot(std::uint32_t object) const
    {
        return std::max(topology_.load(std::memory_order_acquire),
            objects_[bucket(object)].load(std::memory_order_acquire));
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
        const auto current = snapshot();
        if (current == observed)
            return true;
        if (current < observed || topology_.load(std::memory_order_acquire) > observed)
            return false;
        const auto distance = current - observed;
        if (distance > std::min(journal_size, buckets.size()))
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
                buckets[count++] = changed;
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
    std::array<std::vector<std::weak_ptr<DirtyStamp>>, bucket_count>
        subscribers_;
    std::atomic_uint64_t global_ { 1 };
    std::atomic_uint64_t completed_global_ { 1 };
    std::atomic_uint64_t topology_ { 1 };
    std::array<std::atomic_uint64_t, bucket_count> objects_ { };
    std::array<std::atomic_uint64_t, journal_size> changes_ { };
};

} // namespace ilemu::xnu::ipc
