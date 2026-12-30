// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "mach/receive_queue_generation.hpp"
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>

namespace ilemu {

// Socket teardown, VFS publication and subscription changes have different
// outer locks. Serialize writers here, with no callbacks except atomic signals.
// Readers use the same lock-free stamps as Mach receives.
class IoObjectGeneration {
    using Source = xnu::ipc::ReceiveQueueGeneration;
public:
    using Mask = Source::DependencyMask;
    using Subscription = Source::Subscription;
    static void add_dependency(Mask& mask, std::uint32_t id)
    {
        Source::add_dependency(mask, id);
    }
    void note_enqueue(std::uint32_t id)
    {
        std::lock_guard lock { writers_ };
        source_.note_enqueue(id);
    }
    void subscribe(Subscription& task, const Mask& mask)
    {
        if (source_.subscribed(task, mask))
            return;
        std::lock_guard lock { writers_ };
        // Include a transition racing first registration, but do not count
        // unrelated writes between the negative observation and this lock.
        source_.update_subscription(task, mask, latest(mask));
    }
    [[nodiscard]] bool dirty_since(const Subscription& task, std::uint64_t observed) const
    {
        return !task.mask.none() && source_.dirty_since(task, observed);
    }
    [[nodiscard]] std::uint64_t snapshot() const { return source_.snapshot(); }
    [[nodiscard]] std::uint64_t latest(const Mask& mask) const
    {
        // I/O only publishes per-object enqueues, never Mach topology changes.
        return mask.none() ? 0 : source_.latest(mask);
    }

private:
    std::mutex writers_;
    Source source_;
};

// One serial scheduler publishes negative observations. Any producer may
// invalidate one, including while the scheduler is assembling the snapshot.
class EventPollGate {
public:
    enum Interest : std::uint8_t {
        Io = 1, Hid = 2, File = 4, Vnode = 8, Process = 16, Fsevents = 32,
        Graphics = 64, Mach = 128,
        SharedIo = Io | Vnode | Process | Fsevents,
        All = SharedIo | Hid | File | Graphics | Mach
    };
    static constexpr auto never = std::numeric_limits<std::uint64_t>::max();
    static constexpr auto no_probe = std::numeric_limits<std::int64_t>::max();

    // The session drains these words once per pass. Producers retain only
    // the signal, so a late IPC notification cannot access a retired Runtime.
    struct DirtySet {
        static constexpr std::size_t capacity = 256;
        using Mask = std::array<std::uint64_t, capacity / 64>;
        std::array<std::atomic_uint64_t, capacity / 64> words { };
        std::atomic_bool waits_pending { };
        std::atomic_bool exits_pending { };
        std::atomic_bool policy_changed { };
        std::atomic_size_t interactive_callbacks { };
        std::atomic_uint64_t page_completions { };

        // Installed before any signal is shared. Only the serial owner arms
        // this after polling, then checks the words again before wait_any().
        std::function<void()> wake;
        std::atomic_bool waiting {};
        void publish(std::size_t index) noexcept
        {
            const auto bit = std::uint64_t { 1 } << (index % 64);
            auto& word = words[index / 64];
            if (word.fetch_or(bit, std::memory_order_seq_cst) & bit)
                return;
            // Pair with the owner's SC arm and final word check. Only one
            // producer claims the wake, even when several slots turn dirty.
            if (waiting.load(std::memory_order_seq_cst) &&
                waiting.exchange(false, std::memory_order_seq_cst) && wake)
                wake();
        }
    };
    struct Signal final : xnu::ipc::ReceiveQueueGeneration::Notifier {
        explicit Signal(const std::shared_ptr<DirtySet>& set) : dirty { set } { }

        void notify() noexcept override
        {
            // Publish before validating the slot. A subsequent reindex
            // acquires the bit and moves it, or this producer retries at the
            // new position. A late old-slot bit is merely an extra visit.
            auto index = slot.load(std::memory_order_relaxed);
            for (;;) {
                if (index < DirtySet::capacity)
                    dirty->publish(index);
                const auto current = slot.fetch_add(0, std::memory_order_release);
                if (current == index)
                    return;
                index = current;
            }
        }

        std::shared_ptr<DirtySet> dirty;
        std::atomic_size_t slot { DirtySet::capacity };
    };

