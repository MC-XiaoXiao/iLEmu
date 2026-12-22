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
    static constexpr std::size_t bucket_count = 1024;
    struct DependencyMask {
        std::array<std::uint64_t, bucket_count / 64> words { };

        void merge(const DependencyMask& other) noexcept
        {
            for (std::size_t i = 0; i < words.size(); ++i)
                words[i] |= other.words[i];
        }
        void reset() noexcept { words.fill(0); }
        void set(std::size_t index) noexcept
        {
            words[index / 64] |= std::uint64_t { 1 } << (index % 64);
        }
        [[nodiscard]] bool test(std::size_t index) const noexcept
        {
            return (words[index / 64] & (std::uint64_t { 1 } << (index % 64))) != 0;
        }
        [[nodiscard]] bool none() const noexcept
        {
            return std::all_of(words.begin(), words.end(), [](auto word) { return word == 0; });
        }
        bool operator==(const DependencyMask&) const = default;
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
        for (std::size_t w = 0; w < mask.words.size(); ++w) {
            auto& old = task.mask.words[w];
            for (auto delta = old ^ mask.words[w]; delta; delta &= delta - 1U) {
                const auto bit = static_cast<std::size_t>(std::countr_zero(delta));
                const auto flag = std::uint64_t { 1 } << bit;
                auto& listeners = subscribers_[64 * w + bit];
                std::erase_if(listeners, [&](const auto& item) {
                    return item.expired() || (!item.owner_before(task.dirty) &&
                        !task.dirty.owner_before(item));
                });
                if (mask.words[w] & flag)
                    listeners.emplace_back(task.dirty);
                old ^= flag;
            }
        }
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

    [[nodiscard]] std::uint64_t snapshot(std::uint32_t object) const
    {
        return std::max(topology_.load(std::memory_order_acquire),
            objects_[bucket(object)].load(std::memory_order_acquire));
    }

    [[nodiscard]] std::uint64_t latest(const DependencyMask& mask) const noexcept
    {
        auto latest = topology_.load(std::memory_order_acquire);
        for (std::size_t w = 0; w < mask.words.size(); ++w) {
            for (auto bits = mask.words[w]; bits; bits &= bits - 1U) {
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
        for (std::uint64_t offset = 1; offset <= distance; ++offset) {
            const auto sequence = observed + offset;
            const auto record = changes_[sequence % journal_size].load(std::memory_order_acquire);
            if ((record & ~std::uint64_t { bucket_count - 1 }) !=
                    (sequence << bucket_bits))
                return false;
            const auto changed = static_cast<std::uint16_t>(record & (bucket_count - 1));
            bool seen = false;
            for (std::size_t i = 0; i < count; ++i)
                seen |= buckets[i] == changed;
            if (!seen) {
                if (count == buckets.size())
                    return false;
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
        if (dependencies.none())
            return false;
        const auto distance = current - observed;
        if (distance > std::min(journal_size, maximum_changes))
            return true;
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
    static constexpr unsigned bucket_bits = 10;
    static constexpr std::size_t journal_size = 256;

    [[nodiscard]] static constexpr std::size_t bucket(std::uint32_t object)
    {
        // Object identifiers normally advance by 0x100. Fold the upper bits
        // as well as the low byte to avoid concentrating aligned identifiers.
        return (object ^ (object >> 8U) ^ (object >> 18U)) & (bucket_count - 1U);
    }

    std::array<std::vector<std::weak_ptr<DirtyStamp>>, bucket_count>
        subscribers_;
    std::atomic_uint64_t global_ { 1 };
    std::atomic_uint64_t completed_global_ { 1 };
    std::atomic_uint64_t topology_ { 1 };
    std::array<std::atomic_uint64_t, bucket_count> objects_ { };
    std::array<std::atomic_uint64_t, journal_size> changes_ { };
};

} // namespace ilemu::xnu::ipc
