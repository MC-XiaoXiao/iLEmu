// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Run scheduler-selected guest CPU batches on coordinated host
// execution lanes.

#include "foundation/guest_execution_coordinator.hpp"
#include "foundation/android_thread_affinity.hpp"
#include "foundation/cpu_run_result.hpp"
#include "foundation/performance.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <exception>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#elif defined(_M_ARM64)
#include <intrin.h>
#endif

#if defined(__linux__) || defined(__ANDROID__)
#include <pthread.h>
#include <sched.h>
#if defined(__aarch64__)
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif
#endif

namespace ilemu {

namespace {
thread_local bool execution_channel_active { };

using Clock = std::chrono::steady_clock;

constexpr std::uint64_t channel_bit(std::size_t index)
{
    return std::uint64_t { 1 } << index;
}

inline void spin_pause()
{
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#elif defined(_M_ARM64)
    __yield();
#elif defined(__aarch64__) || defined(__arm__)
    asm volatile("yield");
#endif
}

#if defined(__x86_64__) || defined(_M_X64)
inline std::uint64_t counter_ticks()
{
    return __rdtsc();
}

std::uint64_t counter_frequency()
{
    // Calibrate across ordinary turns, without a startup busy wait. A
    // migrating or virtualized counter can only affect the short spin hint,
    // never the condition variable's steady-clock deadline.
    static thread_local const auto start = Clock::now();
    static thread_local const auto first = counter_ticks();
    static thread_local std::uint64_t frequency {};
    if (!frequency) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            Clock::now() - start).count();
        if (elapsed >= 1000) {
            const auto mhz = (counter_ticks() - first) / static_cast<std::uint64_t>(elapsed);
            if (mhz >= 100 && mhz <= 10'000)
                frequency = mhz * 1'000'000U;
        }
    }
    return frequency;
}
#elif defined(__aarch64__)
inline std::uint64_t counter_ticks()
{
    std::uint64_t ticks;
    asm volatile("mrs %0, cntvct_el0" : "=r"(ticks));
    return ticks;
}

std::uint64_t counter_frequency()
{
    static const auto frequency = [] {
        std::uint64_t value;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(value));
        return value;
    }();
    return frequency;
}
#endif

#if defined(__aarch64__) && defined(HWCAP_EVTSTRM)
bool has_event_stream()
{
    static const bool available = (getauxval(AT_HWCAP) & HWCAP_EVTSTRM) != 0;
    return available;
}

struct EventWaitResult {
    bool ready {};
    bool within_budget {};
};

// LDXR arms the monitor before each WFE. The event stream bounds the wait
// when only the secondary predicate changes or no publisher arrives.
// The worker's state load and collect() acquire the actual publications.
template <typename Pending>
EventWaitResult wait_for_event(std::chrono::nanoseconds budget, Pending pending)
{
    constexpr unsigned max_wakes = 4096U;
    const auto ticks = counter_frequency() * static_cast<std::uint64_t>(budget.count()) / 1'000'000'000U;
    bool waiting = pending();
    bool within_budget = !waiting;
    if (waiting) {
        const auto start = counter_ticks();
        for (unsigned i = 0; i < max_wakes; ++i) {
            asm volatile("wfe" ::: "memory");
            waiting = pending();
            const bool expired = counter_ticks() - start >= ticks;
            if (!waiting) {
                within_budget = !expired;
                break;
            }
            if (expired)
                break;
        }
    }
    asm volatile("clrex" ::: "memory");
    return { !waiting, within_budget };
}
#endif

// Callers check the publication before starting a timed probe.
template <unsigned Probes = 32, typename Ready>
bool spin_until(std::chrono::nanoseconds budget, Ready ready)
{
    const auto probe = [&] {
        for (unsigned i = 0; i < Probes; ++i) {
            if (ready())
                return true;
            spin_pause();
        }
        return false;
    };
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__)
    if (const auto frequency = counter_frequency()) {
        const auto start = counter_ticks();
        const auto ticks = frequency * static_cast<std::uint64_t>(budget.count()) / 1'000'000'000U;
        // Bound even a stalled counter. Expiry here only ends probing.
        for (unsigned i = 0; i < 256U; ++i) {
            if (probe())
                return true;
            if (counter_ticks() - start >= ticks)
                break;
        }
        return false;
    }
#endif
    const auto until = Clock::now() + std::chrono::duration_cast<Clock::duration>(budget);
    do {
        if (probe())
            return true;
    } while (Clock::now() < until);
    return false;
}
}

bool GuestExecutionCoordinator::in_execution_channel() noexcept
{
    return execution_channel_active;
}

struct GuestExecutionCoordinator::Impl {
    enum class State : std::uint32_t { Idle, Submitted, Running, Completed };
    struct alignas(64) Channel {
        std::atomic<State> state { State::Idle };
        std::atomic_bool worker_sleeping {};
        // Only the control owner changes these, before Submitted or after
        // acquiring Completed. The worker never touches them after publication.
        GuestExecutionRequest* request {};
        bool async {};
        // The signal generation and optional native hook belong to one turn.
        // Interrupters never need to dereference the borrowed request.
        std::shared_ptr<execution::NativeInterrupt> interrupt;
        std::atomic_flag interrupt_lock = ATOMIC_FLAG_INIT;
        // Packed turn token: (epoch << 2) | (has_native << 1) | active.
        std::atomic<std::uint64_t> interrupt_state {};

