/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "kernel/arm64_darwin_kernel.hpp"

#include "kernel/darwin_abi.hpp"
#include "kernel/mach_scheduler_abi.hpp"
#include "mach/support.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace ilemu {
namespace {

    std::uint64_t duration_ticks(std::uint32_t units,
        std::uint64_t units_per_second, std::uint64_t frequency)
    {
        return (units / units_per_second) * frequency +
               ((units % units_per_second) * frequency + units_per_second -
                   1U) /
                   units_per_second;
    }

} // namespace

void Arm64DarwinKernel::attach_scheduler(XnuScheduler& scheduler) noexcept
{
    scheduler_ = &scheduler;
}

void Arm64DarwinKernel::set_thread_cpu_limit_handler(
    std::function<bool(std::uint32_t, std::uint32_t, std::uint32_t)> handler)
{
    thread_cpu_limit_handler_ = std::move(handler);
}

void Arm64DarwinKernel::set_resident_guest_pages_query(
    std::function<std::size_t()> query)
{
    resident_guest_pages_query_ = std::move(query);
}

void Arm64DarwinKernel::set_scheduler_runnable_query(
    std::function<bool()> query)
{
    scheduler_runnable_query_ = std::move(query);
}

std::optional<Arm64ThreadSchedule>
Arm64DarwinKernel::take_scheduler_request() noexcept
{
    return std::exchange(scheduler_request_, std::nullopt);
}

std::uint32_t Arm64DarwinKernel::mach_scheduler_trap(
    Cpu64& cpu, std::uint32_t trap, const Arguments& args)
{
    using namespace darwin::mach::scheduler;
    namespace mach = darwin::mach;
    namespace sched = xnu::scheduler;

    if (trap == swtch_pri_trap || trap == swtch_trap) {
        if (!scheduler_runnable_query_ || !scheduler_runnable_query_())
            return 0;
        Arm64ThreadSchedule request;
        if (trap == swtch_pri_trap)
            request.depression_ticks =
                cpu.execution_frequency() / sched::default_preemption_rate;
        scheduler_request_ = request;
        return 1;
    }

    const auto option = static_cast<std::uint32_t>(args[1]);
    const auto time = static_cast<std::uint32_t>(args[2]);
    if (option > maximum_switch_option)
        return mach::invalid_argument;

    Arm64ThreadSchedule request;
    const auto thread_name = static_cast<std::uint32_t>(args[0]);
    if (thread_name != xnu::ipc::null_name) {
        const auto object = mach_support::resolve_name_with_right(
            *shared_state_, process_->pid, thread_name, xnu::ipc::Right::Send);
        const auto owner =
            object ? mach_support::find_thread_owner(*shared_state_, *object)
                   : std::nullopt;
        const auto oslock = option == switch_option_oslock_depress ||
                            option == switch_option_oslock_wait;
        if (owner && (!oslock || owner->first == process_->pid) &&
            *owner != std::pair { process_->pid, current_thread_slot_ }) {
            request.handoff = XnuThreadId { owner->first, owner->second };
        }
    }

    const auto wait = option == switch_option_wait ||
                      option == switch_option_dispatch_contention ||
                      option == switch_option_oslock_wait;
    if (wait && time != 0) {
        const auto units_per_second =
            option == switch_option_dispatch_contention
                ? sched::microseconds_per_second
                : sched::milliseconds_per_second;
        const auto frequency = cpu.counter_frequency();
        const auto duration = duration_ticks(time, units_per_second, frequency);
        const auto now = cpu.counter_ticks();
        const auto deadline =
            now +
            std::min(duration, std::numeric_limits<std::uint64_t>::max() - now);
        invalidate_wait_deadline();
        const auto [entry, inserted] = clock_waits_.emplace(
            current_thread_slot_, ClockWait { deadline, 0, frequency });
        if (!inserted)
            return mach::invalid_argument;
        thread_blocked_ = true;
    }
    if (option == switch_option_depress ||
        option == switch_option_oslock_depress) {
        request.depression_ticks = duration_ticks(
            time, sched::milliseconds_per_second, cpu.execution_frequency());
    }
    scheduler_request_ = request;
    return mach::success;
}

} // namespace ilemu
