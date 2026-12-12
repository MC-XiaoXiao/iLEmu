// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include <cstdint>
#include <mutex>

namespace ilemu {
struct AndroidPanelSample {
    std::int64_t frame_ns {};
    std::uint64_t period_ns {};
};

// One writer on the Activity's looper, one reader in the session. A single
// native module owns both. Only frame timestamps are used to estimate cadence.
class AndroidDisplayClock {
public:
    void reset()
    {
        std::lock_guard lock { mutex_ };
        clear();
    }

    // After lock, occasionally sample the next edge as well as the delayed
    // callback. This guards against confusing a slower display with missed
    // callbacks. Never infer a rate solely from multiples of a period.
    long observe(std::int64_t frame_ns, std::int64_t now_ns)
    {
        std::lock_guard lock { mutex_ };
        if (frame_ns <= previous_ || frame_ns > now_ns ||
            now_ns - frame_ns > 50'000'000) {
            clear();
            return 0;
        }
        const auto gap = frame_ns - previous_;
        previous_ = frame_ns;
        if (!first_ || gap > 100'000'000) {
            sample_ = {};
            restart(frame_ns);
            return 0;
        }
        // A single jittered timestamp skews adjacent gaps in opposite
        // directions. Recheck their combined span against the same grid
        // once, without counting either as an independent single edge.
        const auto delta = pending_ + gap;
        const auto pulses = (delta + 8'333'333) / 16'666'666;
        if (gap < 15'600'000 && (!sample_.period_ns ||
                gap < 3 * static_cast<std::int64_t>(sample_.period_ns) / 4)) {
            sample_ = {};
            restart(frame_ns);
            return 0;
        }
        if (delta < pulses * 15'600'000 || delta > pulses * 17'600'000) {
            if (!pending_ && sample_.period_ns) {
                pending_ = gap;
            } else {
                if (gap < 15'600'000)
                    sample_ = {};
                restart(frame_ns);
            }
            return 0;
        }
        pending_ = 0;
        if (pulses == 1)
            ++singles_;
        count_ += pulses;
        if (count_ >= 16) {
            const auto span = frame_ns - first_;
            const auto edges = count_;
            const auto period = (span + edges / 2) / edges;
            const auto singles = singles_;
            if (first_ != sample_.frame_ns)
                drift_ns_ = drift_edges_ = 0;
            restart(frame_ns);
            if (singles < 2 || period < 16'000'000 || period > 17'200'000) {
                sample_ = {};
                return 0;
            }
            const auto ns = static_cast<std::uint64_t>(period);
            const auto prior = sample_.period_ns;
            const bool nominal = period >= 16'625'000 && period <= 16'710'000;
            const bool stable = prior && prior < ns + 50'000 && ns < prior + 50'000;
            auto accepted = nominal ? 0 : ns;
            if (stable && !nominal) {
                // Average complete, contiguous windows. A quiet panel can
                // still drift by a full frame if small errors are ignored.
                drift_ns_ += span - static_cast<std::int64_t>(prior) * edges;
                drift_edges_ += edges;
                accepted = prior;
                if (drift_ns_ >= 1'000'000 || drift_ns_ <= -1'000'000) {
                    accepted = static_cast<std::uint64_t>(
                        static_cast<std::int64_t>(prior) + drift_ns_ / drift_edges_);
                }
            }
            if (accepted != prior || !accepted)
                drift_ns_ = drift_edges_ = 0;
            sample_ = { frame_ns, accepted };
        }
        // Measure three consecutive edges per window, then allow the UI
        // looper to sleep. No delayed callback generates a guest pulse.
        return sample_.frame_ns && singles_ >= 3 ? 48L : 0L;
    }

    AndroidPanelSample read(std::int64_t now_ns)
    {
        std::lock_guard lock { mutex_ };
        if ((previous_ && now_ns - previous_ > 100'000'000) ||
            (sample_.frame_ns && now_ns - sample_.frame_ns > 500'000'000))
            clear();
        return sample_;
    }

private:
    void restart(std::int64_t ns)
    {
        first_ = ns;
        count_ = singles_ = pending_ = 0;
    }
    void clear()
    {
        restart(0);
        previous_ = 0;
        sample_ = {};
    }
    std::mutex mutex_;
    std::int64_t first_ {}, previous_ {}, count_ {}, singles_ {}, pending_ {};
    std::int64_t drift_ns_ {}, drift_edges_ {};
    AndroidPanelSample sample_ {};
};

inline AndroidDisplayClock android_display_clock;
} // namespace ilemu