        void lock_interrupt() noexcept
        {
            while (interrupt_lock.test_and_set(std::memory_order_acquire))
                spin_pause();
        }

        void activate_interrupt(GuestExecutionRequest& turn) noexcept
        {
            if (async) {
                turn.cooperation_signal = &cooperation_signal;
                turn.completion_generation = cooperation_signal.generation();
            }
            const bool has_native = turn.native_dispatch && turn.native_dispatch->interrupt_callback;
            if (has_native) {
                lock_interrupt();
                interrupt = turn.native_dispatch->interrupt_callback;
                interrupt_lock.clear(std::memory_order_release);
            }
            const auto next = (interrupt_state.load(std::memory_order_relaxed) + 4U) &
                ~std::uint64_t { 3U };
            interrupt_state.store(next | (has_native ? 3U : 1U), std::memory_order_release);
        }

        void retire_interrupt() noexcept
        {
            const auto prev = interrupt_state.load(std::memory_order_relaxed);
            if (!(prev & 1U))
                return;
            interrupt_state.store(prev & ~std::uint64_t { 3U }, std::memory_order_release);
            if (!(prev & 2U))
                return;
            lock_interrupt();
            auto old = std::move(interrupt);
            interrupt_lock.clear(std::memory_order_release);
            // Destroy the displaced callback outside the lock.
        }

        void request_interrupt() noexcept
        {
            const auto token = interrupt_state.load(std::memory_order_acquire);
            if (!(token & 1U))
                return;
            if (!(token & 2U)) {
                // Non-native turn: signal cooperation without touching native callbacks.
                cooperation_signal.notify();
                return;
            }
            std::shared_ptr<execution::NativeInterrupt> callback;
            lock_interrupt();
            if (interrupt_state.load(std::memory_order_acquire) == token) {
                cooperation_signal.notify();
                callback = interrupt;
            }
            interrupt_lock.clear(std::memory_order_release);
            if (callback)
                callback->interrupt();
        }

        std::mutex work_mutex;
        std::condition_variable work_available;
        execution::GuestCooperationSignal cooperation_signal;
        std::thread worker;
        // Indexed by scheduled processor, independent of the worker carrying it.
        std::uint64_t last_owner { };
    };
    Impl(std::size_t worker_count, CpuTimeSource source, [[maybe_unused]] WorkerAffinity placement)
        : channels(worker_count), cpu_time_source(std::move(source))
    {
#if defined(__ANDROID__)
        // Start with all fast CPUs. The control scope publishes the actual
        // worker split once it has tried to reserve Prime.
        split = placement == WorkerAffinity::Split;
        cpu_set_t allowed {};
        if (placement == WorkerAffinity::Inherit || sched_getaffinity(0, sizeof(allowed), &allowed))
            return;
        const auto clusters = android_cpu_clusters(allowed);
        worker_masks.fast = clusters.worker_mask(allowed, allowed);
        if (split)
            worker_masks.little = clusters.little;
#endif
    }

#if defined(__ANDROID__)
    AndroidWorkerMasks worker_masks;
    bool split {};
#endif
    std::mutex mutex;
    std::condition_variable completion_available;
    // Parked workers retain references across additions at the back.
    std::deque<Channel> channels;
    std::size_t outstanding { };
    // Control owner only. Synchronous workers publish just their state.
    std::uint64_t sync_mask {};
    std::chrono::microseconds completion_spin { 4 }; // Control owner only.
    // Spinning workers read this concurrently with owner-only updates to
    // outstanding and with the control owner's park/unpark handshake.
    alignas(64) std::atomic_bool stopping {};
    alignas(64) std::atomic_bool control_sleeping {};

    // Both sides store before loading, in the same SC order. Either the
    // predicate observes publication or the publisher observes the sleeper
    // and takes mutex across the transition into the condition variable.
    template <typename Ready>
    void wait_for_completion(Ready ready, Clock::time_point deadline = Clock::time_point::max())
    {
        if (ready())
            return;
        std::unique_lock lock { mutex };
        // Each sleep has one notification claim. Re-arm before every
        // predicate check: a targeted wait can wake for a different lane.
        const auto parked_ready = [&] {
            control_sleeping.store(true, std::memory_order_seq_cst);
            return ready();
        };
        if (deadline == Clock::time_point::max())
            completion_available.wait(lock, parked_ready);
        else
            completion_available.wait_until(lock, deadline, parked_ready);
        control_sleeping.store(false, std::memory_order_release);
    }

    void wake_control()
    {
        // Only the first publisher in a burst crosses the park transition.
        // Once claimed, always notify: peers may rely on this wake even if
        // their own completion publication follows our exchange.
        if (!control_sleeping.load(std::memory_order_seq_cst) ||
            !control_sleeping.exchange(false, std::memory_order_seq_cst))
            return;
        std::unique_lock lock { mutex };
        lock.unlock();
        completion_available.notify_one();
    }

    bool uses_mask() const noexcept { return channels.size() <= 64; }

