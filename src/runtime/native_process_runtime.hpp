/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "process.hpp"
#include "execution/native_a32_error.hpp"
#include "execution/native_dispatch.hpp"
#include "foundation/guest_execution_coordinator.hpp"
#include "foundation/execution_memory.hpp"
#include "foundation/output.hpp"
#include "mach/guest_dispatch_policy.hpp"

#include <boost/container/small_vector.hpp>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace ilemu::runtime_detail {

class NativeProcessRuntime {
    static_assert(maximum_guest_threads <= execution::NativeDispatch::capacity);

public:
    enum class Admission { WorkersOnly, DirectWithWorkers };
    enum class DirectPolicy { Disabled, UiOnly, Any };

    static constexpr bool background_peer(unsigned rank, bool realtime)
    {
        return rank < 2 && !realtime;
    }

    static constexpr auto housekeeping_interval = std::chrono::milliseconds { 1 };
    static constexpr bool refill_candidate(bool workers, std::size_t outstanding,
        std::size_t runnable, std::chrono::steady_clock::time_point now,
        std::chrono::steady_clock::time_point last_service)
    {
        return workers && (outstanding || runnable) && now < last_service + housekeeping_interval;
    }

    static constexpr auto checkpoint_interval = std::chrono::milliseconds { 4 };
    static constexpr std::size_t max_host_lanes = 16;
    static constexpr auto compute_checkpoint_interval = execution::NativeDispatch::max_watchdog;
    static constexpr auto headless_stop_poll = std::chrono::milliseconds { 20 };

    NativeProcessRuntime(Output& output, std::size_t processor_count, bool time_turns = false,
        std::size_t host_concurrency = std::thread::hardware_concurrency())
        : output_ { output }, processor_threads_(processor_count),
          timings_(time_turns ? execution::NativeDispatch::capacity : 0),
          host_concurrency_ { std::max<std::size_t>(1, host_concurrency) }
    {
        if (!processor_count || processor_count > maximum_virtual_processors)
            throw std::invalid_argument { "invalid native processor count" };
        const auto width = std::min(host_concurrency_, max_host_lanes);
        dispatch_.reserve(width);
        async_vms_.reserve(2 * width);
        independent_.reserve(2 * width);
        siblings_.reserve(2 * width);
    }

    // No member of the batch may be activated or published before this
    // check. Count retries per batch so SMP cannot strand a reservation.
    [[nodiscard]] bool defer_for_panel(XnuScheduler& scheduler,
        std::span<const XnuScheduledSlice> batch, bool overdue)
    {
        if (!overdue || panel_retries_ >= 2) {
            panel_retries_ = 0;
            return false;
        }
        for (const auto& slice : batch) {
            if (!scheduler.cancel_native_slice(slice))
                throw std::logic_error { "lost native panel reservation" };
        }
        ++panel_retries_;
        return true;
    }

    [[nodiscard]] bool defer_for_panel(XnuScheduler& scheduler,
        const XnuScheduledSlice& slice, bool overdue)
    {
        return defer_for_panel(scheduler, std::span { &slice, 1 }, overdue);
    }

    static constexpr auto panel_reserve = std::chrono::milliseconds { 7 };
    // A warm VSync client needs only the control handoff before the next edge.
    static constexpr auto client_panel_guard = std::chrono::microseconds { 350 };
    static constexpr auto client_commit_window = std::chrono::milliseconds { 14 };

    static constexpr auto direct_guard = std::chrono::microseconds { 1500 };
    static constexpr auto ui_direct_guard = std::chrono::microseconds { 250 };
    static constexpr auto direct_reserve = std::chrono::microseconds { 600 };
    // The native runner rounds its watchdog up to whole milliseconds.
    static constexpr auto worker_reserve = std::chrono::microseconds { 450 };
    static constexpr auto panel_callback_target = std::chrono::milliseconds { 8 };
    static constexpr auto ui_worker_budget = std::chrono::milliseconds { 4 };
    static constexpr auto direct_budget = std::chrono::milliseconds { 1 };
    static constexpr auto boot_direct_budget = std::chrono::milliseconds { 4 };
    static constexpr auto background_direct_budget = std::chrono::microseconds { 500 };

    static constexpr DirectPolicy direct_policy_for(bool boot, bool workers_busy, bool completed,
        std::chrono::steady_clock::duration panel_slack)
    {
        // Away from the edge, a warm boot owner can run until the first
        // refill checkpoint even if a worker has just published a result.
        if (boot && completed && panel_slack <= direct_guard)
            return DirectPolicy::Disabled;
        if (!workers_busy && !completed && panel_slack > direct_guard)
            return DirectPolicy::Any;
        return panel_slack >= ui_direct_guard ? DirectPolicy::UiOnly : DirectPolicy::Disabled;
    }

    struct BootState {
        using Clock = std::chrono::steady_clock;
        static constexpr auto settle_interval = NativeResidencyPolicy::settle_interval;
        std::optional<Clock::time_point> ui_ready_at;
        bool ui_ready {};

        void observe(Clock::time_point now, bool presented, std::uint64_t submissions, bool display_on)
        {
            // A quiet lock screen can put the panel to sleep before the
            // usual burst of startup frames. No more swaps are due until
            // wake. Keep the real guest-present and settling gates in both cases.
            if (!ui_ready && presented && (!display_on || submissions >= 15)) {
                ui_ready_at = now;
                ui_ready = true;
            }
        }

        bool maintenance_allowed(Clock::time_point now, bool interacting,
            std::optional<Clock::time_point> panel) const
        {
            return ui_ready && NativeResidencyPolicy::boot_settled(now, ui_ready_at) &&
                !interacting && (!panel || *panel > now + panel_reserve);
        }
    };

    static constexpr std::size_t boot_provider_limit = 32;

    // The growing FIFO is also the visited set. Bound provider lookups by
    // unique tasks, so a narrow RPC chain can extend beyond three servers.
    template<class Query>
    static void collect_boot_cohort(std::span<const std::uint32_t> roots,
        std::vector<std::uint32_t>& cohort, Query&& providers)
    {
        cohort.assign(roots.begin(), roots.end());
        const auto limit = roots.size() + boot_provider_limit;
        for (std::size_t first = 0; first < cohort.size(); ++first) {
            for (auto pid : providers(cohort[first])) {
                if (std::ranges::find(cohort, pid) != cohort.end())
                    continue;
                cohort.push_back(pid);
                if (cohort.size() == limit)
                    return;
            }
        }
    }

    // Query only the original providers. Keep the additions separate until
    // all borrowed ranges into the direct provider list have expired.
    template<class Query>
    static void extend_provider_hop(std::vector<std::uint32_t>& providers, Query&& query)
    {
        constexpr std::size_t limit = 16;
        boost::container::small_vector<std::uint32_t, limit> visited, additional;
        for (const auto sender : providers) {
            if (std::ranges::find(visited, sender) != visited.end())
                continue;
            visited.push_back(sender);
            for (const auto pid : query(sender)) {
                if (std::ranges::find(providers, pid) != providers.end() ||
                    std::ranges::find(additional, pid) != additional.end())
                    continue;
                additional.push_back(pid);
                if (additional.size() == limit)
                    break;
            }
            if (visited.size() == limit || additional.size() == limit)
                break;
        }
        providers.insert(providers.end(), additional.begin(), additional.end());
    }

    // Local sequence numbers are unrelated across connections. Match the
    // physical edge, even after either notification leaves its Mach queue.
    template<class Snapshot>
    static auto shared_pulse_deadline(const Snapshot& panel,
        const typename Snapshot::Pulse& client, std::chrono::steady_clock::time_point now,
        std::chrono::milliseconds budget = std::chrono::milliseconds { 6 })
        -> std::optional<std::chrono::steady_clock::time_point>
    {
        using namespace std::chrono;
        const auto match = [&](const auto& pulse) -> std::optional<steady_clock::time_point> {
            if (!client.edge || pulse.edge != client.edge)
                return {};
            // A coalesced notification keeps its queue age for fairness,
            // but the shared-edge budget starts at the represented pulse.
            const auto end = std::min(std::max(client.queued, client.refreshed),
                std::max(pulse.queued, pulse.refreshed)) + budget;
            return now < end ? std::optional { end } : std::nullopt;
        };
        if (auto end = match(panel.pending_pulse))
            return end;
        for (const auto& frame : panel.inflight)
            if (auto end = match(frame.pulse))
                return end;
        return {};
    }

