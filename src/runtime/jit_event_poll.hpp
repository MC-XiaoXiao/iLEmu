// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "kernel/event_poll_gate.hpp"

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace ilemu::runtime_detail {

// Serial scheduler index. Only DirtySet is shared with producers. Keep
// runtime order, including when a dirty task and an expired timer coincide.
class JitEventPollIndex {
    using DirtySet = EventPollGate::DirtySet;
    using Mask = DirtySet::Mask;

    static void set(Mask& mask, std::size_t slot, bool enabled)
    {
        const auto bit = std::uint64_t { 1 } << (slot % 64);
        auto& word = mask[slot / 64];
        word = enabled ? word | bit : word & ~bit;
    }

public:
    void begin(DirtySet& dirty, bool full, bool io_changed, bool hid_changed,
        bool file_changed, bool vnode_changed, bool process_changed, bool fsevents_changed)
    {
        word_ = 0;
        for (std::size_t w = 0; w < ready_.size(); ++w) {
            // Never clear a producer bit after polling its kernel. A racing
            // invalidation either joins this pass or survives for the next.
            ready_[w] = dirty.words[w].exchange(0, std::memory_order_acq_rel);
            if (io_changed)
                ready_[w] |= io_[w];
            if (hid_changed)
                ready_[w] |= hid_[w];
            if (file_changed)
                ready_[w] |= file_[w];
            if (vnode_changed)
                ready_[w] |= vnode_[w];
            if (process_changed)
                ready_[w] |= process_[w];
            if (fsevents_changed)
                ready_[w] |= fsevents_[w];
        }
        if (full) {
            armed_.fill(0);
            io_.fill(0);
            hid_.fill(0);
            file_.fill(0);
            vnode_.fill(0);
            process_.fill(0);
            fsevents_.fill(0);
        }
    }

    template <class Due>
    void include_deadlines(Due due)
    {
        for (std::size_t w = 0; w < armed_.size(); ++w) {
            for (auto bits = armed_[w] & ~ready_[w]; bits; bits &= bits - 1U) {
                const auto slot = w * 64 + static_cast<std::size_t>(std::countr_zero(bits));
                if (due(slot))
                    set(ready_, slot, true);
            }
        }
    }

    [[nodiscard]] std::size_t next()
    {
        while (word_ < ready_.size() && !ready_[word_])
            ++word_;
        if (word_ == ready_.size())
            return DirtySet::capacity;
        auto& bits = ready_[word_];
        const auto slot = word_ * 64 + static_cast<std::size_t>(std::countr_zero(bits));
        bits &= bits - 1U;
        return slot;
    }

    void record(std::size_t slot, const EventPollGate& gate)
    {
        if (slot >= DirtySet::capacity)
            return;
        set(armed_, slot, gate.armed());
        set(io_, slot, gate.interested(EventPollGate::Io));
        set(hid_, slot, gate.interested(EventPollGate::Hid));
        set(file_, slot, gate.interested(EventPollGate::File));
        set(vnode_, slot, gate.interested(EventPollGate::Vnode));
        set(process_, slot, gate.interested(EventPollGate::Process));
        set(fsevents_, slot, gate.interested(EventPollGate::Fsevents));
    }

private:
    Mask ready_ { }, armed_ { }, io_ { }, hid_ { }, file_ { };
    Mask vnode_ { }, process_ { }, fsevents_ { };
    std::size_t word_ { };
};

} // namespace ilemu::runtime_detail