    // Never scan async states here. Reusing a channel between Completed
    // and its bit publication would leave a stale bit for the next turn.
    std::uint64_t completed_sync_mask() const noexcept
    {
        std::uint64_t ready = 0;
        for (auto sync = sync_mask; sync; sync &= sync - 1) {
            const auto index = static_cast<std::size_t>(std::countr_zero(sync));
            if (channels[index].state.load(std::memory_order_seq_cst) == State::Completed)
                ready |= channel_bit(index);
        }
        return ready;
    }

    CpuTimeSource cpu_time_source;
    execution::GuestCooperationSignal commit_signal;
};

GuestExecutionCoordinator::GuestExecutionCoordinator(std::size_t worker_count,
    CpuTimeSource cpu_time_source, WorkerAffinity affinity)
    : impl_ { std::make_unique<Impl>(worker_count, std::move(cpu_time_source), affinity) }
{
    if (worker_count == 0U)
        throw std::invalid_argument { "guest execution requires a channel" };
    try {
        for (std::size_t index = 0; index < worker_count; ++index) {
            impl_->channels[index].worker =
                std::thread([this, index] { worker_loop(index); });
        }
    } catch (...) {
        stop();
        throw;
    }
}

GuestExecutionCoordinator::~GuestExecutionCoordinator()
{
    stop();
}

std::size_t GuestExecutionCoordinator::ensure_channels(std::size_t requested)
{
    std::lock_guard lock { impl_->mutex };
    if (impl_->stopping || impl_->outstanding)
        throw std::logic_error { "cannot grow active guest execution channels" };
    auto& channels = impl_->channels;
    while (channels.size() < requested) {
        const auto index = channels.size();
        try {
            auto& channel = channels.emplace_back();
            channel.worker = std::thread([this, index] { worker_loop(index); });
        } catch (const std::exception&) {
            // Allocation or thread creation can fail under resource pressure.
            // No request has been published, and earlier workers stay valid.
            if (channels.size() > index)
                channels.pop_back();
            break;
        }
    }
    return channels.size();
}

void GuestExecutionCoordinator::stop() noexcept
{
    {
        std::lock_guard lock { impl_->mutex };
        impl_->stopping.store(true, std::memory_order_seq_cst);
    }
#if defined(__aarch64__) && defined(HWCAP_EVTSTRM)
    asm volatile("sev" ::: "memory");
#endif
    for (auto& channel : impl_->channels) {
        std::unique_lock lock { channel.work_mutex };
        lock.unlock();
        channel.work_available.notify_one();
        channel.request_interrupt();
    }
    for (auto& channel : impl_->channels) {
        if (channel.worker.joinable())
            channel.worker.join();
        channel.retire_interrupt();
    }
}

void GuestExecutionCoordinator::submit(GuestExecutionRequest& request)
{
    submit_request(request.channel(), request, false);
}

void GuestExecutionCoordinator::submit_async(std::size_t channel, GuestExecutionRequest& request)
{
    submit_request(channel, request, true);
}

std::size_t GuestExecutionCoordinator::fast_worker_count() const noexcept
{
#if defined(__ANDROID__)
    if (impl_->split) {
        const auto published = AndroidWorkerAffinity::fast_count();
        return std::min(published ? published : impl_->worker_masks.fast_count(), impl_->channels.size());
    }
#endif
    return impl_->channels.size();
}

void GuestExecutionCoordinator::submit_request(std::size_t channel_index,
    GuestExecutionRequest& request, bool async)
{
    if (!request.cpu || channel_index >= impl_->channels.size() ||
        request.scheduled_processor.value_or(0) >= impl_->channels.size())
        throw std::invalid_argument { "guest request requires a CPU and valid channel" };
    if (impl_->stopping)
        throw std::logic_error { "guest execution channels are stopping" };
    auto& channel = impl_->channels[channel_index];
    if (channel.state != Impl::State::Idle)
        throw std::logic_error { "guest execution channel is occupied" };
    // Async admission already reserves a unique CPU, pool slot and processor.
    const auto duplicate = [&] {
        auto remaining = impl_->outstanding;
        for (const auto& other : impl_->channels) {
            if (!remaining)
                break;
            if (!other.request)
                continue;
            --remaining;
            if (other.request->cpu == request.cpu ||
                (other.request->cpu->execution_pool_ == request.cpu->execution_pool_ &&
                    other.request->execution_slot == request.execution_slot) ||
                (request.scheduled_processor &&
                    request.scheduled_processor == other.request->scheduled_processor))
                return true;
        }
        return false;
    };
    if (!async && duplicate())
        throw std::logic_error { "guest CPU already has an outstanding request" };
    if (async) {
        request.host_channel = channel_index;
        request.continuation = nullptr;
    }
    publish(request, nullptr, 0, false, async);
}

