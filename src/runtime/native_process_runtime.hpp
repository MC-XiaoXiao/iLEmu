/* SPDX-License-Identifier: MPL-2.0 */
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

    static constexpr std::size_t capacity(Admission mode, std::size_t available)
    {
        return available + (mode == Admission::DirectWithWorkers ? 1U : 0U);
    }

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

    static constexpr auto panel_reserve = std::chrono::milliseconds { 6 };

    struct BootState {
        using Clock = std::chrono::steady_clock;
        static constexpr auto settle_interval = std::chrono::seconds { 20 };
        std::optional<Clock::time_point> ui_ready_at;
        bool ui_ready {};

        void observe(Clock::time_point now, bool presented, std::uint64_t submissions)
        {
            if (!ui_ready && presented && submissions >= 15) {
                ui_ready_at = now;
                ui_ready = true;
            }
        }

        bool maintenance_allowed(Clock::time_point now, bool interacting,
            std::optional<Clock::time_point> panel) const
        {
            return ui_ready && ui_ready_at && now - *ui_ready_at >= settle_interval &&
                !interacting && (!panel || *panel > now + panel_reserve);
        }
    };

    // Local sequence numbers are unrelated across connections. Match the
    // physical edge, even after either notification leaves its Mach queue.
    template<class Snapshot>
    static auto shared_pulse_deadline(const Snapshot& panel,
        const typename Snapshot::Pulse& client, std::chrono::steady_clock::time_point now)
        -> std::optional<std::chrono::steady_clock::time_point>
    {
        using namespace std::chrono;
        const auto match = [&](const auto& pulse) -> std::optional<steady_clock::time_point> {
            if (!client.edge || pulse.edge != client.edge)
                return {};
            // A coalesced notification keeps its queue age for fairness,
            // but the shared-edge budget starts at the represented pulse.
            const auto end = std::min(std::max(client.queued, client.refreshed),
                std::max(pulse.queued, pulse.refreshed)) + milliseconds { 6 };
            return now < end ? std::optional { end } : std::nullopt;
        };
        if (auto end = match(panel.pending_pulse))
            return end;
        for (const auto& frame : panel.inflight)
            if (auto end = match(frame.pulse))
                return end;
        return {};
    }

    // Near the next edge, an unfinished panel callback can already be
    // older than the normal preference window.
    template<class Snapshot, class Prefer>
    static void prefer_panel(const Snapshot& panel, std::uint32_t scanout,
        std::chrono::steady_clock::time_point frame_now, Prefer&& prefer, bool urgent = false)
    {
        prefer(scanout, panel.preceding_receiver);
        if (panel.callback_pending)
            prefer(scanout, panel.callback);
        if (panel.queued_at && (urgent || frame_now - *panel.queued_at < std::chrono::milliseconds { 12 }))
            prefer(scanout, panel.dependency);
        for (const auto& frame : panel.inflight)
            if (urgent || frame_now - frame.started < std::chrono::milliseconds { 12 })
                prefer(scanout, frame.processor);
    }

    // Revalidate exact dispatch hints at each ticket, including same-VM peers.
    static bool has_runnable_peer(const XnuScheduler& scheduler,
        const GuestDispatchObservation& hint)
    {
        if (!scheduler.runnable_count())
            return false;
        const auto ready = [&](const std::optional<XnuThreadId>& thread) {
            return thread && scheduler.is_runnable(*thread);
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

    // Use the policy's exact pick if available. A busy VM may still have
    // runnable siblings at the head of every virtual processor queue.
    template<class Eligible, class Score, class Busy = std::nullptr_t>
    Admission admit_async(XnuScheduler& scheduler, std::optional<XnuThreadId>& handoff,
        GuestDispatchPolicy& policy, const GuestDispatchObservation& observation,
        const RuntimeIndex& index, std::vector<XnuScheduledSlice>& batch,
        std::size_t available_lanes, Eligible eligible, Score score, Busy&& busy = {},
        std::span<Runtime*> owners = {}, bool native_mode = true, bool workers_idle = true,
        unsigned max_peer_rank = 3, bool reserve_lane = false,
        std::optional<XnuThreadId> urgent = {}, std::size_t fast_lanes = SIZE_MAX,
        bool isolated = false, bool interactive_demand = false)
    {
        const auto prefix = batch.size();
        auto mode = Admission::WorkersOnly;
        const bool uniprocessor = native_mode && processor_threads_.size() == 1;
        const bool may_direct = native_mode && !prefix && (!uniprocessor || workers_idle);
        if (prefix >= max_host_lanes || (!available_lanes && !may_direct) ||
            (uniprocessor && !workers_idle) || !scheduler.runnable_count())
            return mode;
        if (native_mode)
            dispatch_.clear();
        // The policy pick can lose to an alias conflict. Grant the control
        // slot only to the actual first reservation, never a predicted owner.
        auto free_lanes = capacity(mode, available_lanes);
        auto slow_lanes = isolated ? available_lanes - fast_lanes : 0U;
        // Independent VMs may share a processor. Return owners in batch order
        // so the session can prepare each reservation without another lookup.
        std::array<Runtime*, max_host_lanes> scratch;
        auto selected = owners.empty() ? std::span<Runtime*> { scratch } : owners;
        const auto required = prefix + std::min(free_lanes + may_direct, max_host_lanes);
        if (selected.size() < std::min(max_host_lanes, required))
            throw std::logic_error { "native reservation storage too small" };
        // Keep the last worker free until a real receiver or dependency is ready.
        // Do not consume handoff/FIFO debt on a turn with no usable capacity.
        if (!may_direct && reserve_lane && free_lanes == 1 && !urgent)
            return mode;
        auto preferred = reserve_lane && free_lanes == 1 && urgent ? urgent : handoff;
        if (!preferred || !scheduler.is_runnable(*preferred)) {
            handoff.reset();
            preferred = policy.choose_native_thread(scheduler, observation);
        }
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
        const auto better = [&](const AsyncCandidate& a, const AsyncCandidate& b) {
            if (urgent && (a.queue.thread == urgent) != (b.queue.thread == urgent))
                return a.queue.thread == urgent;
            if ((a.queue.thread == preferred) != (b.queue.thread == preferred))
                return a.queue.thread == preferred;
            if (a.rank != b.rank)
                return a.rank > b.rank;
            return XnuScheduler::candidate_is_better(a.queue, b.queue);
        };
        async_vms_.clear();
        // One-based chains cache misses as well as hits. Keep indices
        // across vector growth, including the unbounded owner search.
        // Only read initialized heads. Most turns touch very few buckets.
        std::array<std::size_t, 64> heads;
        std::uint64_t used_heads = 0;
        const auto vm_index = [&](std::uint32_t pid) {
            const auto bucket = pid % heads.size();
            const auto bit = std::uint64_t { 1 } << bucket;
            const auto head = used_heads & bit ? heads[bucket] : 0;
            for (auto i = head; i; i = async_vms_[i - 1].previous)
                if (async_vms_[i - 1].pid == pid)
                    return i - 1;
            auto& state = async_vms_.emplace_back();
            state.pid = pid;
            state.previous = head;
            used_heads |= bit;
            heads[bucket] = async_vms_.size();
            auto* vm = index.find(pid);
            state.runtime = vm;
            if (!vm || vm->kernel->process().exited) {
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

        const bool single_jit = batch.empty() && !native_mode && free_lanes == 1;
        const auto reserve = [&](std::size_t queue_limit) {
            independent_.clear();
            siblings_.clear();
            std::size_t settled = 0;
            scheduler.visit_native_candidates([&](const auto& queue, auto bound) {
                if (bound && *bound >= processors)
                    return false;
                const auto i = vm_index(queue.thread.process);
                auto& state = async_vms_[i];
                const auto* vm = state.runtime;
                if (!vm || queue.thread.thread >= maximum_guest_threads ||
                    state.occupied == all_processors)
                    return false;
                // Only the image owner may consume the synthetic exec boundary.
                if (vm->pending_exec && vm->pending_exec->processor != queue.thread.thread)
                    return false;
                // Let existing workers drain instead of refilling around a
                // sibling waiting for a serial progress step.
                if (needs_recovery(*vm, queue.thread))
                    state.shareable = false;
                // A preferred leader cannot be displaced. Without compute
                // credit it also rules out every sibling in this batch.
                if (!state.occupied && queue.thread == preferred && !has_credit(*vm, queue.thread))
                    state.shareable = false;
                if (!state.shareable && state.leader != SIZE_MAX &&
                    independent_[state.leader].queue.thread == preferred)
                    return false;
                // An occupied VM can only supply a sibling on a free
                // processor. Defer the lane walk and task policy until then.
                if (state.occupied && (!state.shareable ||
                        !has_credit(*vm, queue.thread) ||
                        (bound && (state.occupied & (std::uint64_t { 1 } << *bound))) ||
                        (native_mode && std::popcount(state.occupied) >= 8)))
                    return false;
                if (!state.ranked) {
                    if (!eligible(*vm)) {
                        state.runtime = nullptr;
                        return false;
                    }
                    // The preferred thread wins every comparison. Its rank
                    // still matters for siblings and the native background flag.
                    const auto rank_siblings = [&] {
                        return state.shareable && !single_jit && scheduler.process_runnable_count(state.pid) > 1;
                    };
                    if (native_mode || (max_peer_rank && (queue.thread != preferred || rank_siblings())))
                        state.rank = score(*vm);
                    state.ranked = true;
                }
                AsyncCandidate candidate { queue, i, bound, state.rank };
                // An idle VM can win only once in the independent pass. Keep
                // displaced threads for the spare-lane pass below.
                if (!state.occupied) {
                    if (state.leader == SIZE_MAX) {
                        state.leader = independent_.size();
                        independent_.push_back(candidate);
                        // The policy pick is first. Only the ordinary shared
                        // FIFO has an ordered tail after all local queues.
                        // Count distinct leaders that tail cannot displace.
                        if (native_mode)
                            return false; // Keep conflict alternatives and siblings.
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
                    if (better(candidate, leader))
                        std::swap(candidate, leader);
                    if (single_jit)
                        return false;
                }
                if (state.shareable && has_credit(*vm, candidate.queue.thread))
                    siblings_.push_back(candidate);
                return false;
            }, queue_limit, urgent ? urgent : preferred);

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
                auto& candidates = fill_siblings ? siblings_ : independent_;
                // Heapify once, then consume just the winning prefix plus any
                // conflicts. The queues themselves stay untouched until reserve.
                if (candidates.size() > 1)
                    std::make_heap(candidates.begin(), candidates.end(), worse);
                while (!candidates.empty()) {
                    if (candidates.size() > 1)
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
                    const bool direct = may_direct && !count && !state.occupied &&
                        !vm->pending_exec && !vm->event_delivery_pending && vm->warm_native_runner();
                    const bool background = background_peer(candidate.rank, candidate.queue.realtime);
                    // Mirror stage() before taking a scheduler token. Silver
                    // reservations never reduce the capacity seen by UI work.
                    const bool use_slow = isolated && background && slow_lanes;
                    const bool borrow_fast = isolated && background && !use_slow;
                    if (!direct && (count - prefix >= free_lanes ||
                            (native_mode && !background && !fast_lanes) ||
                            (borrow_fast && (interactive_demand || fast_lanes <= 1)) ||
                            (reserve_lane && count - prefix + 1 == free_lanes && thread != urgent)))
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
                            return memory == other->memory.get() ? !fill_siblings
                                : memory->native_shared_conflicts_with(*other->memory);
                        }))
                        continue;
                    // Preserve round-robin placement, wrapping only if no free
                    // executor remains at or after the cursor.
                    const auto tail = available & (UINT64_MAX << next_processor_);
                    const auto processor = candidate.bound ? *candidate.bound : !state.occupied
                        ? next_processor_ : static_cast<std::size_t>(std::countr_zero(tail ? tail : available));
                    if (!admit_one(scheduler, thread, batch, processor, background, native_mode))
                        continue;
                    if (direct) {
                        mode = Admission::DirectWithWorkers;
                        free_lanes = capacity(mode, available_lanes);
                        // Immediate SVCs require exclusive ownership of this VM.
                        state.shareable = false;
                    } else if (use_slow) {
                        --slow_lanes;
                    } else if (fast_lanes) {
                        --fast_lanes;
                    }
                    state.occupied |= std::uint64_t { 1 } << processor;
                    if (!has_credit(*vm, thread))
                        state.shareable = false;
                    if (thread == handoff)
                        handoff.reset();
                    selected[count++] = vm;
                    if (fill_siblings && !native_mode) {
                        // Configure the entire VM, including its leader, before
                        // the first request of this batch is published.
                        vm->shared_jit_lanes = true;
                    } else if (fill_siblings) {
                        // dispatch_ contains only this call's new reservations.
                        for (std::size_t i = prefix; i < count; ++i)
                            if (selected[i]->memory.get() == memory)
                                dispatch_[i - prefix].same_vm = true;
                    }
                    if (thread == urgent)
                        reserve_lane = false;
                    if (uniprocessor || jit_recovery || (!native_mode && vm->pending_exec))
                        return;
                    if (count - prefix >= free_lanes || count >= max_host_lanes || queue_limit == SIZE_MAX)
                        return;
                }
            }
        };
        // Budget by host lanes, not pseudo-CPUs. If every candidate was
        // busy or conflicted, search without a bound for one runnable owner.
        const auto peer_search_limit = 2 * std::min(host_concurrency_, max_host_lanes);
        reserve(peer_search_limit);
        if (batch.size() == prefix && scheduler.runnable_count() > peer_search_limit) {
            // No successful reservation changed the prefix, occupancy or VM
            // policy. Rebuild only the candidate order for the wider search.
            for (auto& state : async_vms_)
                state.leader = SIZE_MAX;
            reserve(SIZE_MAX);
        }
        return mode;
    }

    bool background(std::size_t index) const { return dispatch_[index].background; }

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
    struct AsyncVm {
        std::uint32_t pid {};
        unsigned rank {};
        Runtime* runtime {};
        std::size_t previous {};
        std::size_t leader { SIZE_MAX };
        std::uint64_t occupied {};
        bool shareable {};
        bool ranked {};
    };
    struct AsyncCandidate {
        XnuScheduler::QueueCandidate queue;
        std::size_t vm;
        std::optional<std::size_t> bound;
        unsigned rank;
    };
    // Retain spill capacity even when the owner search exceeds its normal limit.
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
    std::vector<std::optional<XnuThreadId>> processor_threads_;
    std::vector<execution::NativeTurnTiming> timings_;
    const std::size_t host_concurrency_;
    std::vector<execution::NativeDispatch> dispatch_;
    std::uint64_t unix_calls_ {}, fast_traps_ {}, runner_entries_ {}, runner_exits_ {};
    std::uint64_t register_calls_ {}, window_entries_ {}, window_exits_ {}, window_calls_ {};
    std::uint64_t window_parallel_ {}, window_shared_ {};
    std::uint64_t service_calls_ {}, empty_polls_ {};
    unsigned panel_retries_ { };
    unsigned peak_threads_ { 1 }, window_peak_threads_ { 1 };
    std::size_t peak_vms_ { 1 }, window_peak_vms_ { 1 };
    std::uint64_t shared_vm_batches_ { };
    std::size_t next_processor_ { };
    std::uint64_t parallel_host_batches_ { };
    std::uint64_t low_address_assisted_instructions_ { };
};

} // namespace ilemu::runtime_detail
