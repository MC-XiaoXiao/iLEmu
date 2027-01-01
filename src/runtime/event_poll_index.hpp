// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "kernel/event_poll_gate.hpp"
#include "foundation/event_delivery.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace ilemu::runtime_detail {

// Serial scheduler index. Only DirtySet is shared with producers. Keep
// runtime order, including when a dirty task and an expired timer coincide.
class EventPollIndex {
    using DirtySet = EventPollGate::DirtySet;
    using Mask = DirtySet::Mask;

    static constexpr std::size_t active_words(std::size_t count)
    {
        return (std::min(count, DirtySet::capacity) + 63) / 64;
    }

    static void set(Mask& mask, std::size_t slot, bool enabled)
    {
        const auto bit = std::uint64_t { 1 } << (slot % 64);
        auto& word = mask[slot / 64];
        word = enabled ? word | bit : word & ~bit;
    }

    static std::uint64_t claim(DirtySet& dirty, std::size_t w)
    {
        // A producer racing a clean load leaves its publication for the
        // next pass. Only a nonempty word needs an ownership transfer.
        auto& word = dirty.words[w];
        return word.load(std::memory_order_acquire)
            ? word.exchange(0, std::memory_order_acq_rel) : 0;
    }

public:
    struct Selections {
        std::uint64_t full { }, dirty { }, epoch { }, deadline { }, self_rearm { };
    } selections;
    struct RearmReasons {
        std::uint64_t repark { }, negative { }, topology { }, race { }, other { };
    } rearms;

    [[nodiscard]] bool watches_io() const noexcept { return io_count_ != 0; }
    [[nodiscard]] bool watches_mach() const noexcept { return mach_count_ != 0; }

    // No epoch fanout or expired deadline. Claim each published word on
    // the first pass, skipping the clean prefix entirely in next().
    [[nodiscard]] bool begin_dirty(DirtySet& dirty, std::size_t count)
    {
        active_words_ = active_words(count);
        word_ = active_words_;
        for (std::size_t w = 0; w < active_words_; ++w) {
            const auto claimed = claim(dirty, w);
            if (claimed) {
                word_ = std::min(word_, w);
                ready_[w] = dirty_[w] = claimed;
            } else if (w > word_) {
                ready_[w] = 0;
            }
        }
        return word_ != active_words_;
    }

    void begin(DirtySet& dirty, bool full, bool io_changed, bool hid_changed,
        bool file_changed, bool vnode_changed, bool process_changed, bool fsevents_changed,
        bool graphics_changed = false, bool mach_changed = false,
        std::size_t count = DirtySet::capacity, const Mask* topology = nullptr)
    {
        // Above capacity the session visits all runtimes directly.
        active_words_ = active_words(count);
        word_ = active_words_;
        // Direct object notifications and broad IPC/I/O epochs dominate
        // animation. Project these two masks once per word without consulting
        // other subscriptions. Initialize even the clean prefix here because
        // include_deadlines() may subsequently select a slot in that prefix.
        if (!full && !graphics_changed && !hid_changed && !file_changed &&
            !vnode_changed && !process_changed && !fsevents_changed) {
            for (std::size_t w = 0; w < active_words_; ++w) {
                const auto claimed = dirty_[w] = claim(dirty, w) | (topology ? (*topology)[w] : 0);
                const auto epoch = (mach_changed ? mach_[w] : 0) | (io_changed ? io_[w] : 0);
                before_deadlines_[w] = epoch;
                ready_[w] = claimed | epoch;
                if (ready_[w])
                    word_ = std::min(word_, w);
            }
            return;
        }
        const auto words = full ? ready_.size() : active_words_;
        for (std::size_t w = 0; w < words; ++w) {
            // Never clear a producer bit after polling its kernel. A racing
            // invalidation either joins this pass or survives for the next.
            // Clean words need no ownership transfer. A publication after
            // this load remains set. Full reindex passes always synchronize.
            dirty_[w] = full ? dirty.words[w].exchange(0, std::memory_order_acq_rel)
                             : claim(dirty, w) | (topology ? (*topology)[w] : 0);
            auto ready = dirty_[w];
            if (subscribed_[w]) {
                if (graphics_changed)
                    ready |= graphics_[w];
                if (mach_changed)
                    ready |= mach_[w];
                if (io_changed)
                    ready |= io_[w];
                if (hid_changed)
                    ready |= hid_[w];
                if (file_changed)
                    ready |= file_[w];
                if (vnode_changed)
                    ready |= vnode_[w];
                if (process_changed)
                    ready |= process_[w];
                if (fsevents_changed)
                    ready |= fsevents_[w];
            }
            before_deadlines_[w] = ready_[w] = ready;
            if (ready)
                word_ = std::min(word_, w);
        }
        if (full) {
            io_count_ = mach_count_ = 0;
            deadlines_.fill({});
            interests_.fill(0);
            subscribed_.fill(0);
            graphics_.fill(0);
            mach_.fill(0);
            rearm_.fill(0);
            io_.fill(0);
            hid_.fill(0);
            file_.fill(0);
            vnode_.fill(0);
            process_.fill(0);
            fsevents_.fill(0);
        }
    }