void GuestExecutionCoordinator::publish(GuestExecutionRequest& request,
    execution::GuestCooperationSignal* commit_signal,
    std::uint64_t commit_generation, bool control_owner, bool async)
{
    auto& channel = impl_->channels[request.channel()];
    request.cooperation_signal = host_completion_pending_ ? &host_completions_ : nullptr;
    request.completion_generation = polled_completion_generation_;
    request.commit_signal = commit_signal;
    request.commit_generation = commit_generation;
    channel.request = &request;
    channel.async = async;
    channel.activate_interrupt(request);
    ++impl_->outstanding;
    if (!async && impl_->uses_mask())
        impl_->sync_mask |= channel_bit(request.channel());
    channel.state.store(control_owner ? Impl::State::Running : Impl::State::Submitted,
        std::memory_order_seq_cst);
    if (!control_owner && channel.worker_sleeping.load(std::memory_order_seq_cst)) {
        // Cross the waiter's park transition, then let it reacquire the
        // mutex immediately. A spinning worker needs no notification.
        std::unique_lock lock { channel.work_mutex };
        if (!channel.worker_sleeping.load(std::memory_order_seq_cst))
            return;
        lock.unlock();
        channel.work_available.notify_one();
    }
}

bool GuestExecutionCoordinator::has_completed_async_in_mask(std::uint64_t channel_mask) const noexcept
{
    if (completed_mask_.load(std::memory_order_acquire) & channel_mask)
        return true;
    if (!completed_count_.load(std::memory_order_acquire))
        return false;
    // Only pools wider than 64 publish the count. It can precede Completed.
    for (; channel_mask; channel_mask &= channel_mask - 1) {
        const auto index = static_cast<std::size_t>(std::countr_zero(channel_mask));
        const auto& channel = impl_->channels[index];
        if (channel.async && channel.state.load(std::memory_order_acquire) == Impl::State::Completed)
            return true;
    }
    return false;
}

bool GuestExecutionCoordinator::any_completed() const noexcept
{
    if (impl_->uses_mask())
        return completed_mask_.load(std::memory_order_seq_cst) != 0 ||
            impl_->completed_sync_mask() != 0;
    return std::ranges::any_of(impl_->channels, [](const auto& channel) {
        return channel.state.load(std::memory_order_seq_cst) == Impl::State::Completed;
    });
}

GuestExecutionRequest* GuestExecutionCoordinator::release_channel(std::size_t index, bool batch)
{
    auto& channel = impl_->channels[index];
    channel.retire_interrupt();
    auto* request = std::exchange(channel.request, nullptr);
    if (!channel.async) {
        if (impl_->uses_mask())
            impl_->sync_mask &= ~channel_bit(index);
    } else if (!batch) {
        if (impl_->uses_mask())
            completed_mask_.fetch_and(~channel_bit(index), std::memory_order_release);
        else
            completed_count_.fetch_sub(1, std::memory_order_release);
    }
    channel.state.store(Impl::State::Idle, std::memory_order_release);
    --impl_->outstanding;
    return request;
}

GuestExecutionRequest* GuestExecutionCoordinator::wait()
{
    if (!impl_->outstanding)
        return nullptr;
    impl_->wait_for_completion([this] { return any_completed(); });
    if (impl_->uses_mask()) {
        const auto ready = completed_mask_.load(std::memory_order_acquire) | impl_->completed_sync_mask();
        return release_channel(static_cast<std::size_t>(std::countr_zero(ready)));
    }
    for (std::size_t i = 0; i < impl_->channels.size(); ++i)
        if (impl_->channels[i].state.load(std::memory_order_acquire) == Impl::State::Completed)
            return release_channel(i);
    std::terminate();
}

void GuestExecutionCoordinator::poll_host_completions()
{
    polled_completion_generation_ = host_completions_.generation();
}

void GuestExecutionCoordinator::arm_host_completions(bool pending)
{
    host_completion_pending_ = pending;
}

void GuestExecutionCoordinator::notify_host_completion() noexcept
{
    host_completions_.notify(std::memory_order_seq_cst);
    impl_->wake_control();
}

void GuestExecutionCoordinator::interrupt_channel(std::size_t index)
{
    impl_->channels.at(index).request_interrupt();
}

void GuestExecutionCoordinator::collect(std::vector<std::size_t>& completed)
{
    completed.clear();
    if (impl_->uses_mask()) {
        const auto collected_bits = completed_mask_.load(std::memory_order_acquire);
        auto mask = collected_bits | impl_->completed_sync_mask();
        if (!mask)
            return;
        completed.reserve(impl_->outstanding);
        for (; mask; mask &= mask - 1) {
            const auto index = static_cast<std::size_t>(std::countr_zero(mask));
            completed.push_back(index);
            release_channel(index, true);
        }
        // The single owner cannot refill until this batch has been retired.
        // Preserve bits published concurrently by other workers.
        if (collected_bits)
            completed_mask_.fetch_and(~collected_bits, std::memory_order_release);
        return;
    }
    completed.reserve(impl_->outstanding);
    std::size_t collected_async = 0;
    for (std::size_t i = 0; i < impl_->channels.size(); ++i) {
        if (impl_->channels[i].state.load(std::memory_order_acquire) != Impl::State::Completed)
            continue;
        completed.push_back(i);
        collected_async += impl_->channels[i].async;
        release_channel(i, true);
        if (!impl_->outstanding)
            break;
    }
    // There is only one collector. Ownership still transfers through each
    // Completed state, so the advisory count can be retired in one RMW.
    if (collected_async)
        completed_count_.fetch_sub(collected_async, std::memory_order_release);
}

