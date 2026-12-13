/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#if defined(__ANDROID__)
#include "execution/factory.hpp"
#include "runner/run_exchange.h"

#include <memory>
#include <sched.h>

namespace ilemu::execution::native_a32 {

// Bound speculative IPC polling without binding either endpoint to a CPU.
// The Linux scheduler can migrate the control thread and all Mach threads.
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
        active_ = scope.get();
        return scope;
    }

    ~ExchangeScope() override
    {
        if (active_ == this) {
            on_idle();
            active_ = nullptr;
        }
    }

    static ExchangeScope* current() noexcept { return active_; }

    bool headless() const noexcept { return mode_ == ControlMode::Headless; }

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
