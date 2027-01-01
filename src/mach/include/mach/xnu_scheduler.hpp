// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Model guest thread run queues, priorities, time slices, realtime
// policy and preemption.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/kern/sched.h
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/kern/sched_prim.c
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/osfmk/kern/priority.c

#pragma once

#include "mach/xnu_task_statistics.hpp"
#include "mach/xnu_qos_policy.hpp"
#include "mach/xnu_scheduler_load.hpp"
#include <array>
#include <bit>
#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mcl/container/intrusive_list.hpp>
#include <optional>
#include <set>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ilemu {

// Constants and ordering are taken from XNU osfmk/kern/sched.h
// and sched_prim.c. These defaults serve CPU-only helpers and unit tests. A
// full boot derives its tick rate from the selected device instruction-timing
// model instead of assuming that the CPU clock equals the system bus clock.
namespace xnu::scheduler {

    constexpr std::size_t run_queue_count = 128;
    constexpr std::int32_t minimum_priority = 0;
    constexpr std::int32_t maximum_priority = 127;
    constexpr std::int32_t realtime_base_priority = 96;
    constexpr std::int32_t realtime_queue_priority = realtime_base_priority + 1;
    constexpr std::int32_t maximum_kernel_priority = 95;
    constexpr std::int32_t preempt_priority = maximum_kernel_priority - 2;
    constexpr std::int32_t maximum_user_priority = 63;
    constexpr std::int32_t default_base_priority = 31;
    constexpr std::uint64_t default_guest_ticks_per_second = 400'000'000;
    constexpr std::uint64_t default_preemption_rate = 100;
    constexpr std::uint64_t scheduler_ticks_per_second = 8;
    constexpr std::uint64_t scheduling_usage_decay_ticks = 32;
    constexpr std::uint64_t maximum_unsafe_quanta = 800;
    constexpr std::uint64_t scheduler_tick_shift = 3;
    constexpr std::uint64_t failsafe_release_scheduler_ticks =
        (2 * maximum_unsafe_quanta / default_preemption_rate) *
        (std::uint64_t { 1 } << scheduler_tick_shift);
    constexpr std::uint64_t milliseconds_per_second = 1'000;
    constexpr std::uint64_t standard_quantum_ticks =
        default_guest_ticks_per_second / default_preemption_rate;
    constexpr std::uint64_t scheduler_tick_interval =
        default_guest_ticks_per_second / scheduler_ticks_per_second;
    constexpr std::uint64_t microseconds_per_second = 1'000'000;
    constexpr std::uint64_t minimum_realtime_computation_ticks =
        default_guest_ticks_per_second * 50 / microseconds_per_second;
    constexpr std::uint64_t maximum_realtime_computation_ticks =
        default_guest_ticks_per_second * 50'000 / microseconds_per_second;

} // namespace xnu::scheduler

struct XnuThreadId {
    std::uint32_t process { };
    std::uint32_t thread { };

    auto operator<=>(const XnuThreadId&) const = default;
};

struct XnuThreadWakeResult {
    bool handled { };
    bool preemption_needed { };

    constexpr explicit operator bool() const noexcept { return handled; }
};

struct XnuThreadIdHash {
    [[nodiscard]] std::size_t operator()(XnuThreadId thread) const noexcept
    {
        auto value = (static_cast<std::uint64_t>(thread.process) << 32U) |
                     static_cast<std::uint64_t>(thread.thread);
        value ^= value >> 33U;
        value *= 0xff51afd7ed558ccdULL;
        value ^= value >> 33U;
        return static_cast<std::size_t>(value);
    }
};

enum class XnuThreadState : std::uint8_t {
    Runnable,
    Running,
    HostAwait,
    Waiting,
};

enum class XnuSliceCompletion : std::uint8_t {
    Continue,
    HostCooperate,
    HostAwait,
    Yield,
    Block,
    Terminate,
};

enum class XnuTimeAccounting : std::uint8_t {
    Advance,
    Deferred,
};

struct XnuSliceCharge {
    std::uint64_t usage_ticks;
    std::uint64_t quantum_ticks;
};

enum class XnuPreemption : std::uint8_t {
    None,
    Preempt,
    Urgent,
};

struct XnuScheduledSlice {
    XnuThreadId thread;
    std::size_t processor { };
    std::uint64_t tick_budget { };
    std::chrono::steady_clock::time_point runnable_since;
    std::uint64_t runnable_generation { };
    bool front_continuation { };
    std::uint64_t native_token { };
    std::uint64_t reservation_token { };
};

struct XnuThreadSchedulingInfo {
    // Candidate selection reads this prefix together on every queue visit.
    XnuThreadState state { XnuThreadState::Waiting };
    bool realtime { };
    std::int32_t scheduled_priority { xnu::scheduler::default_base_priority };
    std::uint64_t realtime_deadline { };
    std::optional<std::size_t> bound_processor;
    std::int32_t effective_base_priority { };
    std::uint32_t user_promotions { };
    XnuUserPromotionToken user_promotion;
    std::int32_t base_priority { xnu::scheduler::default_base_priority };
    XnuThreadQosPolicy requested_qos;
    // QoS donations never overwrite the requested base priority.
    std::optional<std::int32_t> qos_override_priority;
    std::uint64_t remaining_quantum {
        xnu::scheduler::standard_quantum_ticks
    };
    std::uint64_t scheduling_usage { };
    std::uint64_t cpu_usage { };
    std::uint64_t scheduler_stamp { };
    std::optional<std::size_t> last_processor;
    std::uint64_t realtime_period { };
    std::uint64_t realtime_computation { };
    std::uint64_t realtime_constraint { };
    std::uint64_t computation_metered { };
    std::uint64_t failsafe_release_tick { };
    std::uint32_t remaining_timeslices { };
    std::optional<std::size_t> timeslice_processor;
    bool timeshare { true };
    bool realtime_preemptible { };
    bool failsafe { };
    bool depressed { };
    std::uint32_t suspend_count { };
    bool execution_pending { };
};

