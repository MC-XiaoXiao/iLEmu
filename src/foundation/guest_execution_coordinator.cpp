// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Run scheduler-selected guest CPU batches on coordinated host
// execution lanes.

#include "foundation/guest_execution_coordinator.hpp"
#include "foundation/cpu_run_result.hpp"
#include "foundation/guest_kernel_phase.hpp"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace ilemu {

namespace {
thread_local bool execution_channel_active { };
}

bool GuestExecutionCoordinator::in_execution_channel() noexcept
{
    return execution_channel_active;
}

struct GuestExecutionCoordinator::Impl {
    struct Channel {
        std::condition_variable work_available;
        std::thread worker;
        GuestExecutionRequest* request { };
    };

    Impl(std::size_t worker_count, CpuTimeSource source)
        : channels(worker_count)
        , cpu_time_source(std::move(source))
    {
    }

    std::mutex mutex;
    std::condition_variable completion_available;
    std::vector<Channel> channels;
    std::size_t batch_size { };
    std::size_t completed { };
    bool notify_on_partial_completion { };
    bool stopping { };
    CpuTimeSource cpu_time_source;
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

void GuestExecutionCoordinator::stop() noexcept
{
    {
        std::lock_guard lock { impl_->mutex };
        impl_->stopping = true;
    }
    for (auto& channel : impl_->channels)
        channel.work_available.notify_one();
    for (auto& channel : impl_->channels)
        if (channel.worker.joinable())
            channel.worker.join();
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
    host_completions_.notify();
}

void GuestExecutionCoordinator::run(std::span<GuestExecutionRequest*> requests,
    const std::function<void()>& service_host)
{
    std::unique_lock lock { impl_->mutex };
    if (impl_->batch_size != 0U)
        throw std::logic_error { "guest execution windows cannot overlap" };
    if (requests.empty())
        return;
    // Validate before dispatch so a malformed window cannot partially execute.
    for (std::size_t i = 0; i < requests.size(); ++i) {
        if (!requests[i] || !requests[i]->cpu ||
            requests[i]->execution_slot >= impl_->channels.size())
            throw std::invalid_argument { "invalid guest execution request" };
        for (std::size_t j = 0; j < i; ++j)
            if (requests[i]->cpu == requests[j]->cpu ||
                requests[i]->execution_slot == requests[j]->execution_slot)
                throw std::invalid_argument { "duplicate guest execution channel or CPU" };
    }
    impl_->batch_size = requests.size();
    impl_->completed = 0;
    impl_->notify_on_partial_completion = static_cast<bool>(service_host);
    const auto* cooperation_signal = host_completion_pending_ ? &host_completions_ : nullptr;
    const bool deferred = requests.size() > 1U;
    for (auto* request : requests) {
        request->deferred_kernel_dispatch = deferred;
        request->cooperation_signal = cooperation_signal;
        request->completion_generation = polled_completion_generation_;
        auto& channel = impl_->channels[request->execution_slot];
        channel.request = request;
        channel.work_available.notify_one();
    }

    const auto complete = [this] { return impl_->completed == impl_->batch_size; };
    if (service_host) {
        std::size_t observed = 0;
        while (!complete()) {
            impl_->completion_available.wait_for(lock, std::chrono::milliseconds { 1 },
                [this, observed] { return impl_->completed != observed; });
            observed = impl_->completed;
            if (complete())
                break;
            lock.unlock();
            try {
                service_host();
            } catch (...) {
                lock.lock();
                impl_->completion_available.wait(lock, complete);
                impl_->batch_size = 0;
                throw;
            }
            lock.lock();
        }
    } else {
        impl_->completion_available.wait(lock, complete);
    }
    impl_->batch_size = 0;
}

void GuestExecutionCoordinator::execute(GuestExecutionRequest& request) noexcept
{
#ifndef NDEBUG
    const GuestKernelPhase phase { request.deferred_kernel_dispatch };
#endif
    request.result = { };
    request.error = nullptr;
    request.cpu_time_ns = 0;
    try {
        const execution::GuestCooperationScope cooperation {
            request.cooperation_signal, request.completion_generation };
        std::optional<AddressSpace::ExclusiveAccess> access;
        if (request.exclusive_memory)
            access.emplace(*request.exclusive_memory);
        if (request.single_step) {
            request.result = request.cpu->step(request.execution_slot);
            return;
        }
        const auto deadline = std::min(request.host_deadline,
            std::chrono::steady_clock::now() + request.host_slice_budget);
        for (;;) {
            const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining <= std::chrono::nanoseconds::zero()) {
                request.result.host_yielded = true;
                break;
            }
            auto part = request.cpu->run_cooperatively(
                request.tick_budget - request.result.ticks_consumed,
                remaining, request.execution_slot);
            const auto backend_switch = part.backend_switch;
            accumulate_cpu_run(request.result, std::move(part));
            request.result.backend_switch = backend_switch;
            if (!request.continuation || request.cooperation_signal ||
                (request.result.file_page_fault && !request.exclusive_memory) ||
                request.result.reason != Dynarmic::HaltReason::UserDefined5 ||
                request.result.host_yielded || request.result.fault ||
                request.result.architectural_exception ||
                !request.result.exception.empty() || request.result.debug_breakpoint ||
                request.result.ticks_consumed >= request.tick_budget ||
                !request.continuation->resume(*request.cpu, request.result, deadline))
                break;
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
    // Each slot has a stable host worker and memory view; host affinity remains
    // the OS scheduler's responsibility and is not part of Guest CPU identity.
    auto& channel = impl_->channels[index];
    std::unique_lock lock { impl_->mutex };
    for (;;) {
        channel.work_available.wait(lock, [this, &channel] {
            return impl_->stopping || channel.request;
        });
        auto* request = std::exchange(channel.request, nullptr);
        if (!request)
            return;
        lock.unlock();
        execution_channel_active = true;
        const auto cpu_started =
            impl_->cpu_time_source ? impl_->cpu_time_source() : 0U;
        execute(*request);
        if (request->measure_wall_time)
            request->wall_finished = std::chrono::steady_clock::now();
        if (impl_->cpu_time_source)
            request->cpu_time_ns = impl_->cpu_time_source() - cpu_started;
        execution_channel_active = false;
        lock.lock();
        if (++impl_->completed == impl_->batch_size || impl_->notify_on_partial_completion)
            impl_->completion_available.notify_one();
    }
}

} // namespace ilemu
