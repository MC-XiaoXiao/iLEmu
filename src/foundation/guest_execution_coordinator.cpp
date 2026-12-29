// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Run scheduler-selected guest CPU batches on coordinated host
// execution lanes.

#include "foundation/guest_execution_coordinator.hpp"
#include "foundation/cpu_run_result.hpp"

#include <algorithm>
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
#endif

namespace ilemu {

namespace {
thread_local bool execution_channel_active { };

using Clock = std::chrono::steady_clock;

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

#if defined(__aarch64__)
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

template <typename Ready>
bool spin_until(std::chrono::nanoseconds budget, Ready ready,
    Clock::time_point deadline = Clock::time_point::max())
{
#if defined(__aarch64__)
    const auto start = counter_ticks();
    if (deadline != Clock::time_point::max()) {
        const auto now = Clock::now();
        if (now >= deadline)
            return false;
        budget = std::min(budget, std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now));
    }
    const auto ticks = counter_frequency() * static_cast<std::uint64_t>(budget.count()) / 1'000'000'000U;
    constexpr unsigned max_outer_iters = 65536U;
    unsigned outer_iters = 0;
    const auto spinning = [&] {
        return ++outer_iters < max_outer_iters && counter_ticks() - start < ticks;
    };
#else
    const auto now = Clock::now();
    if (now >= deadline)
        return false;
    const auto until = std::min(now + std::chrono::duration_cast<Clock::duration>(budget), deadline);
    const auto spinning = [until] { return Clock::now() < until; };
#endif
    do {
        for (unsigned i = 0; i < 32U; ++i) {
            if (ready())
                return true;
            spin_pause();
        }
    } while (spinning());
    return false;
}
}

bool GuestExecutionCoordinator::in_execution_channel() noexcept
{
    return execution_channel_active;
}

struct GuestExecutionCoordinator::Impl {
    enum class State { Idle, Submitted, Running, Completed };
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
        bool interrupt_active { false };

        void lock_interrupt() noexcept
        {
            while (interrupt_lock.test_and_set(std::memory_order_acquire))
                spin_pause();
        }

        void activate_interrupt(GuestExecutionRequest& turn) noexcept
        {
            lock_interrupt();
            if (async) {
                turn.cooperation_signal = &cooperation_signal;
                turn.completion_generation = cooperation_signal.generation();
            }
            interrupt = turn.native_dispatch ? turn.native_dispatch->interrupt_callback : nullptr;
            interrupt_active = true;
            interrupt_lock.clear(std::memory_order_release);
        }

        void retire_interrupt() noexcept
        {
            lock_interrupt();
            interrupt_active = false;
            auto old = std::move(interrupt);
            interrupt_lock.clear(std::memory_order_release);
            // Destroy the displaced callback outside the lock.
        }

        void request_interrupt() noexcept
        {
            std::shared_ptr<execution::NativeInterrupt> callback;
            lock_interrupt();
            if (interrupt_active) {
                cooperation_signal.notify();
                callback = interrupt;
            }
            interrupt_lock.clear(std::memory_order_release);
            if (callback)
                callback->interrupt();
        }

        std::condition_variable work_available;
        execution::GuestCooperationSignal cooperation_signal;
        std::thread worker;
        // Indexed by scheduled processor, independent of the worker carrying it.
        std::uint64_t last_owner { };
#if defined(__ANDROID__)
        bool affinity_initialized {};
#endif
    };
    Impl(std::size_t worker_count, CpuTimeSource source)
        : channels(worker_count), cpu_time_source(std::move(source))
    {
#if defined(__ANDROID__)
        // Capture the session mask before the control owner selects a prime CPU.
        have_affinity = sched_getaffinity(0, sizeof(affinity), &affinity) == 0;
#endif
    }

#if defined(__ANDROID__)
    cpu_set_t affinity {};
    bool peer_affinity_selected {};
    bool have_affinity {};