void GuestExecutionCoordinator::try_collect_completed(std::vector<std::size_t>& completed)
{
    if (has_completed_async())
        collect(completed);
    else
        completed.clear();
}

void GuestExecutionCoordinator::wait_any(Clock::time_point deadline,
    std::vector<std::size_t>& completed)
{
    using namespace std::chrono_literals;
    if (!impl_->outstanding) {
        completed.clear();
        return;
    }
    const bool masked = impl_->uses_mask();
    const auto host_ready = [&] {
        return host_completions_.generation() != polled_completion_generation_;
    };
    const auto ready = [&] {
        if (masked)
            return completed_mask_.load(std::memory_order_acquire) != 0 || host_ready();
        // Wide pools increment the advisory count before publishing Completed.
        return host_ready() || (completed_count_.load(std::memory_order_acquire) && any_completed());
    };
    if (ready())
        return collect(completed);
    auto& spin = impl_->completion_spin;
    auto budget = std::chrono::nanoseconds { spin };
#if defined(__aarch64__) && defined(HWCAP_EVTSTRM)
    bool allow_event_wait = masked && !host_completion_pending_;
#endif
    if (deadline != Clock::time_point::max()) {
        const auto now = Clock::now();
        if (now >= deadline)
            return collect(completed);
        const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now);
#if defined(__aarch64__) && defined(HWCAP_EVTSTRM)
        allow_event_wait = allow_event_wait && remaining >= 120us;
#endif
        budget = std::min(budget, remaining);
    }
    const auto probe = [&]() -> std::pair<bool, bool> {
#if defined(__aarch64__) && defined(HWCAP_EVTSTRM)
        if (allow_event_wait && has_event_stream()) {
            static_assert(sizeof(completed_mask_) == sizeof(std::uint64_t));
            const auto wait = wait_for_event(budget, [&] {
                std::uint64_t mask;
                asm volatile("ldxr %x0, [%1]" : "=&r"(mask) : "r"(&completed_mask_) : "memory");
                return !mask && !host_ready();
            });
            return { wait.ready, wait.within_budget };
        }
#endif
        const bool hit = spin_until(budget, ready);
        return { hit, hit };
    };
    if (const auto [hit, within_budget] = probe(); hit) {
        spin = within_budget ? std::min(spin + 1us, 10us) : std::max(spin / 2, 1us);
        return collect(completed);
    }
    // Long compute slices and host waits should go straight back to sleep
    // after a short probe. Only nearby completions grow the next probe.
    const bool clipped = budget < spin;
    spin = std::max(spin / 2, 1us);
    // Only a timer-clipped probe merits another clock sample. Never decide
    // that a deadline expired from an estimated cycle count.
    if (!clipped || Clock::now() < deadline)
        impl_->wait_for_completion([this] {
            return host_completions_.generation(std::memory_order_seq_cst) != polled_completion_generation_ ||
                any_completed();
        }, deadline);
    collect(completed);
}

void GuestExecutionCoordinator::wait_channel(std::size_t index)
{
    auto& channel = impl_->channels.at(index);
    if (channel.state.load(std::memory_order_acquire) == Impl::State::Idle)
        return;
    impl_->wait_for_completion([&] {
        if (channel.async && impl_->uses_mask())
            return (completed_mask_.load(std::memory_order_seq_cst) & channel_bit(index)) != 0;
        return channel.state.load(std::memory_order_seq_cst) == Impl::State::Completed;
    });
    release_channel(index);
}

void GuestExecutionCoordinator::drain_all(std::vector<std::size_t>& completed)
{
    impl_->wait_for_completion([this] {
        if (impl_->uses_mask()) {
            const auto ready = completed_mask_.load(std::memory_order_seq_cst) |
                impl_->completed_sync_mask();
            return static_cast<std::size_t>(std::popcount(ready)) == impl_->outstanding;
        }
        return std::ranges::none_of(impl_->channels, [](const auto& channel) {
            const auto state = channel.state.load(std::memory_order_seq_cst);
            return state == Impl::State::Submitted || state == Impl::State::Running;
        });
    });
    collect(completed);
}

void GuestExecutionCoordinator::run(std::span<GuestExecutionRequest*> requests,
    const std::function<void()>& service_host)
{
    run_window(requests, service_host, false);
}

void GuestExecutionCoordinator::run_with_control_lane(
    std::span<GuestExecutionRequest*> requests,
    const std::function<void()>& service_host)
{
    run_window(requests, service_host, true);
}

