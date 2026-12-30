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

public:
    struct Selections {
        std::uint64_t full { }, dirty { }, epoch { }, deadline { }, self_rearm { };
    } selections;
    struct RearmReasons {
        std::uint64_t repark { }, negative { }, topology { }, race { }, other { };
    } rearms;

    // No epoch fanout or expired deadline. Claim each published word on
    // the first pass, skipping the clean prefix entirely in next().
    [[nodiscard]] bool begin_dirty(DirtySet& dirty, std::size_t count)
    {
        active_words_ = active_words(count);
        word_ = active_words_;
        for (std::size_t w = 0; w < active_words_; ++w) {
            auto& word = dirty.words[w];
            if (word.load(std::memory_order_acquire)) {
                word_ = std::min(word_, w);
                ready_[w] = dirty_[w] = word.exchange(0, std::memory_order_acq_rel);
            } else if (w > word_) {
                ready_[w] = 0;
            }
        }
        return word_ != active_words_;
    }

    void begin(DirtySet& dirty, bool full, bool io_changed, bool hid_changed,
        bool file_changed, bool vnode_changed, bool process_changed, bool fsevents_changed,
        bool graphics_changed = false, bool mach_changed = false,
        std::size_t count = DirtySet::capacity)
    {
        word_ = 0;
        // Above capacity the session visits all runtimes directly.
        active_words_ = active_words(count);
        const bool epoch_changed = graphics_changed || mach_changed || io_changed || hid_changed ||
            file_changed || vnode_changed || process_changed || fsevents_changed;
        const auto words = full ? ready_.size() : active_words_;
        for (std::size_t w = 0; w < words; ++w) {
            // Never clear a producer bit after polling its kernel. A racing
            // invalidation either joins this pass or survives for the next.
            // Clean words need no ownership transfer. A publication after
            // this load remains set. Full reindex passes always synchronize.
            auto& word = dirty.words[w];
            dirty_[w] = full || word.load(std::memory_order_acquire)
                ? word.exchange(0, std::memory_order_acq_rel) : 0;
            auto ready = dirty_[w];
            if (epoch_changed) {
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
        }
        if (full) {
            armed_.fill(0);
            subscribed_.fill(0);
            earliest_ = {};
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
        // Replacing an earlier deadline can leave a conservative minimum
        // until it expires. Every ready slot is recorded again after delivery.
        if (now < earliest_.guest && host < earliest_.host)
            return;
        earliest_ = {};
        for (std::size_t w = 0; w < active_words_; ++w) {
            for (auto bits = armed_[w] & ~ready_[w]; bits; bits &= bits - 1U) {
                const auto slot = w * 64 + static_cast<std::size_t>(std::countr_zero(bits));
                const auto& deadline = deadlines_[slot];
                if (deadline.guest <= now || deadline.host <= host)
                    set(ready_, slot, true);
                else
                    earliest_.include(deadline);
            }
        }
    }

    [[nodiscard]] std::uint64_t next_guest_deadline() const { return earliest_.guest; }
    [[nodiscard]] std::int64_t next_host_deadline() const { return earliest_.host; }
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
        const auto bit = std::uint64_t { 1 } << (slot % 64);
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
        bits &= bits - 1U;
        return slot;
    }

    void record(std::size_t slot, const EventPollGate& gate,
        EventPublication publication = { })
    {
        if (slot >= DirtySet::capacity)
            return;
        set(rearm_, slot, publication.retry.has_value());
        if (publication.retry) {
            reason_[slot] = *publication.retry;
            // Explicit retries invalidate the gate and publish a dirty bit
            // before returning. Keep the old interest projection until that
            // visit instead of subscribing to All and immediately undoing it.
            // A displaced slot still takes the normal reindex path.
            if (gate.slot() == slot && !gate.guest_deadline()) {
                set(armed_, slot, false);
                return;
            }
        }
        auto& deadline = deadlines_[slot];
        deadline = { gate.guest_deadline(), EventPollGate::host_ns(gate.host_deadline()) };
        const bool armed = deadline.guest && (deadline.guest != EventPollGate::never ||
            deadline.host != EventPollGate::no_probe);
        set(armed_, slot, armed);
        if (armed)
            earliest_.include(deadline);
        // Most idle tasks publish an empty mask repeatedly. An invalidate
        // after this sample always carries its own producer notification.
        const bool subscribed = gate.interested(EventPollGate::All);
        if (!subscribed && !(subscribed_[slot / 64] & (std::uint64_t { 1 } << (slot % 64))))
            return;
        set(subscribed_, slot, subscribed);
        set(graphics_, slot, subscribed && gate.interested(EventPollGate::Graphics));
        set(mach_, slot, subscribed && gate.interested(EventPollGate::Mach));
        set(io_, slot, subscribed && gate.interested(EventPollGate::Io));
        set(hid_, slot, subscribed && gate.interested(EventPollGate::Hid));
        set(file_, slot, subscribed && gate.interested(EventPollGate::File));
        set(vnode_, slot, subscribed && gate.interested(EventPollGate::Vnode));
        set(process_, slot, subscribed && gate.interested(EventPollGate::Process));
        set(fsevents_, slot, subscribed && gate.interested(EventPollGate::Fsevents));
    }

private:
    struct Deadline {
        std::uint64_t guest = EventPollGate::never;
        std::int64_t host = EventPollGate::no_probe;
        void include(const Deadline& other)
        {
            guest = std::min(guest, other.guest);
            host = std::min(host, other.host);
        }
    };
    Deadline earliest_;
    std::array<Deadline, DirtySet::capacity> deadlines_;
    Mask ready_ { }, armed_ { }, io_ { }, hid_ { }, file_ { };
    Mask vnode_ { }, process_ { }, fsevents_ { }, graphics_ { }, mach_ { };
    Mask dirty_ { }, before_deadlines_ { }, rearm_ { }, subscribed_ { };
    std::array<EventDelivery, DirtySet::capacity> reason_ { };
    std::size_t word_ { }, active_words_ { };
};

} // namespace ilemu::runtime_detail