enum class XnuThreadSuspension : std::uint8_t { User, Process, Preparation, CpuLimit };

// Mach absolute-time values, independent of execution tick rounding.
struct XnuRealtimePolicy {
    std::uint32_t period { };
    std::uint32_t computation { };
    std::uint32_t constraint { };
    std::uint32_t preemptible { };
};

struct XnuThreadPolicyState {
    std::int32_t importance { };
    XnuRealtimePolicy realtime;
    bool timeshare { true };
    bool realtime_mode { };
};

// Query-only snapshot; time conversion stays outside scheduling hot paths.
struct XnuThreadStatistics {
    XnuThreadSchedulingInfo scheduling;
    std::uint64_t user_ticks { };
    std::uint64_t scheduler_tick_ticks { };
    std::uint64_t quantum_ticks { };
    std::uint32_t ticks_per_second { };
    std::uint32_t suspend_count { };
    std::uint32_t user_suspend_count { };
    bool uninterruptible { };
    XnuThreadPolicyState policy { };
};

// A deterministic implementation of XNU's traditional processor-set run
// queue. It preserves FIFO order at each of the 128 priorities. A thread keeps
// the head position while its first timeslice remains; equal-priority threads
// rotate only when that quantum expires, matching csw_needed().
class XnuScheduler {
public:
    explicit XnuScheduler(
        std::uint64_t quantum_ticks = xnu::scheduler::standard_quantum_ticks,
        std::uint64_t scheduler_tick_ticks =
            xnu::scheduler::scheduler_tick_interval,
        std::size_t processor_count = 1,
        std::uint32_t guest_ticks_per_second =
            xnu::scheduler::default_guest_ticks_per_second,
        std::int32_t minimum_user_priority = xnu::scheduler::minimum_priority,
        SchedulerLoadProfile load_profile = { });

    // Intrusive queue sentinels and accounting pointers require stable owners.
    XnuScheduler(const XnuScheduler&) = delete;
    XnuScheduler& operator=(const XnuScheduler&) = delete;
    XnuScheduler(XnuScheduler&&) = delete;
    XnuScheduler& operator=(XnuScheduler&&) = delete;

    void set_dispatch_diagnostics(bool enabled);

    bool register_thread(XnuThreadId thread,
        std::int32_t base_priority = xnu::scheduler::default_base_priority,
        bool runnable = true);
    bool remove_thread(XnuThreadId thread, std::uint64_t pending_ticks = 0);
    bool replace_process_threads(XnuThreadId survivor, std::int32_t base_priority,
        const std::function<std::uint64_t(XnuThreadId)>& pending_ticks = {});
    std::size_t remove_process(std::uint32_t process);