    void include_deadlines(std::uint64_t now, std::int64_t host)
    {
        include_due(1, now, host);
    }

    [[nodiscard]] std::uint64_t next_guest_deadline() const { return deadlines_[1].guest; }
    [[nodiscard]] std::int64_t next_host_deadline() const { return deadlines_[1].host; }

    // Dirty publications supersede cached deadlines. Never sleep or advance
    // deterministic time on a projection that has not consumed them yet.
    [[nodiscard]] static bool pending(const DirtySet& dirty, std::size_t count)
    {
        for (std::size_t w = 0; w < active_words(count); ++w) {
            auto bits = dirty.words[w].load(std::memory_order_seq_cst);
            if (count - w * 64 < 64)
                bits &= (std::uint64_t { 1 } << (count % 64)) - 1;
            if (bits)
                return true;
        }
        return false;
    }

    // The coordinator samples its completion generation before the poll.
    // A producer either wins the final dirty check or changes that generation
    // before/during wait_any. Disarm on every return, including exceptions.
    template<class Pending, class Wait>
    static void wait_if_clean(DirtySet& dirty, bool can_dispatch, Pending pending_work, Wait wait)
    {
        // With every worker occupied, leave ordinary invalidations queued.
        // Do not arm their wake either. Timers and host input still bound wait.
        if (!can_dispatch) {
            wait();
            return;
        }
        struct Disarm {
            DirtySet& set;
            ~Disarm() { set.waiting.store(false, std::memory_order_release); }
        } disarm { dirty };
        dirty.waiting.store(true, std::memory_order_seq_cst);
        if (!pending_work())
            wait();
    }

    // A busy VM republishes its dirty bit at last-lane collection. Do not
    // repeatedly select its expired deadline while it cannot be polled.
    void defer(std::size_t slot)
    {
        if (slot < DirtySet::capacity)
            replace(slot, {});
    }

    // Called between passes after the corresponding signals have moved.
    // Keep the same visit order without invalidating unaffected negatives.
    void erase(std::size_t slot, std::size_t count, Mask& mach_subscribers)
    {
        update_counts(interests_[slot], 0);
        for (auto* mask : { &subscribed_, &graphics_, &mach_, &io_, &hid_, &file_,
                 &vnode_, &process_, &fsevents_, &rearm_, &mach_subscribers }) {
            for (auto w = slot / 64; w < active_words(count); ++w) {
                const auto keep = w == slot / 64 ? (std::uint64_t { 1 } << (slot % 64)) - 1 : 0;
                auto& word = (*mask)[w];
                word = (word & keep) | ((word >> 1) & ~keep);
                if (w + 1 < active_words(count))
                    word |= (*mask)[w + 1] << 63;
            }
        }
        for (auto i = slot; i + 1 < count; ++i) {
            reason_[i] = reason_[i + 1];
            interests_[i] = interests_[i + 1];
            replace(i, deadlines_[DirtySet::capacity + i + 1]);
        }
        interests_[count - 1] = 0;
        replace(count - 1, {});
    }

    [[nodiscard]] bool was_dirty(std::size_t slot) const noexcept
    {
        return (dirty_[slot / 64] & (std::uint64_t { 1 } << (slot % 64))) != 0;
    }

    [[nodiscard]] std::size_t next()
    {
        while (word_ < active_words_ && !ready_[word_])
            ++word_;
        if (word_ == active_words_)
            return DirtySet::capacity;
        auto& bits = ready_[word_];
        const auto slot = word_ * 64 + static_cast<std::size_t>(std::countr_zero(bits));
        // Assign one reason per visit. An immediate retry published by the
        // last poll is a subset of dirty, never an extra poll.
        const auto bit = bits & -bits;
        if (dirty_[word_] & bit) {
            if (rearm_[word_] & bit) {
                ++selections.self_rearm;
                switch (reason_[slot]) {
                case EventDelivery::AdvancedReparked: ++rearms.repark; break;
                case EventDelivery::NegativeCached: ++rearms.negative; break;
                case EventDelivery::TopologyChanged: ++rearms.topology; break;
                case EventDelivery::ProducerRace: ++rearms.race; break;
                case EventDelivery::CompletedRunnable: ++rearms.other; break;
                }
            } else
                ++selections.dirty;
        } else if (before_deadlines_[word_] & bit)
            ++selections.epoch;
        else
            ++selections.deadline;
        bits ^= bit;
        return slot;
    }

