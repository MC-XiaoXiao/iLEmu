/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#if defined(__ANDROID__)
#include "execution/factory.hpp"
#include "runner/run_exchange.h"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <sched.h>

namespace ilemu::execution::native_a32 {

// Bound speculative IPC polling across synchronous runner handoffs.
class ExchangeScope final : public ExecutorFactory::ControlScope {
public:
    using ControlMode = ExecutorFactory::ControlMode;

    static std::unique_ptr<ControlScope> enter(std::size_t channels,
        ControlMode mode = ControlMode::Interactive)
    {
        if (channels != 1 || active_)
            return {};
        // A single allowed CPU cannot make progress on both sides of
        // a polling exchange. Use blocking IPC there.
        cpu_set_t allowed {};
        if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0 || CPU_COUNT(&allowed) < 2)
            return {};
        auto scope = std::make_unique<ExchangeScope>();
        scope->mode_ = mode;
        scope->retain_previous_ = CPU_COUNT(&allowed) > 2;
        if (mode != ControlMode::Headless)
            scope->select_cpus(allowed);
        active_ = scope.get();
        return scope;
    }

    ~ExchangeScope() override
    {
        if (active_ == this) {
            on_idle();
            if (CPU_COUNT(&preferred_))
                sched_setaffinity(0, sizeof(original_), &original_);
            active_ = nullptr;
        }
    }

    static ExchangeScope* current() noexcept { return active_; }

    bool headless() const noexcept { return mode_ == ControlMode::Headless; }

    void place_runner(pid_t pid) const noexcept
    {
        cpu_set_t allowed {};
        if (!CPU_COUNT(&preferred_) || sched_getaffinity(pid, sizeof(allowed), &allowed))
            return;
        CPU_AND(&allowed, &allowed, &preferred_);
        if (CPU_COUNT(&allowed) >= 2)
            sched_setaffinity(pid, sizeof(allowed), &allowed);
    }

    // Keep the last two helpers available across a synchronous IPC handoff
    // when they can wait on separate CPUs. The weak pointers follow the
    // shared mappings, and a third helper displaces the oldest offer.
    void track(const std::shared_ptr<IlemuA32FrameSlot>& slot) noexcept
    {
        if (latest_.lock() == slot)
            return;
        if (auto older = previous_.lock(); older && older != slot)
            publish_frame(older.get(), ILEMU_A32_STREAM);
        if (!retain_previous_)
            withdraw(latest_);
        previous_ = std::move(latest_);
        latest_ = slot;
    }

    // The new helper must wake from its stream. Don't let the last
    // helper's speculative poll occupy a CPU until its offer times out.
    void on_stream_request() noexcept
    {
        if (!headless())
            withdraw(previous_);
    }

    void on_idle() noexcept override
    {
        withdraw(latest_);
        withdraw(previous_);
    }

private:
    // Short serial bursts often end before Android migrates a woken
    // helper off an efficiency core. Keep both ends of the exchange on
    // the faster clusters, leaving placement within them to the scheduler.
    void select_cpus(const cpu_set_t& allowed) noexcept
    {
        unsigned capacity[CPU_SETSIZE] {};
        unsigned peak = 0;
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (!CPU_ISSET(cpu, &allowed))
                continue;
            char path[80];
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpu_capacity", cpu);
            auto* file = std::fopen(path, "re");
            if (!file)
                return;
            const auto read = std::fscanf(file, "%u", &capacity[cpu]);
            std::fclose(file);
            if (read != 1 || !capacity[cpu])
                return;
            peak = std::max(peak, capacity[cpu]);
        }
        cpu_set_t fast {};
        for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
            if (capacity[cpu] > peak / 2)
                CPU_SET(cpu, &fast);
        }
        // Leave room for a compute peer alongside the control owner and
        // both retained helpers when the guest has multiple processors.
        const int minimum = mode_ == ControlMode::InteractiveUniprocessor ? 3 : 4;
        if (CPU_COUNT(&fast) < minimum || CPU_EQUAL(&fast, &allowed) ||
            sched_setaffinity(0, sizeof(fast), &fast))
            return;
        original_ = allowed;
        preferred_ = fast;
    }

    cpu_set_t original_ {}, preferred_ {};

    static void withdraw(std::weak_ptr<IlemuA32FrameSlot>& offer) noexcept
    {
        // Only a listening offer can be withdrawn. A published request
        // remains owned by the runner until it has returned its reply.
        if (auto slot = offer.lock())
            publish_frame(slot.get(), ILEMU_A32_STREAM);
        offer.reset();
    }

    ControlMode mode_ = ControlMode::Interactive;
    bool retain_previous_ = false;
    static inline thread_local ExchangeScope* active_ = nullptr;
    std::weak_ptr<IlemuA32FrameSlot> latest_, previous_;
};

} // namespace ilemu::execution::native_a32
#endif