    template<class Snapshot>
    static bool current_callback_hint(const Snapshot& panel, std::chrono::steady_clock::time_point now)
    {
        // Copyout can retire the queue entry before the guest enters NotifyFunc.
        const auto& pulse = panel.pending_pulse;
        return panel.callback_pending && (panel.queued_at || pulse.edge) &&
            now - std::max(panel.queued_at.value_or(pulse.queued), pulse.refreshed) < std::chrono::milliseconds { 12 };
    }

    // Urgency can extend a live receiver or in-flight frame, never the
    // historical NotifyFunc processor from a previous pulse.
    template<class Snapshot, class Prefer>
    static void prefer_panel(const Snapshot& panel, std::uint32_t scanout,
        std::chrono::steady_clock::time_point frame_now, Prefer&& prefer, bool urgent = false)
    {
        prefer(scanout, panel.preceding_receiver);
        if (panel.queued_at && (urgent ||
                frame_now - std::max(*panel.queued_at, panel.pending_pulse.refreshed) < std::chrono::milliseconds { 12 }))
            prefer(scanout, panel.dependency);
        if (current_callback_hint(panel, frame_now))
            prefer(scanout, panel.callback);
        for (const auto& frame : panel.inflight)
            if (urgent || frame_now - frame.started < std::chrono::milliseconds { 12 })
                prefer(scanout, frame.processor);
    }

    // Serial callers can yield to a sibling. A direct native owner instead
    // needs an exact, reservable thread that can run alongside its VM.
    template<class Eligible = std::nullptr_t>
    static bool has_runnable_peer(const XnuScheduler& scheduler,
        const GuestDispatchObservation& hint, Eligible eligible = {})
    {
        if (!scheduler.runnable_count())
            return false;
        const auto ready = [&](const std::optional<XnuThreadId>& thread) {
            if (!thread)
                return false;
            if constexpr (std::is_same_v<Eligible, std::nullptr_t>) {
                return scheduler.is_runnable(*thread);
            } else {
                const auto info = scheduler.dispatch_info(*thread);
                return info && info->state == XnuThreadState::Runnable && !info->delivery_blocked &&
                    eligible(*thread, info->bound_processor);
            }
        };
        return (hint.realtime_notification_pending &&
                   (ready(hint.realtime_receiver_thread) || ready(hint.realtime_callback_thread))) ||
            (hint.realtime_inflight && ready(hint.realtime_inflight_thread)) ||
            ready(hint.frame_preference_thread) || ready(hint.frame_dependency_thread) ||
            ready(hint.frame_continuation_thread) || ready(hint.input_target_thread) ||
            ready(hint.queued_input_thread) || ready(hint.ipc_dependency_thread);
    }

    // A local exclusive reservation belongs to the virtual processor.
    // Returning to an older processor after migration is also a switch.
    bool switch_thread(XnuThreadId thread, std::size_t processor, bool parallel) noexcept
    {
        auto& previous = processor_threads_[processor];
        // Software assists still share the virtual processor's exclusive
        // state, even when each Mach slot has its own Linux thread.
        if (parallel) {
            previous.reset();
            forget_thread(thread);
            return true;
        }
        if (previous == thread)
            return false;
        forget_thread(thread);
        previous = thread;
        return true;
    }

    void forget_thread(XnuThreadId thread) noexcept
    {
        const auto previous = std::find(
            processor_threads_.begin(), processor_threads_.end(), thread);
        if (previous != processor_threads_.end())
            previous->reset();
    }