    [[nodiscard]] bool attached() const noexcept { return bool(signal_); }
    [[nodiscard]] const std::shared_ptr<Signal>& signal() const noexcept { return signal_; }
    void attach(const std::shared_ptr<Signal>& signal) noexcept { signal_ = signal; }
    void reindex(std::size_t slot) noexcept
    {
        if (!signal_)
            return;
        const auto old = signal_->slot.exchange(slot, std::memory_order_acq_rel);
        if (old == slot || old >= DirtySet::capacity)
            return;
        const auto bit = std::uint64_t { 1 } << (old % 64);
        auto& words = signal_->dirty->words;
        if ((words[old / 64].fetch_and(~bit, std::memory_order_acq_rel) & bit) &&
            slot < DirtySet::capacity)
            words[slot / 64].fetch_or(std::uint64_t { 1 } << (slot % 64), std::memory_order_release);
    }
    [[nodiscard]] std::size_t slot() const noexcept
    {
        return signal_ ? signal_->slot.load(std::memory_order_relaxed) : DirtySet::capacity;
    }
    void note_wait() noexcept
    {
        if (signal_)
            signal_->dirty->waits_pending.store(true, std::memory_order_release);
    }

    struct Epoch {
        std::uint64_t io, hid, receivers, file;
        std::uint64_t vnode { }, process { }, fsevents { }, graphics { };
        bool operator==(const Epoch&) const = default;
    };

    static std::int64_t host_ns(std::chrono::steady_clock::time_point time) noexcept
    {
        return time == std::chrono::steady_clock::time_point::max() ? no_probe :
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                time.time_since_epoch()).count();
    }

    void invalidate() noexcept
    {
        // Defeat the publisher's CAS before restoring interest. Otherwise a
        // publisher could narrow the mask between the two invalidation stores.
        poll_after_.store(0, std::memory_order_release);
        poll_shared_interest_.store(All, std::memory_order_release);
        if (signal_)
            signal_->notify();
    }

    // The exchange also observes invalidation of the previous publication.
    bool begin() noexcept
    {
        return poll_after_.exchange(never, std::memory_order_acq_rel) == 0 ||
            poll_host_after_ns_.load(std::memory_order_relaxed) <= 0;
    }

    void publish(std::uint64_t guest, std::int64_t host, std::uint8_t interest) noexcept
    {
        if (guest == 0 && signal_) {
            invalidate();
            return;
        }
        poll_host_after_ns_.store(host, std::memory_order_relaxed);
        poll_shared_interest_.store(interest, std::memory_order_release);
        auto expected = never;
        // A racing invalidate wins even when it preceded the interest store.
        if (!poll_after_.compare_exchange_strong(expected, guest, std::memory_order_release))
            poll_shared_interest_.store(All, std::memory_order_release);
    }

    [[nodiscard]] std::chrono::steady_clock::time_point host_deadline() const noexcept
    {
        using Clock = std::chrono::steady_clock;
        const auto ns = poll_host_after_ns_.load(std::memory_order_acquire);
        return ns == no_probe ? Clock::time_point::max() : Clock::time_point {
            std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds { ns }) };
    }

    [[nodiscard]] std::uint64_t guest_deadline() const noexcept
    {
        return poll_after_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool armed() const noexcept
    {
        const auto guest = poll_after_.load(std::memory_order_acquire);
        return guest != 0 && (guest != never ||
            poll_host_after_ns_.load(std::memory_order_relaxed) != no_probe);
    }

    [[nodiscard]] bool due(std::uint64_t guest, std::int64_t host) const noexcept
    {
        return poll_after_.load(std::memory_order_acquire) <= guest ||
            poll_host_after_ns_.load(std::memory_order_relaxed) <= host;
    }

    [[nodiscard]] bool interested(Interest interest) const noexcept
    {
        return (poll_shared_interest_.load(std::memory_order_acquire) & interest) != 0;
    }

private:
    static_assert(std::atomic_uint8_t::is_always_lock_free);
    std::shared_ptr<Signal> signal_;
    std::atomic_uint64_t poll_after_ { 0 };
    std::atomic_int64_t poll_host_after_ns_ { no_probe };
    std::atomic_uint8_t poll_shared_interest_ { All };
};

} // namespace ilemu