void GuestExecutionCoordinator::run_window(
    std::span<GuestExecutionRequest*> requests,
    const std::function<void()>& service_host, bool use_control_lane)
{
    if (impl_->outstanding != 0U)
        throw std::logic_error { "guest execution windows cannot overlap" };
    if (impl_->stopping)
        throw std::logic_error { "guest execution channels are stopping" };
    // Validate before dispatch so a malformed window cannot partially execute.
    for (std::size_t i = 0; i < requests.size(); ++i) {
        if (!requests[i] || !requests[i]->cpu)
            throw std::invalid_argument { "invalid guest execution request" };
        const auto channel = requests[i]->channel();
        if (channel >= impl_->channels.size() ||
            requests[i]->scheduled_processor.value_or(0) >= impl_->channels.size())
            throw std::invalid_argument { "invalid guest execution channel" };
        for (std::size_t j = 0; j < i; ++j)
            if (requests[i]->cpu == requests[j]->cpu ||
                channel == requests[j]->channel() ||
                (requests[i]->scheduled_processor &&
                    requests[i]->scheduled_processor == requests[j]->scheduled_processor) ||
                (requests[i]->cpu->execution_pool_ == requests[j]->cpu->execution_pool_ &&
                    requests[i]->execution_slot == requests[j]->execution_slot))
                throw std::invalid_argument { "duplicate guest execution channel, processor, CPU or pool slot" };
    }
    if (requests.empty())
        return;
    auto next_host_service = service_host
        ? Clock::now() + std::chrono::milliseconds { 1 } : Clock::time_point::max();
    // Capture once before any worker can run. A late-starting lane must
    // still observe an SVC completed by an earlier lane in this window.
    auto* commit_signal = requests.size() > 1U ? &impl_->commit_signal : nullptr;
    const auto commit_generation = impl_->commit_signal.generation();
    // Preserve scheduler order and every physical slot. Only the carrier of
    // the first selected lane changes; its worker stays idle for this window.
    auto* control_request = use_control_lane && requests.size() > 1U
        ? requests.front() : nullptr;
    for (auto* request : requests)
        publish(*request, commit_signal, commit_generation,
            request == control_request);

    try {
        if (control_request) {
            std::exception_ptr execution_error;
            try {
                execute_on_channel(*control_request);
            } catch (...) {
                execution_error = std::current_exception();
            }
            impl_->channels[control_request->channel()].state =
                Impl::State::Completed;
            if (execution_error)
                std::rethrow_exception(execution_error);
        }
        while (impl_->outstanding != 0U) {
            impl_->wait_for_completion([this] { return any_completed(); },
                service_host ? next_host_service : Clock::time_point::max());
            for (std::size_t i = 0; i < impl_->channels.size(); ++i)
                if (impl_->channels[i].state.load(std::memory_order_acquire) == Impl::State::Completed)
                    release_channel(i);
            if (service_host && std::chrono::steady_clock::now() >= next_host_service) {
                service_host();
                next_host_service = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds { 1 };
            }
        }
    } catch (...) {
        while (wait()) { }
        throw;
    }
}

void GuestExecutionCoordinator::run_on_control_owner(GuestExecutionRequest& request,
    const std::function<void()>& service_host)
{
    const auto host_service_deadline = service_host
        ? Clock::now() + std::chrono::milliseconds { 1 } : Clock::time_point::max();
    if (impl_->outstanding != 0U || impl_->stopping ||
        !request.cpu || request.channel() >= impl_->channels.size() ||
        request.scheduled_processor.value_or(0) >= impl_->channels.size())
        throw std::logic_error { "invalid control-owner execution window" };
    if (impl_->channels[request.channel()].state != Impl::State::Idle)
        throw std::logic_error { "control-owner execution channel is occupied" };
    publish(request, nullptr, impl_->commit_signal.generation(), true);
    try {
        execute_on_channel(request);
    } catch (...) {
        release_channel(request.channel());
        throw;
    }
    release_channel(request.channel());
    // Frontend collection continues independently during execute(). Deliver its
    // retained commands on the same overdue final boundary as run(singleton).
    if (service_host && std::chrono::steady_clock::now() >= host_service_deadline)
        service_host();
}

void GuestExecutionCoordinator::execute_direct_on_control_owner(GuestExecutionRequest& request,
    const std::function<void()>& service_host)
{
    if (!request.cpu || request.scheduled_processor)
        throw std::logic_error { "direct execution requires an independent CPU" };
    const auto deadline = service_host
        ? Clock::now() + std::chrono::milliseconds { 1 } : Clock::time_point::max();
    request.cooperation_signal = host_completion_pending_ ? &host_completions_ : nullptr;
    request.completion_generation = polled_completion_generation_;
    request.commit_signal = nullptr;
    request.commit_generation = 0;
    execute_on_channel(request);
    if (service_host && std::chrono::steady_clock::now() >= deadline)
        service_host();
}

void GuestExecutionCoordinator::execute_on_channel(GuestExecutionRequest& request)
{
    struct ChannelScope {
        bool previous { std::exchange(execution_channel_active, true) };
        ~ChannelScope() { execution_channel_active = previous; }
    } scope;
    const auto cpu_started = impl_->cpu_time_source ? impl_->cpu_time_source() : 0U;
    if (auto* timing = request.native_dispatch ? request.native_dispatch->timing : nullptr) {
        timing->pc = request.cpu->registers()[15];
        const auto begin = std::chrono::steady_clock::now();
        execute_bound(request, request.scheduled_processor
            ? &impl_->channels[*request.scheduled_processor].last_owner : nullptr);
        timing->wall = std::chrono::steady_clock::now() - begin;
    } else {
        execute_bound(request, request.scheduled_processor
            ? &impl_->channels[*request.scheduled_processor].last_owner : nullptr);
    }
    if (!request.tick_budget_only && request.yield_peers_on_completion)
        request.completed_at = std::chrono::steady_clock::now();
    if (!request.tick_budget_only && request.commit_signal &&
        (request.result.svc || request.yield_peers_on_completion))
        request.commit_signal->notify();
    if (impl_->cpu_time_source && !request.skipped_before_entry)
        request.cpu_time_ns = impl_->cpu_time_source() - cpu_started;
}