    bool make_runnable(XnuThreadId thread);
    // Process-level pid_suspend/pid_resume operate on every thread in the
    // task while retaining each thread's independent suspend count.
    std::size_t suspend_process(std::uint32_t process);
    std::size_t resume_process(std::uint32_t process);
    // Device and IPC completion can race a thread's final blocking SVC. Keep
    // that wake pending until complete_slice observes the Block transition.
    // `handled` reports whether the thread identity/state was valid; the
    // separate preemption bit lets callers coalesce a queued or duplicate
    // wake without treating it as a failed wake.
    XnuThreadWakeResult wake_thread(XnuThreadId thread);
    bool block(XnuThreadId thread);
    bool suspend_thread(XnuThreadId thread,
        XnuThreadSuspension reason = XnuThreadSuspension::User);
    bool resume_thread(XnuThreadId thread,
        XnuThreadSuspension reason = XnuThreadSuspension::User);
    bool set_base_priority(XnuThreadId thread, std::int32_t priority);
    bool set_precedence(XnuThreadId thread, std::int32_t task_priority,
        std::int32_t importance);
    // XNU 2050 Apple daemons use reversible thread self-backgrounding, not
    // a task-wide max_priority change. Direct Mach precedence remains valid.
    bool set_legacy_daemon_background(XnuThreadId thread,
        std::int32_t task_priority, bool background);
    bool save_legacy_daemon_importance(XnuThreadId thread,
        std::int32_t importance);
    bool set_task_priority(XnuThreadId thread, std::int32_t priority);
    bool set_legacy_policy(XnuThreadId thread, bool timeshare,
        std::int32_t task_priority, std::int32_t priority);
    bool set_requested_qos(XnuThreadId thread, XnuThreadQosPolicy policy);
    void set_task_qos_policy(std::uint32_t process, XnuTaskQosPolicy policy);
    void set_task_background(std::uint32_t process, bool background);
    bool set_qos_override_priority(
        XnuThreadId thread, std::optional<std::int32_t> priority);
    bool promote_user_thread(XnuThreadId owner, XnuThreadId donor,
        XnuUserPromotionToken& token, bool new_promotion);
    bool drop_user_thread_promotion(XnuThreadId owner);
    bool depress(XnuThreadId thread, std::uint64_t duration_ticks = 0);
    bool bind_thread(XnuThreadId thread, std::optional<std::size_t> processor);
    bool set_timeshare(XnuThreadId thread, bool timeshare);
    bool set_realtime(XnuThreadId thread, std::uint64_t period_ticks,
        std::uint64_t computation_ticks, std::uint64_t constraint_ticks,
        bool preemptible);
    bool set_realtime_policy(XnuThreadId thread, XnuRealtimePolicy policy,
        std::uint64_t absolute_time_frequency = 1'000'000'000U);
    // Realtime policy deadlines are defined from mach_absolute_time(), not
    // from the amount of guest execution that has completed. The interactive
    // host loop updates this converted device-clock value before processing
    // wakeups and policy changes; deterministic callers retain the scheduler
    // execution clock until they opt into this source.
    void set_realtime_clock_ticks(std::uint64_t elapsed_ticks);

    [[nodiscard]] std::optional<XnuScheduledSlice> choose_next(
        std::optional<XnuThreadId> preferred = std::nullopt);
    [[nodiscard]] std::optional<XnuScheduledSlice> choose_next(
        std::size_t processor,
        std::optional<XnuThreadId> preferred = std::nullopt);
    // Speculative JIT selection removes queue eligibility only. Publish an
    // async reservation to latch wakes before the carrier reports entry.
    [[nodiscard]] std::optional<XnuScheduledSlice> reserve_slice(
        std::size_t processor, std::optional<XnuThreadId> preferred = std::nullopt);
    bool publish_reserved_slice(const XnuScheduledSlice&);
    [[nodiscard]] std::optional<XnuThreadQosPolicy> publish_reserved_slice_with_qos(
        const XnuScheduledSlice&);
    bool activate_reserved_slice(const XnuScheduledSlice&);
    bool cancel_reserved_slice(const XnuScheduledSlice&);
    // Native reservations can share a guest processor while their helpers
    // run. Install its serial context only when the control owner commits.
    [[nodiscard]] std::optional<XnuScheduledSlice> reserve_native_slice(
        std::size_t processor, XnuThreadId thread);
    [[nodiscard]] bool native_slice_pending(const XnuScheduledSlice&) const;
    bool activate_native_slice(const XnuScheduledSlice&);
    bool cancel_native_slice(const XnuScheduledSlice&);
    // Read the same eligible local/global head as ordinary selection, without
    // changing Guest state, queue position or runnable age.
    [[nodiscard]] std::optional<XnuThreadId> peek_next_for_processor(
        std::size_t processor) const;
    // Select a leader before choosing its processor. A local winner
    // must still be reserved on its bound processor.
    [[nodiscard]] std::optional<XnuThreadId> peek_next_for_any_processor() const;
    struct QueueCandidate {
        XnuThreadId thread;
        std::int32_t priority { };
        std::uint64_t realtime_deadline { };
        std::uint64_t enqueue_sequence { };
        bool realtime { };
        bool front_continuation { };
        bool local { };
    };

    [[nodiscard]] static bool candidate_is_better(
        const QueueCandidate& left, const QueueCandidate& right);

    [[nodiscard]] std::optional<QueueCandidate> peek_candidate_for_processor(
        std::size_t processor) const;

    // A continuation needs only evidence of a peer. Check the shared queue
    // once, even if the same ineligible head is visible on every processor.
    template<class Eligible>
    [[nodiscard]] bool any_runnable_matching(Eligible eligible) const
    {
        const auto match = [&](const ThreadRecord& record) { return eligible(record.id); };
        if (scan_queue(processor_set_run_queue_, SIZE_MAX, nullptr, match))
            return true;
        if (processor_set_run_queue_.count == runnable_count_)
            return false;
        for (const auto& queue : processor_run_queues_)
            if (scan_queue(queue, SIZE_MAX, nullptr, match))
                return true;
        return false;
    }

    // Bound only speculative work. The policy pick can be arbitrarily
    // deep in its queue and must be visited exactly once.
    template<class Visit>
    void for_each_runnable_candidate(Visit visit, std::size_t queue_limit = SIZE_MAX,
        std::optional<XnuThreadId> preferred = std::nullopt) const
    {
        visit_candidates([&](const ThreadRecord& record) {
            visit(queue_candidate(record), record.info.bound_processor);
            return false;
        }, queue_limit, preferred);
    }

    // A resumed but uncommitted carrier consumes its queue position, even
    // though reserve_native_slice cannot take it. Return true to stop early.
    template<class Visit>
    void visit_native_candidates(Visit visit, std::size_t queue_limit,
        std::optional<XnuThreadId> preferred, std::optional<std::uint32_t> only_process = {}) const
    {
        if (!runnable_count_ || (!queue_limit && !preferred))
            return;
        const auto candidate = [&](const ThreadRecord& record) -> bool {
            if (record.execution_pending)
                return false;
            // Admission can request the original runnable age as well.
            // Reprioritizing a queued thread changes its FIFO key only.
            if constexpr (requires { visit(queue_candidate(record), record.info.bound_processor); })
                return visit(queue_candidate(record), record.info.bound_processor);
            else
                return visit(queue_candidate(record), record.info.bound_processor, record.runnable_enqueue_sequence);
        };
        if (runnable_count_ == 1) {
            const auto& only = *age_order_.first;
            if ((!only_process || *only_process == only.id.process) && (queue_limit || preferred == only.id))
                candidate(only);
            return;
        }
        // With one exact pick and just one peer, the local/global queue
        // walk can only return the other record. Respect the extra pick
        // even when the speculative budget is zero or its token is busy.
        if (runnable_count_ == 2 && preferred && !only_process) {
            const auto* a = age_order_.first;
            const auto* b = age_order_.last;
            if (b->id == *preferred)
                std::swap(a, b);
            if (a->id == *preferred) {
                if (!candidate(*a) && queue_limit)
                    candidate(*b);
                return;
            }
        }
        if (!queue_limit) {
            if (!only_process || preferred->process == *only_process) {
                if (const auto* pick = queued_pick(*preferred))
                    candidate(*pick);
            }
            return;
        }
        if (!only_process) {
            visit_candidates(candidate, queue_limit, preferred);
            return;
        }
        // Only one VM can use a reserved control slot. Its rank list covers
        // bound and unbound records, including an arbitrarily deep exact pick.
        const auto* task = find_task_history(*only_process);
        if (!task || !task->rank.first)
            return;
        auto* item = task->rank.first;
        if (preferred && preferred->process == only_process) {
            if (item->id == *preferred) {
                if (candidate(*item))
                    return;
                item = item->rank.next;
            } else if (const auto found = threads_.find(*preferred);
                       found != threads_.end() && found->second.queued && candidate(found->second)) {
                return;
            }
        }
        for (; item && queue_limit; item = item->rank.next) {
            if (item->id != preferred && (candidate(*item) || !--queue_limit))
                return;
        }
    }

    // A suspended and resumed carrier may be queued before its old token
    // commits. Skip it, and VMs without a free placement, for this grant only.
    template<class Eligible>
    [[nodiscard]] std::optional<XnuThreadId> oldest_native_candidate(
        std::optional<XnuThreadId> yielded, Eligible eligible) const
    {
        for (auto* item = age_order_.first; item; item = item->age.next)
            if (!item->execution_pending && item->id != yielded && eligible(item->id))
                return item->id;
        return {};
    }

    [[nodiscard]] bool has_native_candidate(std::uint32_t pid) const
    {
        const auto* task = find_task_history(pid);
        for (auto* item = task ? task->rank.first : nullptr; item; item = item->rank.next)
            if (!item->execution_pending)
                return true;
        return false;
    }

    // Read-only dispatch hint. Search only queued records, preserving local
    // bindings, realtime deadlines and the queue's continuation/FIFO order.
    template <class Eligible>
    [[nodiscard]] std::optional<XnuThreadId> peek_matching_for_processor(
        std::size_t processor, Eligible eligible, std::size_t queue_limit = SIZE_MAX,
        bool include_global = true) const
    {
        const auto* found = matching_record(processor, queue_limit,
            [&](const ThreadRecord& record) { return eligible(record.id); }, include_global);
        return found ? std::optional { found->id } : std::nullopt;
    }

    // Search the shared global queue once and each non-empty per-processor
    // local queue, preserving the same per-processor precedence order.
    template <class Eligible>
    [[nodiscard]] std::optional<XnuThreadId> peek_matching_any_processor(
        Eligible eligible) const
    {
        if (!runnable_count_)
            return std::nullopt;
        const auto match = [&](const ThreadRecord& record) { return eligible(record.id); };
        if (const auto* found = matching_record(0, SIZE_MAX, match))
            return found->id;
        // A miss on processor zero exhausted the global queue as well.
        if (processor_set_run_queue_.count != runnable_count_) {
            for (std::size_t i = 1; i < processor_run_queues_.size(); ++i)
                if (const auto* found = scan_queue(processor_run_queues_[i], SIZE_MAX, nullptr, match))
                    return found->id;
        }
        return std::nullopt;
    }

    [[nodiscard]] XnuPreemption preemption_for(
        XnuThreadId running_thread, std::size_t processor,
        std::span<const XnuScheduledSlice> completed_lanes = {},
        bool* equal_peer = nullptr) const;
    // A retained host ticket may have lost its running context.
    [[nodiscard]] std::optional<XnuPreemption> running_preemption(XnuThreadId thread) const;
    // XNU's scheduler policy owns the yield decision. Resolve the physical
    // processor from the running thread instead of confusing it with the
    // emulator's per-process CPU-context slot.
    [[nodiscard]] bool should_yield(XnuThreadId running_thread) const;
    bool complete_slice(XnuThreadId thread, std::uint64_t consumed_ticks,
        XnuSliceCompletion completion,
        XnuTimeAccounting time_accounting = XnuTimeAccounting::Advance);
    // Interactive scheduling charges running CPU time to the quantum and
    // priority decay. Guest-visible CPU statistics use instruction ticks.
    bool complete_slice(XnuThreadId thread, XnuSliceCharge charge,
        XnuSliceCompletion completion,
        XnuTimeAccounting time_accounting = XnuTimeAccounting::Advance);
    void advance_time(std::uint64_t elapsed_ticks);
    // XNU's scheduler tick is a periodic mach_absolute_time event. Interactive
    // execution can advance that device clock beyond instruction accounting
    // while the host services an expensive syscall or translation. Catch the
    // scheduler housekeeping clock up to the same absolute point without
    // synthesizing CPU usage or changing thread quanta.
    void synchronize_time(std::uint64_t elapsed_ticks);

    [[nodiscard]] bool contains(XnuThreadId thread) const;
    [[nodiscard]] bool idle_waiter(XnuThreadId thread) const
    {
        const auto found = threads_.find(thread);
        return found != threads_.end() && !found->second.execution_pending &&
            !found->second.host_await && !found->second.wake_pending &&
            found->second.info.state == XnuThreadState::Waiting;
    }
    // The dispatch path needs only a small projection of the accounting record.
    struct DispatchInfo {
        XnuThreadState state;
        bool delivery_blocked;
        std::int32_t scheduled_priority;
        std::optional<std::size_t> bound_processor;
        XnuThreadQosPolicy requested_qos;
    };
    [[nodiscard]] std::optional<DispatchInfo> dispatch_info(XnuThreadId thread) const
    {
        const auto found = threads_.find(thread);
        if (found == threads_.end())
            return std::nullopt;
        const auto& record = found->second;
        const auto& info = record.info;
        return DispatchInfo { info.state, record.suspend_count != 0 || record.execution_pending,
            info.scheduled_priority, info.bound_processor, info.requested_qos };
    }
    // Borrow only while the scheduler is serialized. Use info() for a
    // snapshot including the current stamp, suspension and execution state.
    [[nodiscard]] const XnuThreadSchedulingInfo* find_info(XnuThreadId thread) const
    {
        const auto found = threads_.find(thread);
        return found == threads_.end() ? nullptr : &found->second.info;
    }
    [[nodiscard]] bool is_runnable(XnuThreadId thread) const
    {
        const auto* info = find_info(thread);
        return info && info->state == XnuThreadState::Runnable;
    }
    [[nodiscard]] std::optional<XnuThreadSchedulingInfo> info(
        XnuThreadId thread) const;
    [[nodiscard]] std::optional<XnuThreadStatistics> statistics(
        XnuThreadId thread, std::uint64_t pending_ticks = 0) const;
    using PendingThreadTicksQuery = std::function<std::uint64_t(XnuThreadId)>;
    [[nodiscard]] std::optional<XnuTaskStatistics> task_statistics(
        std::uint32_t process, bool include_live,
        const PendingThreadTicksQuery& pending_ticks = {}) const;
    [[nodiscard]] std::size_t thread_count() const { return threads_.size(); }
    [[nodiscard]] std::size_t processor_count() const
    {
        return processor_run_queues_.size();
    }
    [[nodiscard]] std::size_t runnable_count() const { return runnable_count_; }
    static constexpr std::uint64_t load_average_scale = 2048;
    [[nodiscard]] const std::array<std::uint32_t, 3>& load_average() const noexcept
    {
        return load_average_;
    }
    [[nodiscard]] std::size_t host_await_count() const { return host_await_count_; }
    [[nodiscard]] bool host_continuation_allowed(XnuThreadId thread) const;
    // Host cooperation may use this read-only count to bound one wall-clock
    // scheduling round. It does not alter XNU queue order or policy.
    [[nodiscard]] std::size_t runnable_count_at_or_above_priority(
        std::int32_t priority) const;
    // Process exit can retire a task's host execution pool while unrelated
    // Guest processes remain runnable. Count only this process's Runnable or
    // Running threads so reclamation never depends on global queue activity.
    [[nodiscard]] std::size_t process_runnable_count(
        std::uint32_t process) const;
    // Snapshot only queued siblings. A native group may already have
    // reserved its leader, which still counts as runnable for accounting.
    void queued_threads_by_age(std::uint32_t process,
        std::vector<XnuThreadId>& result) const;
    // Return the oldest runnable thread for a process without changing any
    // Guest scheduling state.  Interactive display completion uses this only
    // inside a bounded host-side callback lease to let a blocked callback's
    // same-process dependency make progress.
    [[nodiscard]] std::optional<XnuThreadId> oldest_runnable_thread(
        std::uint32_t process,
        std::optional<XnuThreadId> excluded = std::nullopt) const;
    [[nodiscard]] std::optional<XnuThreadId> oldest_runnable_thread(
        std::span<const std::uint32_t> processes,
        std::optional<XnuThreadId> excluded = std::nullopt) const;
    [[nodiscard]] std::optional<XnuThreadId> oldest_runnable_thread(
        std::span<const XnuThreadId> candidates) const;
    // An indexed set of many provider PIDs can probe the shorter global
    // age list. Include pending records just like oldest_runnable_thread.
    template<class Contains>
    [[nodiscard]] std::optional<XnuThreadId> oldest_runnable_matching(
        Contains contains, std::optional<XnuThreadId> excluded = {}) const
    {
        for (auto* item = age_order_.first; item; item = item->age.next)
            if (item->id != excluded && contains(item->id.process))
                return item->id;
        return {};
    }
    // A bounded foreground handoff can depend on a lower-priority worker in
    // another task. Query FIFO runnable age without changing guest priority,
    // quantum, queue membership or eligibility.
    [[nodiscard]] std::optional<XnuThreadId> oldest_runnable_thread_except(
        std::optional<XnuThreadId> excluded = std::nullopt) const;
    // Host role dispatch uses the process's own XNU ordering: highest
    // scheduled priority first, realtime deadline next, then FIFO age.
    [[nodiscard]] std::optional<XnuThreadId>
    highest_priority_runnable_thread(std::uint32_t process,
        std::optional<XnuThreadId> excluded = std::nullopt) const;
    [[nodiscard]] std::size_t waiting_count() const;
    [[nodiscard]] std::int32_t highest_runnable_priority() const;
    [[nodiscard]] std::uint64_t scheduler_tick() const
    {
        return scheduler_tick_;
    }

private:
    struct ThreadRecord;
    using ReadyQueue = mcl::intrusive_list<ThreadRecord>;
    struct RealtimeQueueKey {
        std::uint64_t deadline;
        std::uint64_t enqueue_sequence;
        // Map nodes remain stable across rehash. Dequeue always extracts
        // the key before the owning thread record can be erased.
        const ThreadRecord* record;

        bool operator<(const RealtimeQueueKey& other) const;
    };

    using RealtimeQueue = std::set<RealtimeQueueKey>;

    struct RunQueue {
        std::array<ReadyQueue, xnu::scheduler::run_queue_count> queues;
        std::array<std::size_t, xnu::scheduler::run_queue_count> counts { };
        // Realtime queues are ordered by deadline. The list remains the
        // removal index for all priorities; this side index avoids a linear
        // deadline insertion/search on the scheduler hot path.
        RealtimeQueue realtime_order;
        std::array<std::uint32_t, xnu::scheduler::run_queue_count / 32>
            bitmap { };
        std::int32_t high_queue { -1 };
        std::size_t count { };
    };

    static constexpr std::size_t no_usage_index = static_cast<std::size_t>(-1);
    struct Links {
        ThreadRecord* prev {};
        ThreadRecord* next {};
    };
    // The usual enqueue appends in age order. Restore and reprioritization
    // can insert into the interior without disturbing the dispatch queues.
    struct RunnableOrder {
        ThreadRecord* first {};
        ThreadRecord* last {};
        template<Links ThreadRecord::*links, class Before>
        void insert(ThreadRecord& record, Before before);
        template<Links ThreadRecord::*links>
        void erase(ThreadRecord& record);
        std::optional<XnuThreadId> head(Links ThreadRecord::*links,
            std::optional<XnuThreadId> excluded) const;
    };
    // The map node survives rehash and exec. The rank list contains queued
    // threads only, while the runnable count includes running threads too.
    struct TaskHistory {
        RunnableOrder rank;
        std::size_t runnable_count {};
        std::uint64_t terminated_user_ticks {};
        std::uint32_t context_switches {};
    };
    struct ThreadRecord : mcl::intrusive_list_node<ThreadRecord> {
        // Keep the candidate identity and dispatch flags next to the FIFO links.
        XnuThreadId id;
        std::uint64_t enqueue_sequence { };
        bool queued { };
        // Includes published JIT reservations. A hold can change visible
        // state before the carrier reports whether it entered the CPU.
        bool execution_pending { };
        // A partially used quantum stays at the queue head.
        bool front_continuation { };
        std::int32_t queued_priority { };
        XnuThreadSchedulingInfo info;
        std::int32_t importance { };
        std::int32_t legacy_daemon_saved_importance { };
        bool legacy_daemon_background { };
        std::int32_t legacy_base_priority { };
        XnuTaskQosPolicy task_qos;
        XnuSchedulerLoad::Bucket load_bucket { XnuSchedulerLoad::Bucket::Fixed };
        XnuRealtimePolicy realtime_policy;
        std::uint64_t execution_token { };
        // Enqueue and FIFO age comparisons also update both intrusive
        // indices. Keep their keys, links and task pointer together.
        std::uint64_t runnable_enqueue_sequence { };
        Links age, rank;
        TaskHistory* task {};
        std::optional<std::size_t> queued_processor;
        std::chrono::steady_clock::time_point enqueued_at;
        std::uint64_t runnable_generation { };
        std::optional<RealtimeQueueKey> realtime_queue_key;
        std::optional<std::uint32_t> priority_usage_shift;
        std::optional<std::uint64_t> depression_deadline;
        std::uint32_t suspend_count { };
        std::array<std::uint32_t,
            static_cast<std::size_t>(XnuThreadSuspension::CpuLimit) + 1> suspension_counts { };
        std::uint64_t user_ticks { };
        bool resume_runnable { };
        bool wake_pending { };
        bool host_await { };
        bool host_resume_allowed { };
        std::int32_t failsafe_saved_base_priority { };
        bool failsafe_saved_timeshare { };
        bool failsafe_saved_realtime { };
        std::size_t usage_index { no_usage_index };
        RealtimeQueue::node_type realtime_node;
        void index_rank();
        void refresh_rank();
    };

    using ThreadMap = std::unordered_map<XnuThreadId, ThreadRecord, XnuThreadIdHash>;

    [[nodiscard]] const TaskHistory* find_task_history(std::uint32_t pid) const
    {
        if (pid < task_history_direct_.size())
            return task_history_direct_[pid];
        const auto found = task_history_.find(pid);
        return found == task_history_.end() ? nullptr : &found->second;
    }

    static QueueCandidate queue_candidate(const ThreadRecord& record)
    {
        return { record.id, record.info.scheduled_priority, record.info.realtime_deadline,
            record.enqueue_sequence, record.info.realtime, record.front_continuation,
            record.info.bound_processor.has_value() };
    }

    const ThreadRecord* queued_pick(XnuThreadId preferred) const
    {
        if (age_order_.first && age_order_.first->id == preferred)
            return age_order_.first;
        if (preferred.process < task_history_direct_.size()) {
            const auto* task = task_history_direct_[preferred.process];
            if (task && task->rank.first && task->rank.first->id == preferred)
                return task->rank.first;
        }
        const auto found = threads_.find(preferred);
        return found != threads_.end() && found->second.queued ? &found->second : nullptr;
    }

    template<class Visit>
    void visit_candidates(Visit visit, std::size_t queue_limit,
        std::optional<XnuThreadId> preferred) const
    {
        if (runnable_count_ <= 1U) {
            const auto* only = age_order_.first;
            if (only && (queue_limit || preferred == only->id))
                visit(*only);
            return;
        }
        const ThreadRecord* pick = nullptr;
        if (preferred) {
            // Policy commonly selects the task's highest-ranked runnable
            // thread. The rank list contains queued records only. A different
            // hint (or a large pid) still uses the exact thread lookup.
            pick = queued_pick(*preferred);
            if (pick && visit(*pick))
                return;
        }
        if (!queue_limit)
            return;
        auto local = runnable_count_ - processor_set_run_queue_.count;
        if (local) {
            for (const auto& queue : processor_run_queues_) {
                if (!queue.count)
                    continue;
                if (scan_queue(queue, queue_limit, pick, visit))
                    return;
                local -= queue.count;
                if (!local)
                    break;
            }
        }
        const auto& queue = processor_set_run_queue_;
        if (!queue.count || (queue.count == 1 && pick && !pick->queued_processor))
            return;
        // Native refills usually exhaust several ordinary priority bands.
        // Local queues are already consumed. Walk only populated shared
        // FIFOs, without a per-record realtime test or speculative counter.
        if (queue_limit >= queue.count && queue.high_queue < xnu::scheduler::realtime_queue_priority) {
            auto priority = static_cast<std::size_t>(queue.high_queue);
            auto left = queue.count;
            for (;;) {
                for (const auto& record : queue.queues[priority])
                    if (&record != pick && visit(record))
                        return;
                left -= queue.counts[priority];
                if (!left)
                    return;
                priority = next_priority(queue, priority);
            }
        }
        scan_queue(queue, queue_limit, pick, visit);
    }

    static std::size_t next_priority(const RunQueue& queue, std::size_t priority)
    {
        auto word = priority / 32U;
        auto bits = queue.bitmap[word] & ((std::uint32_t { 1 } << (priority % 32U)) - 1U);
        while (!bits)
            bits = queue.bitmap[--word];
        return word * 32U + static_cast<unsigned>(std::bit_width(bits) - 1);
    }

    // The preferred record is extra to each queue's speculative budget.
    // A true visitor result stops at the first eligible record.
    template<class Match>
    static const ThreadRecord* scan_queue(const RunQueue& queue, std::size_t remaining,
        const ThreadRecord* preferred, Match match)
    {
        if (!queue.count)
            return nullptr;
        if (!queue.realtime_order.empty()) {
            for (const auto& key : queue.realtime_order) {
                if (key.record == preferred)
                    continue;
                if (match(*key.record))
                    return key.record;
                if (!--remaining)
                    return nullptr;
            }
            if (queue.count == queue.realtime_order.size())
                return nullptr;
        }
        // high_queue already identifies the first FIFO. Most searches end
        // there, without decoding a bitmap or scanning trailing empty words.
        auto priority = static_cast<std::size_t>(queue.high_queue);
        auto left = queue.count;
        for (;;) {
            const auto count = queue.counts[priority];
            if (priority != xnu::scheduler::realtime_queue_priority ||
                count != queue.realtime_order.size()) {
                for (const auto& record : queue.queues[priority]) {
                    if (&record == preferred || (priority >= xnu::scheduler::realtime_queue_priority &&
                            record.realtime_queue_key))
                        continue;
                    if (match(record))
                        return &record;
                    if (!--remaining)
                        return nullptr;
                }
            }
            left -= count;
            if (!left)
                return nullptr;
            priority = next_priority(queue, priority);
        }
    }

    template<class Match>
    const ThreadRecord* matching_record(std::size_t processor, std::size_t limit,
        Match match, bool include_global = true) const
    {
        if (processor >= processor_run_queues_.size() || !limit)
            return nullptr;
        const auto* local = scan_queue(processor_run_queues_[processor], limit, nullptr, match);
        if (!include_global)
            return local;
        const auto* global = scan_queue(processor_set_run_queue_, limit, nullptr, match);
        if (!local || !global)
            return local ? local : global;
        // Keep an equal ordinary unbound peer available for a later lane.
        if (!local->info.realtime && !global->info.realtime &&
            local->info.scheduled_priority == global->info.scheduled_priority)
            return local;
        return candidate_is_better(queue_candidate(*local), queue_candidate(*global)) ? local : global;
    }

    enum class QueuePosition { Front, Back, Restore };
    enum class Selection { Immediate, Native, Reserve };

    static std::int32_t clamp_priority(std::int32_t priority);
    [[nodiscard]] XnuPreemption evaluate_preemption(const XnuThreadSchedulingInfo* current,
        std::size_t processor, std::span<const XnuScheduledSlice> completed_lanes, bool* equal_peer) const;
    static std::uint32_t priority_usage_shift(
        std::uint64_t scheduler_tick_ticks);
    static void begin_runnable_generation(ThreadRecord& record);
    [[nodiscard]] static bool is_runnable_state(XnuThreadState state);
    void transition_state(ThreadRecord& record, XnuThreadState state);
    void retire_thread(ThreadMap::iterator iterator, std::uint64_t pending_ticks);
    void make_record_runnable(ThreadRecord& record);
    void block_record(ThreadRecord& record);
    void apply_base_priority(ThreadRecord& record, std::int32_t priority);
    void apply_precedence(ThreadRecord& record, std::int32_t task_priority,
        std::int32_t importance);
    void apply_timeshare(ThreadRecord& record, bool timeshare);
    bool apply_realtime(ThreadRecord& record, std::uint64_t period_ticks,
        std::uint64_t computation_ticks, std::uint64_t constraint_ticks, bool preemptible);
    void release_processor_context(const ThreadRecord& record);
    void install_processor_context(const ThreadRecord& record, std::size_t processor);
    [[nodiscard]] std::optional<XnuScheduledSlice> choose_next_for_execution(
        std::size_t processor, std::optional<XnuThreadId> preferred, Selection selection);
    void dispatch_slice(ThreadRecord& record, std::size_t processor, bool native);
    ThreadRecord* reserved_record(const XnuScheduledSlice& slice);
    void finish_host_await(ThreadRecord& record);
    void enqueue(ThreadRecord& record, QueuePosition position);
    void remove_from_queue(XnuThreadId thread, ThreadRecord& record);
    void index_depression(XnuThreadId thread, const ThreadRecord& record);
    void unindex_depression(XnuThreadId thread, const ThreadRecord& record);
    void index_failsafe(XnuThreadId thread, const ThreadRecord& record);
    void unindex_failsafe(XnuThreadId thread, const ThreadRecord& record);
    void unindex_thread(const ThreadRecord& record);
    [[nodiscard]] std::optional<QueueCandidate> candidate_for_queue(
        const RunQueue& run_queue, bool local) const;
    [[nodiscard]] RunQueue* selected_run_queue(std::size_t processor);
    [[nodiscard]] const RunQueue* selected_run_queue(
        std::size_t processor) const;
    [[nodiscard]] ThreadRecord& peek_highest(RunQueue& run_queue);
    [[nodiscard]] const ThreadRecord& peek_highest(const RunQueue& run_queue) const;
    static void refresh_high_queue(RunQueue& run_queue);
    void advance_scheduler_time(std::uint64_t consumed_ticks);
    void age_priorities(std::uint64_t elapsed_ticks);
    void track_usage(ThreadRecord& record);
    void untrack_usage(ThreadRecord& record);
    void expire_depressions();
    void restore_depression(XnuThreadId thread, ThreadRecord& record);
    void recompute_priority(XnuThreadId thread, ThreadRecord& record);
    [[nodiscard]] std::uint64_t quantum_for(const ThreadRecord& record) const;
    [[nodiscard]] std::optional<std::uint32_t>
    processor_set_priority_shift(const ThreadRecord& record) const;
    void apply_failsafe(XnuThreadId thread, ThreadRecord& record);
    void release_failsafe(XnuThreadId thread, ThreadRecord& record);
    [[nodiscard]] std::uint32_t timeshare_quanta() const;

    RunQueue processor_set_run_queue_;
    std::vector<RunQueue> processor_run_queues_;
    ThreadMap threads_;
    std::unordered_map<std::uint32_t,
        std::unordered_set<XnuThreadId, XnuThreadIdHash>>
        process_threads_;
    std::unordered_map<std::uint32_t, TaskHistory> task_history_;
    std::array<TaskHistory*, 1024> task_history_direct_ {};
    std::unordered_map<std::uint32_t, XnuTaskQosPolicy> task_qos_policies_;
    // Host slices do not imply a native context switch. Track the last guest
    // context installed on each emulated processor until a real wait/hold.
    std::vector<std::optional<XnuThreadId>> processor_contexts_;
    std::set<std::pair<std::uint64_t, XnuThreadId>> depression_order_;
    std::set<std::pair<std::uint64_t, XnuThreadId>> failsafe_order_;
    // Only records with nonzero decaying usage need periodic housekeeping.
    // unordered_map rehashing preserves the addresses of its elements.
    std::vector<ThreadRecord*> usage_records_;
    RunnableOrder age_order_;
    std::size_t runnable_count_ { };
    std::size_t waiting_count_ { };
    std::size_t host_await_count_ { };
    XnuSchedulerLoad scheduler_load_;
    std::array<std::uint32_t, 3> load_average_ { };
    std::uint64_t load_average_sample_tick_ { };
    std::uint64_t quantum_ticks_ { };
    std::uint64_t scheduler_tick_ticks_ { };
    std::uint32_t guest_ticks_per_second_ { };
    std::int32_t minimum_user_priority_ { };
    std::uint64_t minimum_realtime_computation_ticks_ { };
    std::uint64_t maximum_realtime_computation_ticks_ { };
    std::uint32_t priority_usage_shift_ { };
    std::uint64_t elapsed_since_scheduler_tick_ { };
    std::uint64_t elapsed_ticks_ { };
    std::uint64_t realtime_clock_ticks_ { };
    bool external_realtime_clock_ { };
    std::uint64_t scheduler_tick_ { };
    std::uint64_t next_enqueue_sequence_ { };
    std::uint64_t next_execution_token_ { };
    bool dispatch_diagnostics_enabled_ { };
};

} // namespace ilemu