#endif
    std::mutex mutex;
    std::condition_variable completion_available;
    // Parked workers retain references across additions at the back.
    std::deque<Channel> channels;
    std::size_t outstanding { };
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
        control_sleeping.store(true, std::memory_order_seq_cst);
        if (deadline == Clock::time_point::max())
            completion_available.wait(lock, ready);
        else
            completion_available.wait_until(lock, deadline, ready);
        control_sleeping.store(false, std::memory_order_release);
    }

    void wake_control()
    {
        if (control_sleeping.load(std::memory_order_seq_cst)) {
            std::lock_guard lock { mutex };
            // A peer may have woken the owner while we waited for the lock.
            if (control_sleeping.load(std::memory_order_seq_cst))
                completion_available.notify_one();
        }
    }

    bool any_completed() const
    {
        return std::ranges::any_of(channels, [](const auto& channel) {
            return channel.state.load(std::memory_order_seq_cst) == State::Completed;
        });
    }

    CpuTimeSource cpu_time_source;
    execution::GuestCooperationSignal commit_signal;
};

GuestExecutionCoordinator::GuestExecutionCoordinator(std::size_t worker_count,
    CpuTimeSource cpu_time_source)
    : impl_ { std::make_unique<Impl>(worker_count, std::move(cpu_time_source)) }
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
        impl_->stopping = true;
    }
    for (auto& channel : impl_->channels) {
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
    for (const auto& other : impl_->channels)
        if (other.request && (other.request->cpu == request.cpu ||
                (other.request->cpu->execution_pool_ == request.cpu->execution_pool_ &&
                    other.request->execution_slot == request.execution_slot) ||
                (request.scheduled_processor &&
                    request.scheduled_processor == other.request->scheduled_processor)))
            throw std::logic_error { "guest CPU already has an outstanding request" };
    if (async) {
#if defined(__ANDROID__)
        // The control scope selects the prime after worker creation. Reserve
        // it only when the owner actually obtained a dedicated CPU.
        if (!impl_->peer_affinity_selected) {
            impl_->peer_affinity_selected = true;
            cpu_set_t owner {};
            if (impl_->have_affinity && CPU_COUNT(&impl_->affinity) > 1 &&
                sched_getaffinity(0, sizeof(owner), &owner) == 0 && CPU_COUNT(&owner) == 1) {
                cpu_set_t common {};
                CPU_AND(&common, &impl_->affinity, &owner);
                CPU_XOR(&impl_->affinity, &impl_->affinity, &common);
            }
        }
#endif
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
    channel.state.store(control_owner ? Impl::State::Running : Impl::State::Submitted,
        std::memory_order_seq_cst);
    if (!control_owner && channel.worker_sleeping.load(std::memory_order_seq_cst)) {
        std::lock_guard lock { impl_->mutex };
        channel.work_available.notify_one();
    }
}

GuestExecutionRequest* GuestExecutionCoordinator::release_channel(
    std::size_t index, std::size_t* collected_async)
{
    auto& channel = impl_->channels[index];
    channel.retire_interrupt();
    auto* request = std::exchange(channel.request, nullptr);
    if (channel.async) {
        if (collected_async)
            ++*collected_async;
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
    impl_->wait_for_completion([this] { return impl_->any_completed(); });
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
    completed.reserve(impl_->outstanding);
    std::size_t collected_async = 0;
    for (std::size_t i = 0; i < impl_->channels.size(); ++i) {
        if (impl_->channels[i].state.load(std::memory_order_acquire) != Impl::State::Completed)
            continue;
        completed.push_back(i);
        release_channel(i, &collected_async);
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
    const auto ready = [this] {
        return has_completed_async() || host_completions_.generation() != polled_completion_generation_;
    };
    completed.clear();
    if (!impl_->outstanding)
        return;
    // The count is an early hint. If the publisher is between increment
    // and Completed, wait for the actual transfer of request ownership.
    if (ready() || spin_until(std::chrono::microseconds { 10 }, ready, deadline)) {
        collect(completed);
        if (!completed.empty() || host_completions_.generation() != polled_completion_generation_)
            return;
    }
    if (Clock::now() < deadline)
        impl_->wait_for_completion([this] {
            return host_completions_.generation(std::memory_order_seq_cst) != polled_completion_generation_ ||
                impl_->any_completed();
        }, deadline);
    collect(completed);
}

void GuestExecutionCoordinator::wait_channel(std::size_t index)
{
    auto& channel = impl_->channels.at(index);
    if (channel.state.load(std::memory_order_acquire) == Impl::State::Idle)
        return;
    impl_->wait_for_completion([&] {
        return channel.state.load(std::memory_order_seq_cst) == Impl::State::Completed;
    });
    release_channel(index);
}

void GuestExecutionCoordinator::drain_all(std::vector<std::size_t>& completed)
{
    impl_->wait_for_completion([this] {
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
            impl_->wait_for_completion([this] { return impl_->any_completed(); },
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
            if (Clock::now() >= request.host_deadline || execution::GuestCooperationScope::requested()) {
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
            const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
                request.host_deadline - entered);
            if (remaining <= std::chrono::nanoseconds::zero() ||
                execution::GuestCooperationScope::requested()) {
                request.skipped_before_entry = true;
                request.result.host_yielded = true;
                return;
            }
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
        // A recovery step has no cooperative timer. Admit one instruction
        // only if the external deadlines still allow execution at entry.
        if (request.progress_step && deadline > entered) {
            enter();
            request.result = request.cpu->step(request.execution_slot);
            return;
        }
        bool entered_cpu = false;
        for (;;) {
            const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
                deadline - (entered_cpu ? Clock::now() : entered));
            if (remaining <= std::chrono::nanoseconds::zero() ||
                (request.absolute_deadline && execution::GuestCooperationScope::requested())) {
                request.skipped_before_entry = !entered_cpu && !request.native_dispatch;
                request.result.host_yielded = true;
                break;
            }
            if (!entered_cpu) {
                enter();
                entered_cpu = true;
                request.result = request.cpu->run_cooperatively(request.tick_budget,
                    std::min(remaining, request.host_slice_budget), request.execution_slot);
            } else {
                auto part = request.cpu->run_cooperatively(
                    request.tick_budget - request.result.ticks_consumed,
                    std::min(remaining, request.host_slice_budget), request.execution_slot);
                const auto backend_switch = part.backend_switch;
                accumulate_cpu_run(request.result, std::move(part));
                request.result.backend_switch = backend_switch;
            }
            if (!request.continuation ||
                (request.cooperation_signal && (!request.native_dispatch ||
                    execution::GuestCooperationScope::requested())) ||
                request.commit_signal ||
                (request.result.file_page_fault && !request.exclusive_memory) ||
                request.result.reason != Dynarmic::HaltReason::UserDefined5 ||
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
    // Deque growth is serialized with this initial lookup. The reference
    // remains valid when the owner adds channels between windows.
    std::unique_lock lock { impl_->mutex };
    auto& channel = impl_->channels[index];
    lock.unlock();
    const auto ready = [&] {
        return channel.state.load(std::memory_order_acquire) == Impl::State::Submitted ||
            impl_->stopping.load(std::memory_order_acquire);
    };
    using namespace std::chrono_literals;
    auto refill_spin = 12us;
    for (;;) {
        if (!ready()) {
            lock.lock();
            channel.worker_sleeping.store(true, std::memory_order_seq_cst);
            // Completed may still await collection, and Running may belong
            // to the control owner. Only Submitted gives this worker a turn.
            channel.work_available.wait(lock, [&] {
                return channel.state.load(std::memory_order_seq_cst) == Impl::State::Submitted ||
                    impl_->stopping.load(std::memory_order_acquire);
            });
            channel.worker_sleeping.store(false, std::memory_order_release);
            lock.unlock();
        }
        if (channel.state.load(std::memory_order_acquire) != Impl::State::Submitted)
            return;
#if defined(__ANDROID__)
        if (channel.async && !channel.affinity_initialized && impl_->have_affinity) {
            sched_setaffinity(0, sizeof(impl_->affinity), &impl_->affinity);
            channel.affinity_initialized = true;
        }
#endif
        channel.state.store(Impl::State::Running, std::memory_order_relaxed);
        const bool async = channel.async;
        execute_on_channel(*channel.request);
        if (async)
            completed_count_.fetch_add(1, std::memory_order_acq_rel);
        channel.state.store(Impl::State::Completed, std::memory_order_seq_cst);
        impl_->wake_control();
        if (async && !ready()) {
            // A quick refill is evidence for a short burst. Back off when
            // the owner is still busy with the previous completion. If it
            // collected us during the spin, keep probing for a nearby refill.
            if (spin_until(refill_spin, ready))
                refill_spin = std::min(refill_spin + 2us, 20us);
            else if (channel.state.load(std::memory_order_acquire) == Impl::State::Completed)
                refill_spin = std::max(refill_spin / 2, 2us);
            else
                refill_spin = std::min(refill_spin + 1us, 12us);
        }
    }
}

} // namespace ilemu