void GuestExecutionCoordinator::execute(GuestExecutionRequest& request) noexcept
{
    execute_bound(request, nullptr);
}

void GuestExecutionCoordinator::execute_bound(GuestExecutionRequest& request,
    std::uint64_t* processor_owner) noexcept
{
    request.result = { };
    request.error = nullptr;
    request.cpu_time_ns = 0;
    request.skipped_before_entry = false;
    try {
        const execution::GuestCooperationScope cooperation {
            request.tick_budget_only ? nullptr : request.cooperation_signal, request.completion_generation,
            request.tick_budget_only ? nullptr : request.commit_signal, request.commit_generation };
        if (!request.tick_budget_only && request.absolute_deadline) {
            request.host_deadline = std::min(request.host_deadline, *request.absolute_deadline);
            // Avoid acquiring a VM lease for an expired turn. With no lease,
            // the entry sample below already checks the same deadline.
            if (request.exclusive_memory && (execution::GuestCooperationScope::requested() ||
                (request.host_deadline != Clock::time_point::max() && Clock::now() >= request.host_deadline))) {
                request.skipped_before_entry = true;
                request.result.host_yielded = true;
                return;
            }
        }
        std::optional<execution::NativeDispatchScope> native;
        if (request.native_dispatch)
            native.emplace(*request.native_dispatch);
        std::optional<AddressSpace::ExclusiveAccess> access;
        if (request.exclusive_memory)
            access.emplace(*request.exclusive_memory);
        // Acquiring the VM can itself consume the rest of the peer window.
        // One post-lease sample starts the turn and bounds its first run.
        const auto entered = !request.tick_budget_only && (!request.single_step || request.absolute_deadline)
            ? Clock::now() : Clock::time_point {};
        if (!request.tick_budget_only && request.absolute_deadline) {
            if (entered >= request.host_deadline || execution::GuestCooperationScope::requested()) {
                request.skipped_before_entry = true;
                request.result.host_yielded = true;
                return;
            }
            const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
                request.host_deadline - entered);
            request.host_slice_budget = std::min(request.host_slice_budget, remaining);
        }
        const auto enter = [&] {
            if (request.on_serial_entry)
                request.on_serial_entry();
            // A skipped carrier never switches the processor's ARM exclusive
            // monitor. Invalidate on a real A -> B -> A switch across pools.
            if (processor_owner) {
                auto& cpu = *request.cpu;
                if (cpu.last_scheduled_processor_ != request.scheduled_processor ||
                    *processor_owner != cpu.execution_incarnation_)
                    cpu.last_native_execution_slot_.reset();
                cpu.last_scheduled_processor_ = request.scheduled_processor;
                *processor_owner = cpu.execution_incarnation_;
            }
        };
        if (request.single_step || request.tick_budget_only) {
            enter();
            request.result = request.single_step || request.progress_step
                ? request.cpu->step(request.execution_slot)
                : request.cpu->run(request.tick_budget, request.execution_slot);
            return;
        }
        auto deadline = std::min(request.host_deadline, entered + request.host_slice_budget);
        if (request.new_host_turn)
            request.host_deadline = deadline;
        if (deadline <= entered) {
            request.skipped_before_entry = true;
            request.result.host_yielded = true;
            return;
        }
        // Entry already checked cooperation and capped the first run by
        // both deadlines. Only a resumed turn needs a fresh sample.
        enter();
        if (request.progress_step) {
            request.result = request.cpu->step(request.execution_slot);
            return;
        }
        request.result = request.cpu->run_cooperatively(request.tick_budget,
            std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - entered), request.execution_slot);
        while (request.continuation && request.result.reason == Dynarmic::HaltReason::UserDefined5) {
            if ((request.cooperation_signal && (!request.native_dispatch ||
                    execution::GuestCooperationScope::requested())) ||
                request.commit_signal ||
                (request.result.file_page_fault && !request.exclusive_memory) ||
                request.result.host_yielded || request.result.fault ||
                request.result.architectural_exception ||
                !request.result.exception.empty() || request.result.debug_breakpoint ||
                request.result.ticks_consumed >= request.tick_budget)
                break;
            if (request.continue_until_host_deadline && !request.result.file_page_fault)
                deadline = request.host_deadline;
            if (!request.continuation->resume(*request.cpu, request.result, deadline))
                break;
            // A resumed completion can deliver a signal or change credentials.
            if (request.native_dispatch)
                request.native_dispatch->entry.view.reset();
            // The core consumed this implementation boundary. Its Guest
            // ticks remain in result, while the next run supplies the stop.
            request.result.reason = {};
            request.result.svc.reset();
            const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
                deadline - Clock::now());
            if (remaining <= std::chrono::nanoseconds::zero() ||
                (request.absolute_deadline && execution::GuestCooperationScope::requested())) {
                request.result.host_yielded = true;
                break;
            }
            auto part = request.cpu->run_cooperatively(
                request.tick_budget - request.result.ticks_consumed,
                std::min(remaining, request.host_slice_budget), request.execution_slot);
            request.result.backend_switch = part.backend_switch;
            accumulate_cpu_run(request.result, std::move(part));
        }
    } catch (...) {
        request.error = std::current_exception();
    }
}