    void record(std::size_t slot, const EventPollGate& gate,
        EventPublication publication = { })
    {
        if (slot >= DirtySet::capacity)
            return;
        const auto bit = std::uint64_t { 1 } << (slot % 64);
        auto& rearm = rearm_[slot / 64];
        if (publication.retry) {
            rearm |= bit;
            reason_[slot] = *publication.retry;
            // Explicit retries invalidate the gate and publish a dirty bit
            // before returning. Keep the old interest projection until that
            // visit instead of subscribing to All and immediately undoing it.
            // A displaced slot still takes the normal reindex path.
            if (gate.slot() == slot && !gate.guest_deadline()) {
                defer(slot);
                return;
            }
        } else if (rearm & bit)
            rearm &= ~bit;
        const auto guest = gate.guest_deadline();
        replace(slot, guest ? Deadline { guest, EventPollGate::host_ns(gate.host_deadline()) }
                            : Deadline {});
        // Negative polls normally retain zero or one interest. Check for
        // additions in one acquire, then verify only previously set bits.
        // A racing invalidate always publishes its own dirty notification.
        auto& previous = interests_[slot];
        if (!gate.interested(static_cast<EventPollGate::Interest>(EventPollGate::All ^ previous))) {
            unsigned remaining = previous;
            while (remaining && gate.interested(
                       static_cast<EventPollGate::Interest>(remaining & -remaining)))
                remaining &= remaining - 1U;
            if (!remaining)
                return;
        }
        const auto project = [&](Mask& mask, EventPollGate::Interest interest) {
            const bool enabled = gate.interested(interest);
            set(mask, slot, enabled);
            if (enabled)
                previous |= interest;
        };
        const auto old = std::exchange(previous, 0);
        project(graphics_, EventPollGate::Graphics);
        project(mach_, EventPollGate::Mach);
        project(io_, EventPollGate::Io);
        project(hid_, EventPollGate::Hid);
        project(file_, EventPollGate::File);
        project(vnode_, EventPollGate::Vnode);
        project(process_, EventPollGate::Process);
        project(fsevents_, EventPollGate::Fsevents);
        update_counts(old, previous);
        set(subscribed_, slot, previous != 0);
    }

private:
    // Count the projected bits, not live gate flags. Invalidation races
    // publish a dirty bit and retries retain their old projection.
    void update_counts(unsigned old, unsigned current) noexcept
    {
        if ((old ^ current) & EventPollGate::Io)
            (current & EventPollGate::Io) ? ++io_count_ : --io_count_;
        if ((old ^ current) & EventPollGate::Mach)
            (current & EventPollGate::Mach) ? ++mach_count_ : --mach_count_;
    }
    unsigned io_count_ {}, mach_count_ {};

    struct Deadline {
        std::uint64_t guest = EventPollGate::never;
        std::int64_t host = EventPollGate::no_probe;
        bool operator==(const Deadline&) const = default;
    };

    // Independent guest/host minima in a fixed binary tree. Updating or
    // cancelling either minimum costs at most log2(capacity) comparisons.
    static_assert(std::has_single_bit(DirtySet::capacity));
    std::array<Deadline, 2 * DirtySet::capacity> deadlines_ {};
    void replace(std::size_t slot, Deadline deadline)
    {
        auto node = DirtySet::capacity + slot;
        while (deadlines_[node] != deadline) {
            deadlines_[node] = deadline;
            if (node == 1)
                break;
            const auto& sibling = deadlines_[node ^ 1U];
            deadline.guest = std::min(deadline.guest, sibling.guest);
            deadline.host = std::min(deadline.host, sibling.host);
            node /= 2;
        }
    }

    void include_due(std::size_t node, std::uint64_t now, std::int64_t host)
    {
        const auto& deadline = deadlines_[node];
        if (deadline.guest > now && deadline.host > host)
            return;
        if (node >= DirtySet::capacity) {
            // A deadline can precede the first dirty or epoch-selected word.
            const auto slot = node - DirtySet::capacity;
            word_ = std::min(word_, slot / 64);
            set(ready_, slot, true);
            return;
        }
        include_due(node * 2, now, host);
        include_due(node * 2 + 1, now, host);
    }

    Mask ready_ { }, io_ { }, hid_ { }, file_ { };
    Mask vnode_ { }, process_ { }, fsevents_ { }, graphics_ { }, mach_ { };
    Mask dirty_ { }, before_deadlines_ { }, rearm_ { }, subscribed_ { };
    std::array<std::uint8_t, DirtySet::capacity> interests_ {};
    std::array<EventDelivery, DirtySet::capacity> reason_ { };
    std::size_t word_ { }, active_words_ { };
};

} // namespace ilemu::runtime_detail
