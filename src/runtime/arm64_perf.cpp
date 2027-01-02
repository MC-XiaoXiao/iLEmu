// SPDX-License-Identifier: GPL-3.0-or-later
#include "arm64_perf.hpp"

#include <algorithm>
#include <iomanip>
#include <numeric>
#include <sstream>
#include <utility>

namespace ilemu::runtime_detail {
namespace {
    using Phase = Arm64Phase;
    using Duration = Arm64PerfStats::Clock::duration;
    using namespace std::chrono_literals;
    constexpr auto active_limit = 250ms;

    double ms(Duration value)
    {
        return std::chrono::duration<double, std::milli>(value).count();
    }

    Duration gles(const Arm64PerfStats& stats)
    {
        Duration sum {};
        for (auto i = static_cast<unsigned>(Phase::Draw); i < stats.count; ++i)
            sum += stats.samples[i].time;
        return sum;
    }
}

void Arm64PerfDetail::ordinary_wait(OrdinaryWait reason)
{
    ++draw_ordinary_waits;
    switch (reason) {
    case OrdinaryWait::Feedback: ++draw_feedback_waits; break;
    case OrdinaryWait::PrivateCapture: ++draw_private_capture_waits; break;
    case OrdinaryWait::OwnBatch: ++draw_own_batch_waits; break;
    case OrdinaryWait::NoSeed: ++draw_no_seed_waits; break;
    case OrdinaryWait::Untracked: ++draw_untracked_waits; break;
    }
}

void Arm64PerfDetail::syscall(std::int32_t number, std::uint64_t x0, std::uint64_t x3, bool local)
{
    const auto selector = number ? static_cast<std::uint32_t>(number) : static_cast<std::uint32_t>(x0);
    const auto operation = static_cast<std::uint32_t>(x3);
    if (number >= 0 && selector < bsd.size())
        bsd[selector].record(local);
    else if (number == INT32_MIN && operation < platform.size())
        platform[operation].record(local);
    else if (number < 0 && 0U - selector < mach.size())
        mach[0U - selector].record(local);
    else
        other.record(local);
}

void Arm64PerfDetail::hle_call(std::uint64_t pc, bool local)
{
    for (auto& call : hle) {
        if (call.pc == pc || (!call.local && !call.exits)) {
            call.pc = pc;
            call.record(local);
            return;
        }
    }
    other.record(local);
}

Arm64PerfWindow::Arm64PerfWindow(std::string label)
    : label_(std::move(label))
{
    intervals_.reserve(4096);
    current_.since = start_ = Clock::now();
    arm64_perf = &current_;
    arm64_perf_detail = &detail_;
    arm64_perf_events = &current_.events;
}

void Arm64PerfWindow::accumulate(bool active)
{
    const auto add = [&](Arm64PerfStats& sum) {
        for (unsigned i = 0; i < sum.count; ++i) {
            sum.samples[i].time += current_.samples[i].time;
            sum.samples[i].calls += current_.samples[i].calls;
        }
        sum.events.vsync_sent += current_.events.vsync_sent;
        sum.events.cache_clears += current_.events.cache_clears;
        sum.events.generation_clears += current_.events.generation_clears;
        sum.events.journal_overflows += current_.events.journal_overflows;
        sum.events.shared_code_syncs += current_.events.shared_code_syncs;
        sum.events.shared_coverage_clears += current_.events.shared_coverage_clears;
        sum.events.image_clears += current_.events.image_clears;
        sum.events.verification_clears += current_.events.verification_clears;
        sum.events.guest_icache_clears += current_.events.guest_icache_clears;
        sum.events.private_capacity_clears += current_.events.private_capacity_clears;
        sum.events.initial_code_syncs += current_.events.initial_code_syncs;
        sum.events.range_invalidations += current_.events.range_invalidations;
        sum.events.fetch_bypasses += current_.events.fetch_bypasses;
        sum.input_poll.calls += current_.input_poll.calls;
        sum.input_poll.time += current_.input_poll.time;
        sum.waiter_collection.calls += current_.waiter_collection.calls;
        sum.waiter_collection.time += current_.waiter_collection.time;
        sum.slices += current_.slices;
        sum.local_gl += current_.local_gl;
        sum.graphics_waits += current_.graphics_waits;
        sum.file_waits += current_.file_waits;
        sum.faults += current_.faults;
    };
    add(total_);
    if (active)
        add(active_);
}

void Arm64PerfWindow::frame(Clock::time_point now)
{
    current_.enter(current_.phase, now);
    ++frames_;
    const auto dt = frames_ > 1 ? now - last_ : Duration {};
    if (frames_ > 1) {
        intervals_.push_back(dt);
        Frame candidate { frames_, dt, current_ };
        for (auto& saved : slow_) {
            if (!saved.number || candidate.dt > saved.dt)
                std::swap(saved, candidate);
        }
    }
    accumulate(frames_ > 1 && dt <= active_limit);
    last_ = now;
    const auto phase = current_.phase;
    current_ = {};
    current_.phase = phase;
    current_.since = now;
}

std::string Arm64PerfWindow::finish(Clock::time_point now)
{
    current_.enter(Phase::Unattributed, now);
    accumulate(false);
    std::ranges::sort(intervals_);
    const auto count = [&](Duration limit) {
        return static_cast<std::size_t>(
            std::upper_bound(intervals_.begin(), intervals_.end(), limit) - intervals_.begin());
    };
    const auto n = intervals_.size();
    const auto active = count(active_limit);
    const auto active_ms = ms(std::accumulate(intervals_.begin(),
        std::upper_bound(intervals_.begin(), intervals_.end(), active_limit), Duration {}));
    const auto wall = ms(now - start_);
    std::ostringstream out;
    out << std::fixed << std::setprecision(3)
        << "[control] perf-end label=" << label_ << " frames=" << frames_
        << " wall_ms=" << wall << " fps=" << (wall > 0 ? 1000.0 * static_cast<double>(frames_) / wall : 0)
        << " active_ms=" << active_ms
        << " active_fps=" << (active_ms > 0 ? 1000.0 * static_cast<double>(active) / active_ms : 0);
    const auto percentiles = [&](const char* scope, std::size_t size) {
        out << "\n[perf] intervals=" << scope << " count=" << size;
        for (auto p : { 50U, 90U, 95U, 99U, 100U }) {
            if (p == 100)
                out << " max_ms=";
            else
                out << " p" << p << "_ms=";
            out << (size ? ms(intervals_[(size * p + 99) / 100 - 1]) : 0);
        }
    };
    percentiles("all", n);
    percentiles("active", active);
    out << "\n[perf] budget le17_5ms=" << count(17500us)
        << " gt17_5_le34ms=" << count(34ms) - count(17500us)
        << " gt34ms=" << n - count(34ms) << " gt50ms=" << n - count(50ms)
        << " gt100ms=" << n - count(100ms);
    out << "\n[perf] slices=" << total_.slices << " slice_local_gl_calls=" << total_.local_gl
        << " active_input_calls=" << active_.input_poll.calls
        << " active_input_us=" << std::chrono::duration_cast<std::chrono::microseconds>(active_.input_poll.time).count()
        << " active_collect_calls=" << active_.waiter_collection.calls
        << " active_collect_us=" << std::chrono::duration_cast<std::chrono::microseconds>(active_.waiter_collection.time).count()
        << " vsync_sent=" << total_.events.vsync_sent << " graphics_waits=" << total_.graphics_waits
        << " file_sync_waits=" << total_.file_waits << " cpu_faults=" << total_.faults
        << " jit_cache_clears_or_faults=" << total_.events.cache_clears + total_.faults
        << " jit_clear_requests=" << total_.events.cache_clears
        << " jit_generation_clears=" << total_.events.generation_clears
        << " jit_journal_overflows=" << total_.events.journal_overflows
        << " jit_shared_code_syncs=" << total_.events.shared_code_syncs
        << " jit_shared_coverage_clears=" << total_.events.shared_coverage_clears
        << " jit_image_clears=" << total_.events.image_clears
        << " jit_verification_clears=" << total_.events.verification_clears
        << " jit_guest_icache_clears=" << total_.events.guest_icache_clears
        << " jit_private_capacity=" << total_.events.private_capacity_clears
        << " jit_shared_capacity=" << detail_.shared_clears
        << " jit_initial_syncs=" << total_.events.initial_code_syncs
        << " jit_ranges=" << total_.events.range_invalidations
        << " jit_bypasses=" << total_.events.fetch_bypasses
        << " no_svc=" << detail_.no_svc << " gl_exits=" << detail_.gl_exits
        << " local_limit_exits=" << detail_.limit_exits << " guard_exits=" << detail_.guard_exits
        << " guard_wake=" << detail_.guard_wake << " guard_stop=" << detail_.guard_stop
        << " guard_graphics=" << detail_.guard_graphics << " guard_preemption=" << detail_.guard_preemption
        << " guard_deadline=" << detail_.guard_deadline
        << " guard_graphics_filtered=" << detail_.guard_graphics_filtered
        << " budget_guard_exits=" << detail_.budget_guard_exits
        << " budget_yields=" << detail_.budget_yields
        << " budget_continuations=" << detail_.budget_continuations << " hle_declines=" << detail_.hle_declines
        << " draw_private=" << detail_.draw_private << " draw_deferred=" << detail_.draw_deferred
        << " draw_admission_waits=" << detail_.draw_admission_waits
        << " draw_confirmation_waits=" << detail_.draw_confirmation_waits
        << " draw_ordinary_waits=" << detail_.draw_ordinary_waits
        << " draw_feedback_waits=" << detail_.draw_feedback_waits
        << " draw_private_capture_waits=" << detail_.draw_private_capture_waits
        << " draw_own_batch_waits=" << detail_.draw_own_batch_waits
        << " draw_no_seed_waits=" << detail_.draw_no_seed_waits
        << " draw_untracked_waits=" << detail_.draw_untracked_waits
        << " draw_producer_waits=" << detail_.draw_producer_waits
        << " swap_readbacks=" << detail_.swap_readbacks << " swap_waits=" << detail_.swap_waits;
    constexpr std::array names { "unattributed", "cpu_exec", "svc_kernel", "poll",
        "present", "idle_wait", "draw", "readback_sync", "tex_upload",
        "shader_compile", "flush_swap", "other_gles" };
    static_assert(names.size() == Arm64PerfStats::count);
    const auto timing = [&](const char* name, Duration total, Duration busy) {
        out << "\n[perf] " << name << "_us=" << ms(total) * 1000
            << " window_ms=" << ms(total) << " active_ms=" << ms(busy)
            << " active_pct=" << (active_ms > 0 ? ms(busy) * 100 / active_ms : 0);
    };
    for (unsigned i = 0; i < names.size(); ++i) {
        if (i == static_cast<unsigned>(Phase::Draw))
            timing("gles_total", gles(total_), gles(active_));
        timing(names[i], total_.samples[i].time, active_.samples[i].time);
        if (i >= static_cast<unsigned>(Phase::Draw))
            out << ' ' << names[i] << "_calls=" << total_.samples[i].calls;
    }
    for (const auto& frame : slow_) {
        if (!frame.number)
            break;
        const auto& stats = frame.stats;
        const auto sample = [&](Phase phase) { return stats.samples[static_cast<unsigned>(phase)]; };
        const auto time = [&](Phase phase) { return ms(sample(phase).time); };
        out << "\n[perf] frame=" << frame.number << " dt_ms=" << ms(frame.dt)
            << " cpu_ms=" << time(Phase::Cpu) << " svc_ms=" << time(Phase::Svc)
            << " gles_ms=" << ms(gles(stats)) << " draw_ms=" << time(Phase::Draw)
            << " readback_ms=" << time(Phase::Readback) << " upload_ms=" << time(Phase::Upload)
            << " compile_ms=" << time(Phase::Compile) << " flush_ms=" << time(Phase::Flush)
            << " poll_ms=" << time(Phase::Poll) << " present_ms=" << time(Phase::Present)
            << " idle_ms=" << time(Phase::Idle) << " slices=" << stats.slices
            << " draws=" << sample(Phase::Draw).calls
            << " readbacks=" << sample(Phase::Readback).calls;
    }
    const auto calls = [&](const char* kind, auto id, const Arm64PerfDetail::Calls& row) {
        if (row.local || row.exits)
            out << "\n[perf] " << kind << '=' << id << " local=" << row.local << " exits=" << row.exits;
    };
    for (std::size_t i = 0; i < detail_.bsd.size(); ++i)
        calls("bsd", i, detail_.bsd[i]);
    for (std::size_t i = 0; i < detail_.mach.size(); ++i)
        calls("mach_trap", i, detail_.mach[i]);
    for (std::size_t i = 0; i < detail_.platform.size(); ++i)
        calls("platform", i, detail_.platform[i]);
    for (const auto& row : detail_.hle)
        calls("hle_pc", row.pc, row);
    calls("other_trap", 0, detail_.other);
    for (const auto& row : detail_.gl) {
        if (row.name.empty())
            continue;
        out << "\n[perf] gl_op=" << row.name << " local=" << row.local.calls
            << " declined=" << row.declined.calls << " dispatch=" << row.dispatch.calls
            << " continuation=" << row.continuation.calls
            << " local_us=" << ms(row.local.time) * 1000
            << " declined_us=" << ms(row.declined.time) * 1000
            << " dispatch_us=" << ms(row.dispatch.time) * 1000
            << " continuation_us=" << ms(row.continuation.time) * 1000;
    }
    return std::move(out).str();
}

} // namespace ilemu::runtime_detail