void GuestExecutionCoordinator::worker_loop(std::size_t index)
{
#if defined(__linux__) || defined(__ANDROID__)
    char name[32];
    std::snprintf(name, sizeof(name), "ilemu-lane-%zu", index + 1);
    pthread_setname_np(pthread_self(), name);
#endif
#if defined(__ANDROID__)
    std::optional<AndroidWorkerAffinity> placement;
    unsigned placement_checks = 0, placement_generation = 0;
    if (impl_->split) {
        reset_android_child_nice();
        placement.emplace(impl_->worker_masks, index, AndroidWorkerAffinity::Kind::Lane);
    } else if (const auto& mask = impl_->worker_masks.fast; CPU_COUNT(&mask))
        sched_setaffinity(0, sizeof(mask), &mask);
#endif
    // Deque growth is serialized with this initial lookup. The reference
    // remains valid when the owner adds channels between windows.
    std::unique_lock lock { impl_->mutex };
    auto& channel = impl_->channels[index];
    lock.unlock();
    std::unique_lock work_lock { channel.work_mutex, std::defer_lock };
    const auto ready = [&] {
        return channel.state.load(std::memory_order_acquire) == Impl::State::Submitted ||
            impl_->stopping.load(std::memory_order_acquire);
    };
    using namespace std::chrono_literals;
    const auto wait_for_refill = [&](std::chrono::microseconds budget) -> std::pair<bool, bool> {
#if defined(__aarch64__) && defined(HWCAP_EVTSTRM)
        if (has_event_stream()) {
            static_assert(sizeof(channel.state) == sizeof(std::uint32_t));
            const auto wait = wait_for_event(budget, [&] {
                std::uint32_t state;
                asm volatile("ldxr %w0, [%1]" : "=&r"(state) : "r"(&channel.state) : "memory");
                return state != static_cast<std::uint32_t>(Impl::State::Submitted) &&
                    !impl_->stopping.load(std::memory_order_acquire);
            });
            return { wait.ready, wait.within_budget };
        }
#endif
        const bool hit = spin_until(budget, ready);
        return { hit, hit };
    };
    auto refill_spin = 12us;
    for (;;) {
        if (!ready()) {
            work_lock.lock();
            channel.worker_sleeping.store(true, std::memory_order_seq_cst);
            // Completed may still await collection, and Running may belong
            // to the control owner. Only Submitted gives this worker a turn.
            channel.work_available.wait(work_lock, [&] {
                return channel.state.load(std::memory_order_seq_cst) == Impl::State::Submitted ||
                    impl_->stopping.load(std::memory_order_acquire);
            });
            channel.worker_sleeping.store(false, std::memory_order_release);
            work_lock.unlock();
        }
        if (channel.state.load(std::memory_order_acquire) != Impl::State::Submitted)
            return;
        channel.state.store(Impl::State::Running, std::memory_order_relaxed);
#if defined(__ANDROID__)
        if (placement) {
            const auto generation = AndroidWorkerAffinity::generation();
            if (generation != placement_generation || ++placement_checks % 1024U == 0) {
                placement->check_lane();
                placement_generation = generation;
            }
        }
#endif
        const bool async = channel.async;
        execute_on_channel(*channel.request);
        if (async && channel.request->native_dispatch && performance_counters().enabled())
            channel.request->completed_at = Clock::now();
        // Masked async waiters test only the bit. Its SC publication orders
        // Completed before collection and precedes wake_control's SC probe.
        // State-scanning waiters need the same SC edge on Completed itself.
        if (async && impl_->uses_mask()) {
            channel.state.store(Impl::State::Completed, std::memory_order_release);
            completed_mask_.fetch_or(channel_bit(index), std::memory_order_seq_cst);
        } else {
            if (async)
                completed_count_.fetch_add(1, std::memory_order_acq_rel);
            channel.state.store(Impl::State::Completed, std::memory_order_seq_cst);
        }
        impl_->wake_control();
        if (async && !ready()) {
            // Keep the full SVC refill window even after a slow turn.
            auto [refilled, within_budget] = wait_for_refill(refill_spin);
            // Collection can consume almost the whole probe when the owner
            // had to wake. Allow one short commit-to-refill interval only
            // after ownership has actually returned to the scheduler.
            if (!refilled && channel.state.load(std::memory_order_acquire) == Impl::State::Idle)
                within_budget = spin_until(4us, ready);
            if (within_budget)
                refill_spin = std::min(refill_spin + 2us, 20us);
            else if (channel.state.load(std::memory_order_acquire) == Impl::State::Completed)
                refill_spin = std::max(refill_spin / 2, 2us);
            else
                refill_spin = std::min(refill_spin + 1us, 12us);
        }
    }
}

} // namespace ilemu