    static std::uint8_t compute_credit(std::uint8_t credit, bool expired,
        std::uint64_t elapsed, std::uint64_t exits, bool svc = false) noexcept
    {
        // Runner exits already include the final SVC. Software assists
        // and peer stops may only have a result, with no local exit count.
        if (svc && !exits)
            exits = 1;
        if (expired || (!exits && elapsed >= 500'000) || (exits <= 2 && elapsed >= 1'000'000))
            return std::min<std::uint8_t>(2, credit + 1);
        if (exits >= 4)
            return 0;
        return credit ? static_cast<std::uint8_t>(credit - 1) : 0;
    }

    static std::size_t guest_processors(std::size_t profile, std::size_t host,
        std::optional<std::size_t> requested)
    {
        return requested.value_or(profile >= 2 && profile <= 4
            ? std::clamp<std::size_t>(host / 2, profile, 4) : profile);
    }

    std::size_t peer_search_limit() const { return 2 * std::min(host_concurrency_, max_host_lanes); }
    unsigned direct_rank() const { return direct_rank_; }

    static bool control_available(const Runtime& vm)
    {
        return !vm.worker_processors && !vm.execution_prepare_task && !vm.pending_exec &&
            !vm.event_delivery_pending && vm.memory;
    }

    static bool direct_ready(const Runtime& vm)
    {
        return control_available(vm) && vm.memory->native_runner_state_atomic() == NativeRunnerState::Attached;
    }

    // Image identity is stable between configure/exec and retirement. Keep
    // live references to exit and donation state: a remote exit or boost
    // must be visible even before the next task-policy refresh.
    struct DispatchTask {
        const Runtime* owner {};
        const bool* exited {};
        const xnu::ipc::TaskImportance* importance {};
        bool system_ui {};
    };
    void cache_task(const Runtime& vm)
    {
        const auto& task = vm.kernel->process();
        if (task.pid < tasks_.size())
            tasks_[task.pid] = { &vm, &task.exited, task.execution_policy->importance().get(),
                vm.kernel->system_ui_process() };
    }
    void forget_task(std::uint32_t pid)
    {
        if (pid < tasks_.size())
            tasks_[pid] = {};
    }
    [[nodiscard]] DispatchTask dispatch_task(const Runtime& vm, std::uint32_t pid) const
    {
        if (pid < tasks_.size() && tasks_[pid].owner == &vm)
            return tasks_[pid];
        const auto& task = vm.kernel->process();
        return { &vm, &task.exited, task.execution_policy->importance().get(), vm.kernel->system_ui_process() };
    }
    struct Placement {
        unsigned rank;
        bool ui_worker;
    };

    // Use the policy's exact pick if available. A busy VM may still have
    // runnable siblings at the head of every virtual processor queue.
    template<class Eligible, class Score, class Busy = std::nullptr_t, class UiWorker = std::nullptr_t,
        class FastOnly = std::nullptr_t>
    Admission admit_async(XnuScheduler& scheduler, std::optional<XnuThreadId>& handoff,
        GuestDispatchPolicy& policy, const GuestDispatchObservation& observation,
        const RuntimeIndex& index, std::vector<XnuScheduledSlice>& batch,
        std::size_t available_lanes, Eligible eligible, Score score, Busy&& busy = {},
        std::span<Runtime*> owners = {}, bool native_mode = true, bool workers_idle = true,
        unsigned max_peer_rank = 3, bool reserve_lane = false,
        std::optional<XnuThreadId> urgent = {}, std::size_t fast_lanes = SIZE_MAX,
        bool isolated = false, bool interactive_demand = false, DirectPolicy direct_policy = DirectPolicy::Any,
        bool launching = false, bool boot_priority = false,
        std::span<const XnuThreadId> display_deliveries = {}, const Runtime* panel_owner = nullptr,
        UiWorker ui_worker = {}, std::optional<XnuThreadId> client_direct = {}, FastOnly fast_only = {},
        std::size_t background_slots = SIZE_MAX)
    {
        const auto prefix = batch.size();
        auto mode = Admission::WorkersOnly;
        const bool uniprocessor = native_mode && processor_threads_.size() == 1;
        // Runner attachment is worker work, including a post-boot restart.
        const bool panel_ready = native_mode && panel_owner && direct_ready(*panel_owner);
        // Visit the exact post-swap client first, even with no free workers.
        // An urgent panel always retains its independent control reservation.
        if (!native_mode || panel_ready || prefix)
            client_direct.reset();
        const bool may_direct = native_mode && !prefix && (!uniprocessor || workers_idle) &&
            (panel_ready || client_direct || direct_policy != DirectPolicy::Disabled);
        if (prefix >= max_host_lanes || (!available_lanes && !may_direct) ||
            (uniprocessor && !workers_idle) || !scheduler.runnable_count())
            return mode;
        if (native_mode)
            dispatch_.clear();
        // Slot zero adds capacity only after a direct reservation succeeds.
        auto free_lanes = available_lanes;
        fast_lanes = std::min(fast_lanes, available_lanes);
        // One occupied worker does not mean the fast cluster is saturated.
        // Leave proven compute on a worker when all queued threads fit
        // there, so control can keep servicing launches and IPC wakeups.
        const auto runnable = scheduler.runnable_count();
        const bool boot_compute = boot_priority && (!fast_lanes || (!workers_idle && runnable > fast_lanes));
        auto slow_lanes = isolated ? available_lanes - fast_lanes : 0U;
        // Independent VMs may share a processor. Return owners in batch order
        // so the session can prepare each reservation without another lookup.
        std::array<Runtime*, max_host_lanes> scratch;
        auto selected = owners.empty() ? std::span<Runtime*> { scratch } : owners;
        const auto required = prefix + std::min(free_lanes + may_direct, max_host_lanes);
        if (selected.size() < std::min(max_host_lanes, required))
            throw std::logic_error { "native reservation storage too small" };
        if (handoff && !scheduler.is_runnable(*handoff))
            handoff.reset();
        auto preferred = handoff;
        // Boot and protected frames keep a soft FIFO hint. Only an idle
        // refill can promote it above placement ranks or borrow a Gold lane.
        // An idle RPC provider can remain urgent indefinitely. Only live
        // frame work needs to exclude the bounded age grant.
        const bool idle_fairness = native_mode && !boot_priority && !observation.protect_native &&
            !client_direct && display_deliveries.empty();
        const bool protected_lanes = native_mode && isolated && !boot_priority && observation.protect_native;
        const bool track_fifo = idle_fairness || protected_lanes;
        bool mandatory_fairness = false;
        if (native_mode || !preferred) {
            const auto pick = policy.choose_native_thread(scheduler, observation,
                track_fifo ? &mandatory_fairness : nullptr);
            if (!preferred)
                preferred = pick;
        }
        if (!may_direct && reserve_lane && free_lanes == 1 && !urgent && !mandatory_fairness)
            return mode;
        static_assert(maximum_virtual_processors == 64);
        // Every session CpuCluster and its monitor range are constructed
        // with this same processor count. A free bit is a free JIT slot.
        const auto processors = processor_threads_.size();
        const auto all_processors = UINT64_MAX >> (maximum_virtual_processors - processors);
        const auto needs_recovery = [native_mode](const Runtime& vm, XnuThreadId thread) {
            return !native_mode && vm.empty_cooperations[thread.thread] >= 3;
        };
        const auto has_credit = [native_mode](const Runtime& vm, XnuThreadId thread) {
            // Initial credit alone is not evidence of sustained compute.
            return vm.native_compute_credits[thread.thread] >= (native_mode ? 2U : 3U);
        };
        const auto panel_pid = panel_ready && may_direct ? panel_owner->kernel->process().pid : 0U;
        const bool control_only = native_mode && !available_lanes && direct_policy == DirectPolicy::Disabled;
        std::optional<XnuThreadId> mandatory;
        const bool limited_background = protected_lanes && background_slots != SIZE_MAX;
        const bool age_turn = limited_background && silver_turns_ >= 3;
        bool order_by_age = false;
        const auto provider = [&](XnuThreadId thread) {
            return native_mode && observation.ipc_dependency_thread &&
                observation.ipc_dependency_thread->process == thread.process;
        };
        const auto better = [&](const AsyncCandidate& a, const AsyncCandidate& b) {
            if (mandatory && (a.queue.thread == mandatory) != (b.queue.thread == mandatory))
                return a.queue.thread == mandatory;
            if (panel_pid) {
                const bool panel_a = a.queue.thread.process == panel_pid;
                const bool panel_b = b.queue.thread.process == panel_pid;
                if (panel_a != panel_b)
                    return panel_a;
                if (panel_a && (a.queue.thread == observation.frame_preference_thread) !=
                        (b.queue.thread == observation.frame_preference_thread))
                    return a.queue.thread == observation.frame_preference_thread;
            }
            if (client_direct && (a.queue.thread == client_direct) != (b.queue.thread == client_direct))
                return a.queue.thread == client_direct;
            if (urgent && (a.queue.thread == urgent) != (b.queue.thread == urgent))
                return a.queue.thread == urgent;
            // Preserve the exact receiver in each VM even when the other
            // display owner won the first lane on this pulse.
            if (a.delivery != b.delivery)
                return a.delivery;
            // Slot zero is the only direct slot. A cold worker-only leader
            // must not take it ahead of a ready boot root or RPC provider.
            if (a.boot_direct != b.boot_direct)
                return a.boot_direct;
            // Only reorder independent background leaders on a bounded
            // Silver turn. A blocked oldest leader must not prevent the
            // next oldest one from receiving its turn.
            if (limited_background) {
                const bool left = background_peer(a.rank, a.queue.realtime);
                const bool right = background_peer(b.rank, b.queue.realtime);
                if (left != right)
                    return !left;
                if (left && order_by_age) {
                    if ((a.queue.thread == observation.realtime_yielded_thread) !=
                        (b.queue.thread == observation.realtime_yielded_thread))
                        return b.queue.thread == observation.realtime_yielded_thread;
                    return async_vms_[a.vm].leader_age < async_vms_[b.vm].leader_age;
                }
            }
            if ((a.queue.thread == preferred) != (b.queue.thread == preferred))
                return a.queue.thread == preferred;
            if (provider(a.queue.thread) != provider(b.queue.thread))
                return provider(a.queue.thread);
            if (a.ui_worker != b.ui_worker)
                return a.ui_worker;
            if (!boot_priority && isolated && (a.rank >= 3) != (b.rank >= 3))
                return a.rank >= 3;
            if (a.rank != b.rank)
                return a.rank > b.rank;
            return XnuScheduler::candidate_is_better(a.queue, b.queue);
        };
        async_vms_.clear();
        // Validate retained indices against this batch's populated prefix.
        // No clearing a PID table on every refill, and no pointer survives
        // vector growth or a PID being reused by another runtime.
        const auto vm_index = [&](std::uint32_t pid) {
            auto& head = async_heads_[pid % async_heads_.size()];
            if (head > async_vms_.size())
                head = 0;
            for (auto i = head; i; i = async_vms_[i - 1].previous) {
                const auto key = async_vms_[i - 1].pid;
                if (key == pid)
                    return i - 1;
                if (key % async_heads_.size() != pid % async_heads_.size()) {
                    head = 0;
                    break;
                }
            }
            auto& state = async_vms_.emplace_back();
            state.pid = pid;
            state.previous = head;
            head = async_vms_.size();
            auto* vm = index.find(pid);
            state.runtime = vm;
            if (!vm || (native_mode ? *dispatch_task(*vm, pid).exited : vm->kernel->process().exited)) {
                state.occupied = all_processors;
                return async_vms_.size() - 1;
            }
            state.shareable = native_mode
                ? !vm->pending_exec && !vm->event_delivery_pending
                : processors > 1 && vm->can_share_jit();
            state.occupied = vm->worker_processors;
            if constexpr (std::is_invocable_v<Busy&, const Runtime&, std::size_t>) {
                // Retain the per-processor predicate interface for callers
                // without a precomputed mask, including an empty function.
                const auto has_predicate = [&] {
                    if constexpr (requires { static_cast<bool>(busy); })
                        return static_cast<bool>(busy);
                    return true;
                };
                if (has_predicate())
                    for (std::size_t i = 0; i < processors; ++i)
                        if (busy(*vm, i))
                            state.occupied |= std::uint64_t { 1 } << i;
            } else if constexpr (!std::is_same_v<std::remove_cvref_t<Busy>, std::nullptr_t>) {
                state.occupied |= busy(*vm) & all_processors;
            }
            return async_vms_.size() - 1;
        };
        // A caller may already own reservations. Account for that prefix
        // once, before the candidate walk and any changes to the batch.
        std::size_t count = 0;
        for (const auto& slice : batch) {
            auto& state = async_vms_[vm_index(slice.thread.process)];
            auto* vm = state.runtime;
            if (!vm || slice.processor >= processors || slice.thread.thread >= maximum_guest_threads)
                return mode;
            selected[count++] = vm;
            state.occupied |= std::uint64_t { 1 } << slice.processor;
            if (!native_mode && (vm->pending_exec || needs_recovery(*vm, slice.thread)))
                return mode;
            if (!has_credit(*vm, slice.thread))
                state.shareable = false;
        }
        const auto placeable = [&](const Runtime& vm, unsigned rank) {
            if constexpr (std::is_invocable_r_v<bool, Eligible&, const Runtime&, unsigned>)
                return eligible(vm, rank);
            else
                return eligible(vm);
        };
        if (mandatory_fairness) {
            mandatory = scheduler.oldest_native_candidate(observation.realtime_yielded_thread,
                [&](XnuThreadId thread) {
                    auto& state = async_vms_[vm_index(thread.process)];
                    const auto* vm = state.runtime;
                    if (!vm || state.occupied || vm->task_suspended || thread.thread >= maximum_guest_threads ||
                        vm->execution_prepare_task || vm->event_delivery_pending ||
                        (vm->pending_exec && vm->pending_exec->processor != thread.thread) ||
                        (!available_lanes && (has_credit(*vm, thread) || !direct_ready(*vm))))
                        return false;
                    // The idle age grant has no protected frame barrier.
                    if (state.eligibility == AsyncVm::Eligibility::Blocked || !placeable(*vm, 0)) {
                        state.eligibility = AsyncVm::Eligibility::Blocked;
                        return false;
                    }
                    return true;
                });
            if (mandatory)
                preferred = mandatory;
        }

        auto first = client_direct ? client_direct : urgent ? urgent : preferred;
        const bool exact_panel = panel_pid && observation.frame_preference_thread &&
            observation.frame_preference_thread->process == panel_pid;
        if (exact_panel)
            first = observation.frame_preference_thread;
        if (mandatory)
            first = mandatory;
        const auto can_direct = [&](const AsyncCandidate& candidate, const AsyncVm& state) {
            if (!may_direct || count || state.occupied)
                return false;
            const auto* vm = state.runtime;
            const auto thread = candidate.queue.thread;
            return (panel_ready && vm == panel_owner) ||
                (thread == client_direct && direct_ready(*vm)) ||
                (thread == mandatory && !available_lanes && !has_credit(*vm, thread) && direct_ready(*vm)) ||
                ((!candidate.ui_worker || boot_priority) && direct_policy != DirectPolicy::Disabled &&
                    (!has_credit(*vm, thread) || (boot_compute && candidate.rank >= 4)) &&
                    (!isolated || !interactive_demand || candidate.rank >= 3 || candidate.queue.realtime) &&
                    (candidate.rank >= 3 || (workers_idle && direct_policy == DirectPolicy::Any)) &&
                    direct_ready(*vm));
        };
        const bool single_jit = batch.empty() && !native_mode && free_lanes == 1;
        const bool only_panel = control_only && panel_pid && !mandatory;
        bool stopped_early = false;
        const auto reserve = [&](std::size_t queue_limit, bool allow_shortcut) {
            independent_.clear();
            siblings_.clear();
            order_by_age = false;
            std::size_t settled = 0;
            const Runtime* fixed_direct = nullptr;
            const bool last_reserved = free_lanes == 1 && reserve_lane && urgent && urgent != first;
            const auto consider = [&](const auto& queue, auto bound, std::uint64_t age) {
                // Only a mandatory turn may displace a control-only panel.
                if (control_only && panel_pid && queue.thread.process != panel_pid && queue.thread != mandatory)
                    return false;
                if ((bound && *bound >= processors) || queue.thread.thread >= maximum_guest_threads)
                    return false;
                const auto i = vm_index(queue.thread.process);
                auto& state = async_vms_[i];
                const auto* vm = state.runtime;
                if (!vm || state.eligibility == AsyncVm::Eligibility::Blocked || state.occupied == all_processors)
                    return only_panel;
                if (vm == fixed_direct)
                    return false;
                // Only the image owner may consume the synthetic exec boundary.
                if (vm->pending_exec && vm->pending_exec->processor != queue.thread.thread)
                    return false;
                // Let existing workers drain instead of refilling around a
                // sibling waiting for a serial progress step.
                if (needs_recovery(*vm, queue.thread))
                    state.shareable = false;
                const bool delivery = !display_deliveries.empty() &&
                    std::ranges::find(display_deliveries, queue.thread) != display_deliveries.end();
                // A pending callback needs to reach the next serial boundary
                // without quiescing a newly admitted compute sibling.
                if (!state.occupied && (delivery || (queue.thread == preferred && !has_credit(*vm, queue.thread))))
                    state.shareable = false;
                if (!native_mode && !delivery && !state.shareable && state.leader != SIZE_MAX &&
                    independent_[state.leader].queue.thread == preferred)
                    return false;
                // An occupied VM can only supply a sibling on a free
                // processor. Defer the lane walk and task policy until then.
                if (state.occupied && (control_only || !state.shareable ||
                        !has_credit(*vm, queue.thread) ||
                        (bound && (state.occupied & (std::uint64_t { 1 } << *bound))) ||
                        (native_mode && std::popcount(state.occupied) >= 8)))
                    return false;
                // Check placement and score once per PID, including misses
                // and the unbounded retry. Thread-level exclusions stay above.
                if (state.eligibility == AsyncVm::Eligibility::Unknown) {
                    // Native ranks also determine physical placement. A lone
                    // preferred JIT thread needs no peer comparison.
                    const auto rank_siblings = [&] {
                        return state.shareable && !single_jit && scheduler.process_runnable_count(state.pid) > 1;
                    };
                    if (native_mode || (max_peer_rank && (queue.thread != preferred || rank_siblings()))) {
                        if constexpr (std::is_invocable_r_v<Placement, Score&, const Runtime&, std::uint32_t>) {
                            const auto placement = score(*vm, state.pid);
                            state.ui_worker = placement.ui_worker;
                            state.rank = placement.rank;
                        } else {
                            state.rank = score(*vm);
                        }
                    }
                    if constexpr (!std::is_same_v<UiWorker, std::nullptr_t>)
                        state.ui_worker = native_mode && ui_worker(*vm);
                    if (state.ui_worker)
                        state.rank = std::max(3U, state.rank);
                    state.eligibility = AsyncVm::Eligibility::Scored;
                }
                // Do not walk active lanes or heapify a daemon when its
                // Silver allowance is exhausted. A realtime sibling can
                // still use this VM, so this is a thread-level exclusion.
                if (protected_lanes && (!background_slots || (!slow_lanes && interactive_demand)) &&
                    background_peer(state.rank, queue.realtime) &&
                    (limited_background || scheduler.process_runnable_count(state.pid) == 1))
                    return false;
                if (state.eligibility == AsyncVm::Eligibility::Scored) {
                    // An exclusive direct winner also excludes its aliases.
                    // Final reservation checks every selected mapping again.
                    if ((fixed_direct && (!vm->memory || vm->memory == fixed_direct->memory ||
                            vm->memory->native_shared_conflicts_with(*fixed_direct->memory))) ||
                        (queue.thread != mandatory && !placeable(*vm, state.rank))) {
                        state.eligibility = AsyncVm::Eligibility::Blocked;
                        return only_panel;
                    }
                    state.eligibility = AsyncVm::Eligibility::Eligible;
                }
                const bool boot_direct = boot_priority && may_direct && !uniprocessor &&
                    !state.occupied && state.rank >= 4 && (boot_compute || !has_credit(*vm, queue.thread)) &&
                    direct_ready(*vm);
                AsyncCandidate candidate { queue, i, bound, state.rank, delivery, state.ui_worker, boot_direct };
                // An idle VM can win only once in the independent pass. Keep
                // displaced threads for the spare-lane pass below.
                if (!state.occupied) {
                    if (state.leader == SIZE_MAX) {
                        state.leader = independent_.size();
                        state.leader_age = age;
                        independent_.push_back(candidate);
                        // The policy pick is first. Only the ordinary shared
                        // FIFO has an ordered tail after all local queues.
                        // Count distinct leaders that tail cannot displace.
                        if (native_mode) {
                            // Prove the winner using the same precedence as
                            // better(). A direct leader can add a worker slot,
                            // so a one-worker refill isn't always a singleton.
                            if (runnable == 1)
                                return true;
                            if (!allow_shortcut)
                                return false;
                            if (fixed_direct && !mandatory && free_lanes == 1 && fast_lanes &&
                                queue.thread == urgent && candidate.rank >= 3)
                                return true; // The exclusive owner and its exact Gold peer fill both slots.
                            if (queue.thread != first)
                                return false;
                            if (limited_background && background_peer(candidate.rank, queue.realtime) &&
                                !mandatory && !exact_panel && !client_direct && !urgent && !delivery)
                                return false;
                            const bool wins = mandatory || exact_panel || (!panel_pid &&
                                (client_direct || urgent || ((display_deliveries.empty() ||
                                    (display_deliveries.size() == 1 && delivery)) &&
                                    (!boot_priority || !may_direct || candidate.boot_direct))));
                            if (!wins)
                                return false;
                            if (free_lanes && !uniprocessor && can_direct(candidate, state)) {
                                fixed_direct = vm;
                                return last_reserved;
                            }
                            if (free_lanes > 1 && !uniprocessor)
                                return false;
                            stopped_early = !control_only;
                            return true;
                        }
                        if (queue.thread != preferred && (state.rank < max_peer_rank ||
                                queue.local || queue.front_continuation || queue.realtime ||
                                queue.priority == xnu::scheduler::minimum_priority))
                            return false;
                        if (needs_recovery(*vm, queue.thread))
                            return workers_idle && single_jit;
                        if (single_jit)
                            return true;
                        return !vm->pending_exec && ++settled == free_lanes;
                    }
                    auto& leader = independent_[state.leader];
                    if (better(candidate, leader)) {
                        std::swap(candidate, leader);
                        state.leader_age = age;
                    }
                    if (single_jit)
                        return false;
                }
                if (!control_only && state.shareable && has_credit(*vm, candidate.queue.thread))
                    siblings_.push_back(candidate);
                return false;
            };
            // A zero speculative budget still visits the exact nominated
            // client. No other thread can use its control-only reservation.
            scheduler.visit_native_candidates(consider, control_only && client_direct ? 0 : queue_limit, first,
                only_panel ? std::optional { panel_pid } : std::nullopt);
            // The direct winner adds one control slot. If the only worker
            // belongs to a different exact dependency, no queue tail can
            // take that reservation, even when the dependency conflicts.
            if (fixed_direct && last_reserved)
                scheduler.visit_native_candidates(consider, 0, urgent);

            const auto worse = [&](const auto& a, const auto& b) { return better(b, a); };
            if (single_jit && independent_.size() > 1) {
                // Choose among VM leaders so a sibling cannot bypass a
                // preferred thread waiting for exclusive recovery.
                if (!workers_idle)
                    std::erase_if(independent_, [&](const auto& candidate) {
                        return needs_recovery(*async_vms_[candidate.vm].runtime, candidate.queue.thread);
                    });
                if (independent_.size() > 1) {
                    independent_.front() = *std::max_element(independent_.begin(), independent_.end(), worse);
                    independent_.resize(1);
                }
            }
            for (bool fill_siblings : { false, true }) {
                order_by_age = age_turn && !fill_siblings;
                auto& candidates = fill_siblings ? siblings_ : independent_;
                // Heapify once, then consume just the winning prefix plus any
                // conflicts. The queues themselves stay untouched until reserve.
                // For a two-owner handoff a single comparison orders both
                // pops. Keep the heap for larger or conflict-heavy refills.
                const bool heap = candidates.size() > 2;
                if (heap)
                    std::make_heap(candidates.begin(), candidates.end(), worse);
                else if (candidates.size() == 2 && better(candidates.front(), candidates.back()))
                    std::swap(candidates.front(), candidates.back());
                while (!candidates.empty()) {
                    if (heap && candidates.size() > 1)
                        std::pop_heap(candidates.begin(), candidates.end(), worse);
                    const auto candidate = candidates.back();
                    candidates.pop_back();
                    auto& state = async_vms_[candidate.vm];
                    if (fill_siblings && (!state.shareable || !state.occupied ||
                            (native_mode && std::popcount(state.occupied) >= 8)))
                        continue;
                    const auto available = all_processors & ~state.occupied;
                    if (!available || (candidate.bound &&
                            !(available & (std::uint64_t { 1 } << *candidate.bound))))
                        continue;
                    auto* vm = state.runtime;
                    const auto thread = candidate.queue.thread;
                    const bool fairness = thread == mandatory;
                    const bool sibling = fill_siblings || state.occupied;
                    const bool true_background = background_peer(candidate.rank, candidate.queue.realtime);
                    if (limited_background && true_background && (!slow_lanes || !background_slots)) {
                        // The ordinary tail contains only other daemons.
                        if (!candidate.delivery && thread != urgent && thread != client_direct &&
                            thread.process != panel_pid)
                            break;
                        continue;
                    }
                    const bool direct = can_direct(candidate, state);
                    // A cold panel still needs a worker. The session excludes
                    // draining owners independently of this batch.
                    if (native_mode && vm == panel_owner && mode == Admission::DirectWithWorkers &&
                        selected[0] == panel_owner)
                        continue;
                    // A burst of proxies and extensions can outnumber the
                    // Gold lanes. Let secondary launch work use idle Silver
                    // after exact deliveries and foreground owners get first pick.
                    const bool boosted = candidate.rank == 2 && !candidate.queue.realtime;
                    const bool prefer_fast = boot_priority || !observation.boost_ui || launching || fast_lanes > 1;
                    const bool launch_spill = !fast_lanes && launching && candidate.rank == 3 &&
                        vm->spawn_boost_until && !vm->task_suspended && !candidate.queue.realtime &&
                        !candidate.delivery && thread != urgent;
                    const bool spill = !fast_lanes && (fairness ||
                        (isolated && provider(thread) && !(observation.protect_native && candidate.ui_worker)));
                    if (native_mode && !direct && !fast_lanes && !spill) {
                        if (candidate.ui_worker)
                            continue;
                        // Boot overflow and unisolated staging would otherwise
                        // place a live RPC provider on a Silver worker.
                        if constexpr (!std::is_same_v<FastOnly, std::nullptr_t>) {
                            if (candidate.rank >= 3 && !launch_spill) {
                                if (!state.fast_only.has_value())
                                    state.fast_only = fast_only(state.pid);
                                if (*state.fast_only)
                                    continue;
                            }
                        }
                    }
                    const bool use_slow = isolated && !direct && slow_lanes &&
                        (boot_priority ? !fast_lanes : true_background || launch_spill || spill ||
                            (boosted && (!fast_lanes || !prefer_fast)));
                    const bool can_borrow = boot_priority || (!interactive_demand && fast_lanes > 1);
                    if (!direct && (count - prefix >= free_lanes ||
                            (isolated && !use_slow && (!fast_lanes || (!fairness &&
                                ((true_background && !can_borrow) || (boosted && !prefer_fast))))) ||
                            (reserve_lane && count - prefix + 1 == free_lanes && thread != urgent && !fairness)))
                        continue;
                    // A JIT recovery step runs exclusively and serially with no
                    // concurrent workers; a synthetic exec boundary takes a solo slot.
                    const bool jit_recovery = needs_recovery(*vm, thread);
                    if (jit_recovery && (!workers_idle || !batch.empty()))
                        continue;
                    if (!native_mode && !batch.empty() && vm->pending_exec)
                        continue;
                    const auto* memory = vm->memory.get();
                    if (native_mode && std::ranges::any_of(selected.first(count), [&](const auto* other) {
                            return memory == other->memory.get() ? !sibling
                                : memory->native_shared_conflicts_with(*other->memory);
                        }))
                        continue;
                    // Preserve round-robin placement, wrapping only if no free
                    // executor remains at or after the cursor.
                    const auto tail = available & (UINT64_MAX << next_processor_);
                    const auto processor = candidate.bound ? *candidate.bound : !state.occupied
                        ? next_processor_ : static_cast<std::size_t>(std::countr_zero(tail ? tail : available));
                    // Unisolated staging can spill non-client work once
                    // all fast workers have been reserved.
                    const bool flexible = !isolated && !direct && !fast_lanes;
                    if (!admit_one(scheduler, thread, batch, processor, use_slow || flexible, native_mode))
                        continue;
                    if (native_mode) {
                        silver_background_[count - prefix] = use_slow && true_background;
                        // Placement rank alone must not interrupt a direct frame.
                        urgent_workers_[count - prefix] = state.ui_worker || candidate.delivery ||
                            provider(thread) || thread == urgent;
                        ui_workers_[count - prefix] = state.ui_worker;
                    }
                    if (direct) {
                        direct_rank_ = candidate.rank;
                        mode = Admission::DirectWithWorkers;
                        ++free_lanes;
                        // Immediate SVCs require exclusive ownership of this VM.
                        state.shareable = false;
                    } else if (use_slow) {
                        --slow_lanes;
                        if (limited_background && true_background) {
                            --background_slots;
                            // Preserve priority within each VM. Every fourth
                            // Silver turn uses the oldest placeable leader.
                            silver_turns_ = order_by_age ? 0U : std::min(silver_turns_ + 1, 3U);
                        }
                    } else if (fast_lanes) {
                        --fast_lanes;
                    }
                    state.occupied |= std::uint64_t { 1 } << processor;
                    if (!has_credit(*vm, thread))
                        state.shareable = false;
                    if (thread == handoff)
                        handoff.reset();
                    selected[count++] = vm;
                    if (sibling && !native_mode) {
                        // Configure the entire VM, including its leader, before
                        // the first request of this batch is published.
                        vm->shared_jit_lanes = true;
                    } else if (sibling) {
                        // dispatch_ contains only this call's new reservations.
                        for (std::size_t i = prefix; i < count; ++i)
                            if (selected[i]->memory.get() == memory)
                                dispatch_[i - prefix].same_vm = true;
                    }
                    if (thread == urgent)
                        reserve_lane = false;
                    if (uniprocessor || jit_recovery || (!native_mode && vm->pending_exec))
                        return;
                    if (count - prefix >= free_lanes || count >= max_host_lanes ||
                        (!native_mode && queue_limit == SIZE_MAX))
                        return;
                }
            }
        };
        // Native queues can start with many threads of the same occupied VM.
        // Rank all leaders once, before any sibling can consume a spare lane.
        // JIT retains its bounded search and single-owner conflict fallback.
        const auto limit = native_mode ? SIZE_MAX : peer_search_limit();
        reserve(limit, native_mode);
        if (batch.size() == prefix && (stopped_early || scheduler.runnable_count() > limit)) {
            // No reservation changed occupancy. Reuse eligibility and rank
            // when searching beyond the prefix for a conflict-free owner.
            for (auto& state : async_vms_)
                state.leader = SIZE_MAX;
            reserve(SIZE_MAX, false);
        }
        if (track_fifo)
            policy.observe_native_admission(std::span { batch }.subspan(prefix));
        return mode;
    }

    bool fast_lane_required(std::size_t index) const { return !dispatch_[index].background; }
    bool silver_background(std::size_t index) const { return silver_background_[index]; }
    bool urgent_worker_at(std::size_t index) const { return urgent_workers_[index]; }
    bool ui_worker_at(std::size_t index) const { return ui_workers_[index]; }

    execution::NativeDispatch take_dispatch(std::size_t index)
    {
        return std::move(dispatch_[index]);
    }

    void submitted(std::size_t count)
    {
        ++async_.submissions;
        async_.active += count;
        if (count > 1)
            ++parallel_host_batches_;
        peak_vms_ = std::max(peak_vms_, count);
        window_peak_vms_ = std::max(window_peak_vms_, count);
    }

    void quiesced() { ++async_.quiesces; }

    void completed(execution::NativeDispatch& leader)
    {
        ++async_.completions;
        if (leader.same_vm && leader.concurrent_slots > 1)
            ++async_.same_vm;
        if (leader.peers_run) {
            ++shared_vm_batches_;
            peak_threads_ = std::max(peak_threads_, leader.peers_run + 1);
            window_peak_threads_ = std::max(window_peak_threads_, leader.peers_run + 1);
        }
    }

    // The compatibility scheduler owns guest thread state and affinity.
    template<class Score = std::nullptr_t>
    void admit(XnuScheduler& scheduler, GuestExecutionCoordinator& coordinator,
        std::optional<XnuThreadId>& handoff,
        GuestDispatchPolicy& dispatch_policy, const GuestDispatchObservation& observation,
        const RuntimeIndex& runtimes_by_pid,
        std::vector<XnuScheduledSlice>& batch, bool /*interactive_window*/ = false,
        bool /*interactive_slack*/ = false, bool near_deadline = false, Score score = nullptr)
    {
        dispatch_.clear();
        auto thread = std::exchange(handoff, std::nullopt);
        auto info = thread ? scheduler.dispatch_info(*thread) : std::nullopt;
        if (!info || info->state != XnuThreadState::Runnable) {
            thread = dispatch_policy.choose_native_thread(scheduler, observation);
            info = thread ? scheduler.dispatch_info(*thread) : std::nullopt;
        }
        if (!info)
            return;
        // The commpage advertises UP atomics on a single guest processor.
        // Reserve only the selected thread, even across independent VMs, so
        // shared mappings never see two guest instruction streams at once.
        if (!admit_one(scheduler, *thread, batch, info->bound_processor.value_or(next_processor_),
                info->scheduled_priority < xnu::scheduler::default_base_priority) ||
            near_deadline ||
            processor_threads_.size() == 1 ||
            observation.debugger_thread ||
            scheduler.runnable_count() == 0)
            return;

        const auto* first = runtimes_by_pid.find(thread->process);
        if (!first || first->pending_exec || first->kernel->process().exited)
            return;

        const auto limit = std::min<std::size_t>(host_concurrency_, max_host_lanes);
        if (batch.size() >= limit)
            return;
        const bool siblings = first->native_compute_credits[thread->thread];
        const bool independent = scheduler.runnable_count() + batch.size() >
            scheduler.process_runnable_count(thread->process);
        if (!siblings && !independent)
            return;

        struct Peer {
            XnuScheduler::QueueCandidate candidate;
            std::optional<std::size_t> bound;
            const AddressSpace* memory {};
            unsigned rank {};
            std::size_t previous {};
        };
        const auto better = [](const Peer& left, const Peer& right) {
            if (left.rank != right.rank)
                return left.rank > right.rank;
            const auto& a = left.candidate;
            const auto& b = right.candidate;
            if (!a.realtime && !b.realtime && a.priority == b.priority && a.local != b.local)
                return a.local;
            return XnuScheduler::candidate_is_better(a, b);
        };
        // One best thread per independent VM. One-based chains retain both
        // positive and negative PID results, including on hash collisions.
        std::array<std::size_t, 64> heads {};
        boost::container::small_vector<Peer, 32> peers;
        boost::container::small_vector<Peer, 7> shared;
        scheduler.for_each_runnable_candidate([&](const auto& candidate, auto bound) {
            const auto pid = candidate.thread.process;
            Peer current { candidate, bound };
            if (pid == thread->process) {
                if (siblings && first->native_compute_credits[candidate.thread.thread]) {
                    shared.insert(std::lower_bound(shared.begin(), shared.end(), current, better), current);
                    if (shared.size() > std::min<std::size_t>(limit - 1, 7U))
                        shared.pop_back();
                }
                return;
            }
            auto& head = heads[pid % heads.size()];
            for (auto index = head; index; index = peers[index - 1].previous) {
                auto& peer = peers[index - 1];
                if (peer.candidate.thread.process != pid)
                    continue;
                current.rank = peer.rank;
                if (peer.memory && better(current, peer)) {
                    peer.candidate = candidate;
                    peer.bound = bound;
                }
                return;
            }
            current.previous = head;
            const auto* other = runtimes_by_pid.find(pid);
            if (other && !other->pending_exec && !other->kernel->process().exited &&
                first->memory != other->memory &&
                !first->memory->native_shared_conflicts_with(*other->memory)) {
                current.memory = other->memory.get();
                if constexpr (!std::is_same_v<Score, std::nullptr_t>)
                    current.rank = score(*other);
            }
            peers.push_back(current);
            head = peers.size();
        }, 2 * std::min(limit, processor_threads_.size()));

        // Native reservations can share virtual processors until serial
        // commit. Siblings borrow the leader's lease and use no extra channel.
        auto processor = batch.front().processor;
        const auto reserve = [&](const Peer& peer) {
            processor = peer.bound.value_or((processor + 1) % processor_threads_.size());
            return admit_one(scheduler, peer.candidate.thread, batch, processor,
                peer.candidate.priority < xnu::scheduler::default_base_priority);
        };
        for (const auto& peer : shared) {
            if (batch.size() == limit)
                return;
            reserve(peer);
        }
        // Each winner removes conflicting VMs before selecting the next.
        // Keep alternatives beyond the lane count for conflict fallback.
        std::size_t channels = 1;
        const AddressSpace* last = nullptr;
        while (batch.size() < limit) {
            Peer* best = nullptr;
            for (auto& peer : peers) {
                if (!peer.memory)
                    continue;
                if (last && (last == peer.memory || last->native_shared_conflicts_with(*peer.memory))) {
                    peer.memory = nullptr;
                    continue;
                }
                if (!best || better(peer, *best))
                    best = &peer;
            }
            if (!best || coordinator.ensure_channels(channels + 1) <= channels)
                break;
            last = reserve(*best) ? best->memory : nullptr;
            best->memory = nullptr;
            if (last)
                ++channels;
        }
    }

    execution::KernelEntry& entry(std::size_t index) { return dispatch_[index].entry; }

    void account_calls(CompatibilityKernel& kernel, GuestExecutionRequest& request)
    {
        auto& dispatch = *request.native_dispatch;
        needs_runner_ |= dispatch.needs_runner;
        auto& entry = dispatch.entry;
        if (const auto count = entry.unix_calls + entry.fast_traps) {
            kernel.charge_thread_entry(entry);
            request.result.svc_calls += count;
            performance_counters().record_svc(count);
            unix_calls_ += entry.unix_calls;
            fast_traps_ += entry.fast_traps;
        }
        runner_entries_ += dispatch.runs;
        runner_exits_ += dispatch.svc_exits;
        register_calls_ += dispatch.register_calls;
        service_calls_ += entry.serviced;
        empty_polls_ += entry.empty_polls;
    }

    void run_singleton(GuestExecutionCoordinator& coordinator, GuestExecutionRequest& request,
        const std::function<void()>& service_host)
    {
        request.host_channel = 0;
        request.native_dispatch = &dispatch_.front();
        request.native_dispatch->direct_owner = true;
        if (!request.native_dispatch->same_vm)
            request.native_dispatch->slot = 0;
        coordinator.execute_direct_on_control_owner(request, service_host);
    }

    // A failed claim is a cooperative yield, not a guest process exit. Only
    // the control owner can see every outstanding lane and preparation task.
    void service_runner_pressure(std::span<const std::unique_ptr<Runtime>> runtimes,
        const XnuScheduler& scheduler)
    {
        if (!std::exchange(needs_runner_, false))
            return;
        // Prefer sleeping tasks, then the least recently dispatched VM.
        Runtime* victim = nullptr;
        std::pair<bool, std::chrono::steady_clock::time_point> oldest;
        for (const auto& task : runtimes) {
            if (task->worker_processors || task->pending_exec || task->execution_prepare_task ||
                task->kernel->process().exited)
                continue;
            const auto rank = std::pair {
                scheduler.process_runnable_count(task->kernel->process().pid) != 0,
                task->last_native_run.value_or(std::chrono::steady_clock::time_point::min())
            };
            if ((victim && rank >= oldest) || !task->memory->has_idle_native_runner())
                continue;
            victim = task.get();
            oldest = rank;
        }
        if (victim && victim->memory->release_idle_native_runner()) {
            // A later claim resumes the same image. Only exec starts a new one.
            victim->last_native_runner_pid = 0;
            victim->last_native_run.reset();
        }
    }

    // The caller must arrange a private pager/assist retry for false.
    static bool restore_peer(execution::NativeDispatch& dispatch,
        GuestExecutionRequest& request, execution::NativePeer& peer)
    {
        using Stop = execution::NativePeer::Stop;
        if (peer.stop != Stop::NotEntered)
            request.cpu->restore_thread_state(std::move(peer.state));
        switch (peer.stop) {
        case Stop::Svc:
            // RUN_SLOTS records all exits on its leader. Attribute each
            // peer stop to its own thread before updating compute credit.
            if (dispatch.svc_exits) {
                --dispatch.svc_exits;
                ++request.native_dispatch->svc_exits;
            }
            request.result.svc = peer.svc;
            request.result.svc_calls = 1;
            request.result.reason = Dynarmic::HaltReason::UserDefined2;
            performance_counters().record_svc();
            return true;
        case Stop::Timeout:
            request.native_dispatch->watchdog_expired = true;
            request.result.host_yielded = true;
            return true;
        case Stop::Breakpoint:
        case Stop::Undefined:
            request.result.architectural_exception = CpuException {
                peer.stop == Stop::Breakpoint ? CpuException::Kind::Breakpoint
                                              : CpuException::Kind::UndefinedInstruction,
                peer.exception_pc };
            request.result.reason = Dynarmic::HaltReason::UserDefined3;
            return true;
        case Stop::NotEntered:
        case Stop::RetryInstruction:
            break;
        }
        return false;
    }

    // The exiting VM is quiescent before the kernel commits this exit.
    // The compatibility kernel keeps the child's status available to wait(2).
    bool finish_failed_child(const std::exception_ptr& failure,
        Runtime& runtime, const Runtime& initial_runtime, XnuScheduler& scheduler)
    {
        if (!failure)
            return false;
        try {
            std::rethrow_exception(failure);
        } catch (const execution::NativeA32Error& error) {
            if (&runtime == &initial_runtime)
                throw;
            const auto pid = runtime.kernel->process().pid;
            output_.marker("[native-a32] pid=" + std::to_string(pid) +
                " " + error.what());
            if (!runtime.kernel->process().exited)
                runtime.kernel->exit_process(127);
            scheduler.remove_process(pid);
            return true;
        }
    }

    void record_runner_started(Runtime& runtime)
    {
        if (!runtime.reported_native_runner) {
            bool reused;
            if (const auto pid = ExecutionMemory::native_runner_pid(*runtime.memory, &reused)) {
                // Only a confirmed wake gets a residency lease. Compression
                // sweeps retain their short retries while the runner sleeps.
                if (runtime.native_hibernated_hint)
                    runtime.native_trim_retry = std::chrono::steady_clock::now() +
                        NativeResidencyPolicy::reattach_cooldown;
                runtime.reported_native_runner = true;
                runtime.native_hibernated_hint = false;
                runtime.native_compression_pending = false;
                const auto guest = std::to_string(runtime.kernel->process().pid);
                const auto host = std::to_string(*pid);
                if (runtime.last_native_runner_pid == *pid)
                    output_.marker("[native-a32] runner-exec pid=" + guest + " host-pid=" + host);
                else if (reused)
                    output_.marker("[native-a32] runner-reused host-pid=" + host + " pid=" + guest);
                else
                    output_.marker("[native-a32] runner-started pid=" + guest + " host-pid=" + host);
                runtime.last_native_runner_pid = *pid;
            }
        }
    }

    void record_low_address_assist(Runtime& runtime, std::uint64_t instructions)
    {
        if (instructions == 0U)
            return;
        if (!runtime.reported_low_address_assist) {
            runtime.reported_low_address_assist = true;
            output_.marker("[native-a32] low-address-assist-active pid=" +
                std::to_string(runtime.kernel->process().pid));
        }
        low_address_assisted_instructions_ += instructions;
    }

    void report_turn(std::uint32_t pid, const GuestExecutionRequest& request) const
    {
        const auto& t = *request.native_dispatch->timing;
        if (t.wall <= std::chrono::milliseconds { 20 })
            return;
        std::ostringstream message;
        message << "[perf] native-a32-turn pid=" << pid << " pc=0x" << std::hex << t.pc
                << std::dec << " wall_us=" << t.wall.count() / 1000
                << " thread_cpu_us=" << request.cpu_time_ns / 1000
                << " startup_us=" << t.startup.count() / 1000
                << " refresh_us=" << t.refresh.count() / 1000
                << " run_ipc_us=" << t.run_ipc.count() / 1000
                << " publish_us=" << t.publish.count() / 1000
                << " assist_insns=" << t.assist_insns << " mirrors=" << t.mirrors;
        output_.line(message.str());
    }

    // Read committed telemetry on the control owner at the same boundaries
    // as the display window. Logical HLE calls need not cause runner exits.
    void begin_display_window()
    {
        window_peak_vms_ = window_peak_threads_ = 1;
        window_async_ = async_;
        window_parallel_ = parallel_host_batches_;
        window_shared_ = shared_vm_batches_;
        window_entries_ = runner_entries_;
        window_exits_ = runner_exits_;
        window_calls_ = register_calls_;
    }

    void report_window() const
    {
        output_.marker("[perf-native] parallel-host-batches=" +
            std::to_string(parallel_host_batches_ - window_parallel_) +
            " shared-vm-batches=" + std::to_string(shared_vm_batches_ - window_shared_) +
            " peak-vms=" + std::to_string(window_peak_vms_) +
            " peak-threads=" + std::to_string(window_peak_threads_) +
            " runner-entries=" + std::to_string(runner_entries_ - window_entries_) +
            " runner-svc-exits=" + std::to_string(runner_exits_ - window_exits_) +
            " register-calls=" + std::to_string(register_calls_ - window_calls_) + async_summary(window_async_));
    }

    std::string display_window_summary() const
    {
        return " runner-entries=" + std::to_string(runner_entries_ - window_entries_) +
            " runner-svc-exits=" + std::to_string(runner_exits_ - window_exits_) +
            " runner-register-calls=" + std::to_string(register_calls_ - window_calls_);
    }

    void report() const
    {
        output_.marker("[native-a32] thread-unix=" + std::to_string(unix_calls_) +
            " thread-fast-traps=" + std::to_string(fast_traps_) +
            " runner-svc-exits=" + std::to_string(runner_exits_) +
            " runner-entries=" + std::to_string(runner_entries_) +
            " service-svc=" + std::to_string(service_calls_) +
            " empty-poll-svc=" + std::to_string(empty_polls_));
        output_.marker("[native-a32] parallel-host-batches=" +
            std::to_string(parallel_host_batches_) + " peak-vms=" + std::to_string(peak_vms_) + async_summary({}));
        output_.marker("[native-a32] shared-vm-batches=" + std::to_string(shared_vm_batches_) +
            " peak-threads=" + std::to_string(peak_threads_));
        output_.marker("[native-a32] low-address-assisted-instructions=" +
            std::to_string(low_address_assisted_instructions_));
    }

private:
    std::vector<DispatchTask> tasks_ = std::vector<DispatchTask>(RuntimeIndex::fast_pid_limit);
    struct AsyncVm {
        enum class Eligibility : std::uint8_t { Unknown, Blocked, Scored, Eligible };
        std::uint32_t pid {};
        unsigned rank {};
        Runtime* runtime {};
        std::size_t previous {};
        std::size_t leader { SIZE_MAX };
        std::uint64_t leader_age {};
        std::uint64_t occupied {};
        bool shareable {};
        Eligibility eligibility {};
        bool ui_worker {};
        std::optional<bool> fast_only;
    };
    struct AsyncCandidate {
        XnuScheduler::QueueCandidate queue;
        std::size_t vm;
        std::optional<std::size_t> bound;
        unsigned rank;
        bool delivery;
        bool ui_worker;
        bool boot_direct;
    };
    // Retain spill capacity even when the owner search exceeds its normal limit.
    std::array<std::size_t, RuntimeIndex::fast_pid_limit> async_heads_ {};
    std::vector<AsyncVm> async_vms_;
    std::vector<AsyncCandidate> independent_, siblings_;

    bool admit_one(XnuScheduler& scheduler, XnuThreadId thread,
        std::vector<XnuScheduledSlice>& batch, std::size_t processor, bool background,
        bool native_mode = true)
    {
        const auto scheduled = scheduler.reserve_native_slice(processor, thread);
        if (!scheduled)
            return false;
        if (native_mode) {
            auto& dispatch = dispatch_.emplace_back();
            if (!timings_.empty()) {
                timings_[batch.size()] = {};
                dispatch.timing = &timings_[batch.size()];
            }
            // Reserve distinct slots until the complete batch is known.
            dispatch.slot = thread.thread;
            dispatch.background = background;
        }
        next_processor_ = processor + 1U == processor_threads_.size() ? 0 : processor + 1U;
        batch.push_back(*scheduled);
        return true;
    }

    struct AsyncCounts {
        std::uint64_t submissions {}, active {}, completions {}, quiesces {}, same_vm {};
    } async_, window_async_;

    std::string async_summary(AsyncCounts start) const
    {
        const auto count = async_.submissions - start.submissions;
        const auto average = count ? static_cast<double>(async_.active - start.active) / static_cast<double>(count) : 0.;
        return " async-lane-completions=" + std::to_string(async_.completions - start.completions) +
            " same-vm-async-completions=" + std::to_string(async_.same_vm - start.same_vm) +
            " async-single-quiesces=" + std::to_string(async_.quiesces - start.quiesces) +
            " avg-active-lanes=" + std::to_string(average);
    }

    Output& output_;
    bool needs_runner_ = false;
    std::vector<std::optional<XnuThreadId>> processor_threads_;
    std::vector<execution::NativeTurnTiming> timings_;
    const std::size_t host_concurrency_;
    std::vector<execution::NativeDispatch> dispatch_;
    std::array<bool, max_host_lanes> silver_background_ {};
    std::array<bool, max_host_lanes> urgent_workers_ {};
    std::array<bool, max_host_lanes> ui_workers_ {};
    std::uint64_t unix_calls_ {}, fast_traps_ {}, runner_entries_ {}, runner_exits_ {};
    std::uint64_t register_calls_ {}, window_entries_ {}, window_exits_ {}, window_calls_ {};
    std::uint64_t window_parallel_ {}, window_shared_ {};
    std::uint64_t service_calls_ {}, empty_polls_ {};
    unsigned panel_retries_ { };
    unsigned direct_rank_ {};
    unsigned silver_turns_ {};
    unsigned peak_threads_ { 1 }, window_peak_threads_ { 1 };
    std::size_t peak_vms_ { 1 }, window_peak_vms_ { 1 };
    std::uint64_t shared_vm_batches_ { };
    std::size_t next_processor_ { };
    std::uint64_t parallel_host_batches_ { };
    std::uint64_t low_address_assisted_instructions_ { };
};

} // namespace ilemu::runtime_detail
