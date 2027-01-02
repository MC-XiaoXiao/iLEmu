// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "foundation/arm64_perf_events.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ilemu::runtime_detail {

// Exclusive session-thread wall time. Worker execution can overlap guest work,
// so charge only dispatch, continuation processing and actual blocked time.
enum class Arm64Phase : unsigned {
    Unattributed, Cpu, Svc, Poll, Present, Idle,
    Draw, Readback, Upload, Compile, Flush, OtherGl, Count
};

struct Arm64PerfStats {
    using Clock = std::chrono::steady_clock;
    static constexpr auto count = static_cast<unsigned>(Arm64Phase::Count);
    struct Sample {
        Clock::duration time {};
        std::uint64_t calls {};
    };
    std::array<Sample, count> samples {};
    Arm64PerfEvents events {};
    std::uint64_t slices {}, local_gl {}, graphics_waits {}, file_waits {}, faults {};
    Sample input_poll {}, waiter_collection {};
    Arm64Phase phase {};
    Clock::time_point since {};

    void enter(Arm64Phase next, Clock::time_point now)
    {
        samples[static_cast<unsigned>(phase)].time += now - since;
        since = now;
        phase = next;
    }
};

// Never capture this pointer in a worker ticket. A continuation may outlive
// the window that queued it, and is charged to the window in which it runs.
inline thread_local Arm64PerfStats* arm64_perf {};

// Bounded window totals, separate from the stats copied at every frame.
// GL times are inclusive of nested reads/uploads. Existing phases remain
// exclusive, so the two kinds of timing must not be added together.
struct Arm64PerfDetail {
    struct Calls {
        std::uint64_t local {}, exits {};
        void record(bool continued) { ++(continued ? local : exits); }
    };
    struct Hle : Calls { std::uint64_t pc {}; };
    struct Gl {
        std::string_view name;
        Arm64PerfStats::Sample local, declined, dispatch, continuation;
    };
    std::array<Gl, 192> gl {};
    std::array<Calls, 512> bsd {};
    std::array<Calls, 128> mach {};
    std::array<Calls, 4> platform {};
    std::array<Hle, 32> hle {};
    Calls other {};
    std::uint64_t no_svc {}, gl_exits {}, limit_exits {}, guard_exits {};
    std::uint64_t guard_wake {}, guard_stop {}, guard_graphics {}, guard_preemption {}, guard_deadline {};
    std::uint64_t guard_graphics_filtered {};
    std::uint64_t budget_continuations {}, budget_guard_exits {}, budget_yields {}, hle_declines {};
    std::uint64_t shared_clears {};
    std::uint64_t draw_private {}, draw_deferred {}, draw_admission_waits {};
    std::uint64_t draw_confirmation_waits {}, draw_ordinary_waits {}, draw_producer_waits {};
    std::uint64_t draw_feedback_waits {}, draw_private_capture_waits {}, draw_own_batch_waits {};
    std::uint64_t draw_no_seed_waits {}, draw_untracked_waits {};
    std::uint64_t swap_readbacks {}, swap_waits {};

    enum class OrdinaryWait { Feedback, PrivateCapture, OwnBatch, NoSeed, Untracked };
    void ordinary_wait(OrdinaryWait reason);
    void syscall(std::int32_t number, std::uint64_t x0, std::uint64_t x3, bool local);
    void hle_call(std::uint64_t pc, bool local);
};

inline thread_local Arm64PerfDetail* arm64_perf_detail {};

// Input delivery can synchronously collect waiters. Do not count that
// interval in both subcategories of the poll phase.
class Arm64PollSample {
public:
    explicit Arm64PollSample(Arm64PerfStats::Sample Arm64PerfStats::*field)
        : sample_(arm64_perf ? &(arm64_perf->*field) : nullptr)
    {
        if (sample_) {
            start_ = Arm64PerfStats::Clock::now();
            if (field == &Arm64PerfStats::input_poll) {
                nested_ = &arm64_perf->waiter_collection;
                before_ = nested_->time;
            }
        }
    }
    ~Arm64PollSample()
    {
        if (sample_) {
            ++sample_->calls;
            sample_->time += Arm64PerfStats::Clock::now() - start_;
            if (nested_)
                sample_->time -= nested_->time - before_;
        }
    }

private:
    Arm64PerfStats::Sample* sample_;
    const Arm64PerfStats::Sample* nested_ {};
    Arm64PerfStats::Clock::duration before_ {};
    Arm64PerfStats::Clock::time_point start_;
};

class Arm64Timer {
public:
    explicit Arm64Timer(Arm64Phase phase, bool call = false)
        : Arm64Timer(phase, arm64_perf ? Arm64PerfStats::Clock::now() :
              Arm64PerfStats::Clock::time_point {}, call)
    {
    }
    Arm64Timer(Arm64Phase phase, Arm64PerfStats::Clock::time_point start, bool call = false)
        : stats_(arm64_perf)
    {
        if (stats_) {
            previous_ = stats_->phase;
            // A nested sample may already have advanced the phase boundary.
            start_ = std::max(start, stats_->since);
            stats_->enter(phase, start_);
            if (call)
                ++stats_->samples[static_cast<unsigned>(phase)].calls;
        }
    }
    ~Arm64Timer()
    {
        if (stats_) {
            const auto now = Arm64PerfStats::Clock::now();
            stats_->enter(previous_, now);
            if (detail_) {
                ++detail_->calls;
                detail_->time += now - start_;
            }
        }
    }
    void attribute(Arm64PerfStats::Sample& sample) { detail_ = &sample; }
    Arm64Timer(const Arm64Timer&) = delete;
    Arm64Timer& operator=(const Arm64Timer&) = delete;

private:
    Arm64PerfStats* stats_;
    Arm64Phase previous_;
    Arm64PerfStats::Clock::time_point start_;
    Arm64PerfStats::Sample* detail_ {};
};

class Arm64PerfWindow {
    using Clock = Arm64PerfStats::Clock;
    struct Frame {
        std::uint64_t number {};
        Clock::duration dt {};
        Arm64PerfStats stats {};
    };

public:
    explicit Arm64PerfWindow(std::string label);
    ~Arm64PerfWindow()
    {
        arm64_perf_events = nullptr;
        arm64_perf_detail = nullptr;
        arm64_perf = nullptr;
    }
    Arm64PerfWindow(const Arm64PerfWindow&) = delete;
    Arm64PerfWindow& operator=(const Arm64PerfWindow&) = delete;
    void frame(Clock::time_point now = Clock::now());
    std::string finish(Clock::time_point now = Clock::now());

private:
    void accumulate(bool active);
    std::string label_;
    std::uint64_t frames_ {};
    Clock::time_point start_, last_;
    Arm64PerfStats current_, total_, active_;
    Arm64PerfDetail detail_;
    std::vector<Clock::duration> intervals_;
    std::array<Frame, 5> slow_ {};
};

} // namespace ilemu::runtime_detail
