// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Store guest process execution state, pending lifecycle work and
// runtime indexes.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "resource_policy.hpp"
#include "jit_frame_continuation.hpp"
#include "native_residency_policy.hpp"
#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/host_resource_controller.hpp"
#include "foundation/jit_code_cache_governor.hpp"
#include "foundation/jit_translation_profile.hpp"
#include "foundation/jit_work_signal.hpp"
#include "foundation/performance.hpp"
#include "kernel/kernel.hpp"

namespace ilemu::runtime_detail {

constexpr std::size_t fault_stack_word_count = 32;
constexpr std::size_t maximum_watchpoint_traces = 64;
constexpr std::size_t initial_guest_thread_slots = 4;
// Retained workqueue workers and application-created threads share this
// capacity. CpuCluster still adds register contexts on demand without
// allocating an executor for each thread.
constexpr std::size_t maximum_guest_threads =
    DarwinPthreadRuntime::maximum_workqueue_workers + 64U;
constexpr std::size_t maximum_virtual_processors = 64;
constexpr std::size_t maximum_shared_monitor_processes = 1024;
constexpr std::size_t maximum_shared_monitor_slots =
    maximum_virtual_processors * maximum_shared_monitor_processes;
constexpr std::size_t maximum_background_workers = 8;
constexpr std::size_t bytes_per_mebibyte = 1024U * 1024U;
constexpr std::size_t arm_thumb_breakpoint_size = 2;
constexpr std::size_t arm_breakpoint_size = 4;

struct PendingExec {
    std::size_t processor { };
    PreparedProcessImage image;
    std::vector<std::string> environment;
    std::chrono::steady_clock::time_point queued_at {};
};

struct RuntimeWorkEpoch {
    [[nodiscard]] std::uint64_t current() const noexcept
    {
        return epoch_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::uint64_t begin_transition() noexcept
    {
        cancelled_.store(true, std::memory_order_release);
        auto expected = epoch_.load(std::memory_order_relaxed);
        for (;;) {
            if (expected == std::numeric_limits<std::uint64_t>::max())
                return expected;
            if (epoch_.compare_exchange_weak(expected, expected + 1U,
                    std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return expected + 1U;
            }
        }
    }

    void activate(std::uint64_t expected_epoch) noexcept
    {
        if (epoch_.load(std::memory_order_acquire) == expected_epoch)
            cancelled_.store(false, std::memory_order_release);
    }

    [[nodiscard]] bool stop_requested(
        std::uint64_t expected_epoch) const noexcept
    {
        return cancelled_.load(std::memory_order_acquire) ||
               epoch_.load(std::memory_order_acquire) != expected_epoch;
    }

private:
    std::atomic<std::uint64_t> epoch_ { 1 };
    std::atomic<bool> cancelled_ { };
};

struct RuntimePrecompileTask {
    std::shared_ptr<HostWorkToken> token;
    JitPrecompileTarget target { JitPrecompileTarget::NativeCode };
    std::shared_ptr<JitWorkObservationSignal::Activity> work_activity;

    [[nodiscard]] bool finished() const noexcept
    {
        return !token || token->finished();
    }
    void cancel() const noexcept
    {
        if (token)
            token->cancel();
    }
    void wait_finished() const
    {
        if (token)
            token->wait_finished();
    }
};

struct Runtime {
    // Keep the reservation before the native runtime fields so its destructor
    // releases the budget only after Dynarmic's code cache has been destroyed.
    std::shared_ptr<JitCodeCacheReservation> jit_cache_reservation;
    JitCodeCacheClass jit_cache_class { JitCodeCacheClass::Background };
    std::uint8_t static_peer_rank { 0 };
    JitCacheActivity jit_cache_activity;
    FrameContinuation frame_continuation;
    std::optional<std::chrono::steady_clock::time_point> large_slab_eligible_since;
    std::uint64_t last_recycled_code_bytes { };
    bool task_suspended { };
    // Control-owner state. A fresh image is cold until a worker confirms its runner.
    bool native_hibernated_hint { };
    bool native_compression_pending { };
    std::optional<std::chrono::steady_clock::time_point> last_native_run;
    std::chrono::steady_clock::time_point native_trim_retry {};

    bool warm_native_runner() const
    {
        return reported_native_runner && !native_hibernated_hint && !pending_exec &&
            (!memory || memory->native_runner_state_atomic() == NativeRunnerState::Attached);
    }

    void note_native_trim(const NativeTrimOutcome& outcome, std::chrono::steady_clock::time_point now)
    {
        if (outcome.detached) {
            last_native_run.reset();
            native_hibernated_hint = true;
            reported_native_runner = false;
            native_compression_pending = true;
            native_trim_retry = now + std::chrono::milliseconds { 250 };
            return;
        }
        if (memory && memory->native_runner_hibernated_atomic()) {
            native_hibernated_hint = true;
            reported_native_runner = false;
            if (outcome.status == NativeTrimStatus::Busy) {
                native_compression_pending = true;
                native_trim_retry = now + std::chrono::milliseconds { 250 };
                return;
            }
            const bool made_progress = outcome.more_pages || outcome.zero_pages ||
                outcome.compressed_pages || outcome.slots_released ||
                outcome.status == NativeTrimStatus::Compressed;
            if (made_progress) {
                native_compression_pending = true;
                native_trim_retry = now + std::chrono::milliseconds { 150 };
            } else {
                native_compression_pending = false;
                last_native_run.reset();
                native_trim_retry = {};
            }
            return;
        }
        auto cooldown = runtime_detail::NativeResidencyPolicy::retry_cooldown(outcome.status);
        if (cooldown <= std::chrono::steady_clock::duration::zero())
            cooldown = std::chrono::seconds { 5 };
        native_trim_retry = now + cooldown;
    }

    std::unique_ptr<AddressSpace> memory;
    std::unique_ptr<CpuCluster> cpus;
    std::shared_ptr<JitTranslationProfile> jit_translation_profile;
    std::unique_ptr<CompatibilityKernel> kernel;
    std::vector<bool> allocated;
    std::optional<PendingExec> pending_exec;
    std::vector<RuntimePrecompileTask> precompile_tasks;
    std::shared_ptr<HostWorkToken> execution_prepare_task;
    JitPrecompilePhase precompile_phase { JitPrecompilePhase::Opportunistic };
    std::shared_ptr<JitWorkObservationSignal> jit_work_signal;
    RuntimeWorkEpoch work_epoch;
    std::shared_ptr<JitWorkObservationSignal::Activity> activation_activity;
    std::optional<std::chrono::steady_clock::time_point>
        retirement_after;
    bool fresh_spawn_address_space { };
    bool resume_after_execution_prepare { };
    std::uint32_t preparation_thread {};
    bool image_activation_pending { };
    std::optional<std::chrono::steady_clock::time_point>
        activation_release_deadline;
    std::optional<std::chrono::steady_clock::time_point> spawn_boost_until;
    std::chrono::steady_clock::time_point peer_translation_cooldown { };
    bool jit_memory_accounted { };
    std::uint64_t translation_profile_mapping_generation { };
    bool reported_low_address_assist { };
    bool reported_native_runner { };
    bool event_delivery_pending {};
    // All JIT workers of a VM use the same memory mode until the last
    // processor is released. An exclusive turn cannot be upgraded in flight.
    bool shared_jit_lanes {};
    std::uint64_t worker_processors {};
    std::array<std::uint8_t, maximum_guest_threads> empty_cooperations {};
    static constexpr std::uint8_t initial_compute_credit = 1;
    std::array<std::uint8_t, maximum_guest_threads> native_compute_credits = [] {
        std::array<std::uint8_t, maximum_guest_threads> credits;
        credits.fill(initial_compute_credit);
        return credits;
    }();
    std::uint32_t last_native_runner_pid { };

    [[nodiscard]] bool can_share_jit() const
    {
        return (!worker_processors || shared_jit_lanes) && !pending_exec &&
            !event_delivery_pending && precompile_tasks.empty();
    }

    // Called by the coordinator between execution windows. Live promotions
    // retain the preparation token and activation hold for normal completion.
    void quiesce_jit_work(HostResourceController& host_resources)
    {
        for (const auto& task : precompile_tasks)
            task.cancel();
        host_resources.wake();
        if (cpus)
            cpus->quiesce_precompilation();
        for (const auto& task : precompile_tasks)
            task.wait_finished();
        if (execution_prepare_task)
            execution_prepare_task->wait_finished();
        precompile_tasks.clear();
    }

    [[nodiscard]] std::uint64_t begin_image_transition(
        HostResourceController& host_resources)
    {
        const auto next_epoch = work_epoch.begin_transition();
        empty_cooperations.fill(0);
        last_native_run.reset();
        native_trim_retry = {};
        native_hibernated_hint = false;
        native_compression_pending = false;
        reported_native_runner = false;
        // Spawn creates and installs the child synchronously. There is no
        // previous image, compiler work or activation hold to tear down.
        if (fresh_spawn_address_space && !execution_prepare_task && precompile_tasks.empty()) {
            if (jit_work_signal)
                jit_work_signal->notify_work();
            return next_epoch;
        }
        frame_continuation = { };
        if (kernel)
            kernel->clear_display_observations();
        if (jit_work_signal)
            jit_work_signal->notify_work();
        if (execution_prepare_task)
            execution_prepare_task->cancel();
        quiesce_jit_work(host_resources);
        execution_prepare_task.reset();
        resume_after_execution_prepare = false;
        native_compute_credits.fill(initial_compute_credit);
        set_image_activation_pending(false);
        activation_release_deadline.reset();
        return next_epoch;
    }

    void set_image_activation_pending(bool pending)
    {
        if (image_activation_pending == pending)
            return;
        image_activation_pending = pending;
        if (pending && jit_work_signal) {
            activation_activity =
                jit_work_signal->track(JitWorkActivityKind::Activation);
        } else {
            activation_activity.reset();
        }
    }

    void activate_image_epoch(std::uint64_t epoch) noexcept
    {
        work_epoch.activate(epoch);
    }

    [[nodiscard]] bool precompile_stop_requested(
        std::uint64_t expected_epoch) const noexcept
    {
        return work_epoch.stop_requested(expected_epoch);
    }

    ~Runtime()
    {
        PerformanceLatencyScope latency { PerfLatencyKind::RuntimeDestructor };
        // Every JIT runtime installs a work signal before accepting work.
        // Native-only pools have no compiler lanes. Once preparation is
        // finished they need only CpuCluster's own destruction barrier.
        const bool preparing = execution_prepare_task && !execution_prepare_task->finished();
        if (jit_work_signal || !precompile_tasks.empty() || preparing) {
            static_cast<void>(work_epoch.begin_transition());
            for (const auto& precompile : precompile_tasks)
                precompile.cancel();
            if (preparing)
                execution_prepare_task->cancel();
            if (cpus)
                cpus->quiesce_precompilation();
            if (preparing)
                execution_prepare_task->wait_finished();
        }
        pending_exec.reset();
        std::vector<bool> { }.swap(allocated);
        kernel.reset();
        cpus.reset();
        memory.reset();
    }
};

class RuntimeIndex {
public:
    static constexpr std::size_t fast_pid_limit = 1024U;

    RuntimeIndex() = default;
    RuntimeIndex(const RuntimeIndex&) = delete;
    RuntimeIndex& operator=(const RuntimeIndex&) = delete;

    void insert(Runtime& runtime)
    {
        const auto pid = runtime.kernel->process().pid;
        auto& entry = pid < direct_.size() ? direct_[pid] : runtimes_[pid];
        if (entry && entry != &runtime) {
            throw std::logic_error { "duplicate Runtime process id" };
        }
        entry = &runtime;
    }

    void erase(const Runtime& runtime)
    {
        const auto pid = runtime.kernel->process().pid;
        if (pid < direct_.size()) {
            if (direct_[pid] == &runtime)
                direct_[pid] = nullptr;
            return;
        }
        const auto entry = runtimes_.find(pid);
        if (entry != runtimes_.end() && entry->second == &runtime)
            runtimes_.erase(entry);
    }

    [[nodiscard]] Runtime* find(std::uint32_t pid) const noexcept
    {
        if (pid < direct_.size())
            return direct_[pid];
        const auto entry = runtimes_.find(pid);
        return entry == runtimes_.end() ? nullptr : entry->second;
    }

private:
    // Session PIDs start at 1. Keep the boot cohort directly indexed and
    // bound storage for long sessions or sparse externally supplied IDs.
    std::array<Runtime*, fast_pid_limit> direct_ {};
    std::unordered_map<std::uint32_t, Runtime*> runtimes_;
};

} // namespace ilemu::runtime_detail
