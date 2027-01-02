/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "arm64_thread_contexts.hpp"

#include "kernel/arm64_threads.hpp"

#include <stdexcept>

namespace ilemu::runtime_detail {

Arm64ThreadContexts::Arm64ThreadContexts(
    XnuScheduler& scheduler, std::uint32_t pid, const Arm64State& initial)
    : scheduler_ { scheduler }
    , pid_ { pid }
    , task_priority_ { xnu::scheduler::default_base_priority }
{
    add(Arm64ThreadStart { .state = initial });
}

void Arm64ThreadContexts::add(const Arm64ThreadStart& start)
{
    const XnuThreadId thread { pid_, start.slot };
    const auto [entry, inserted] = states_.try_emplace(start.slot, start.state);
    if (!inserted)
        throw std::logic_error { "duplicate ARM64 thread context" };
    if (!scheduler_.register_thread(thread, task_priority_)) {
        states_.erase(entry);
        throw std::logic_error { "duplicate ARM64 scheduler thread" };
    }
    if (!start.timeshare ||
        start.priority != xnu::scheduler::default_base_priority) {
        scheduler_.set_legacy_policy(thread, start.timeshare,
            task_priority_, start.priority);
    }
    apply_workqueue_policy(start);
}

void Arm64ThreadContexts::apply_workqueue_policy(const Arm64ThreadStart& start)
{
    if (start.qos.tier != XnuQosTier::Unspecified)
        scheduler_.set_requested_qos({ pid_, start.slot }, start.qos);
    if (!start.workqueue_importance)
        return;
    const XnuThreadId thread { pid_, start.slot };
    scheduler_.set_timeshare(thread, true);
    scheduler_.set_precedence(thread, task_priority_, *start.workqueue_importance);
}

void Arm64ThreadContexts::set_task_priority(std::int32_t priority)
{
    task_priority_ = priority;
    for (const auto& saved : states_) {
        static_cast<void>(
            scheduler_.set_task_priority({ pid_, saved.first }, priority));
    }
}

void Arm64ThreadContexts::activate(std::uint32_t slot, Cpu64& cpu)
{
    if (active_ == slot)
        return;
    const auto& next = states_.at(slot);
    deactivate(cpu);
    cpu.state() = next;
    active_ = slot;
}

void Arm64ThreadContexts::restart(const Arm64ThreadStart& start, Cpu64& cpu)
{
    auto& state = active_ == start.slot ? cpu.state() : states_.at(start.slot);
    auto next = start.state;
    next.tpidr_el0 = state.tpidr_el0;
    next.tpidrro_el0 = state.tpidrro_el0;
    state = next;
    if (active_ == start.slot)
        cpu.clear_exclusive_state();
    apply_workqueue_policy(start);
    static_cast<void>(scheduler_.wake_thread({ pid_, start.slot }));
}

void Arm64ThreadContexts::deactivate(Cpu64& cpu)
{
    if (!active_)
        return;
    states_.at(*active_) = cpu.state();
    cpu.clear_exclusive_state();
    active_.reset();
}

const Arm64State* Arm64ThreadContexts::saved_state(std::uint32_t slot) const
{
    // The active registers are in Cpu64 until the next context switch.
    if (active_ == slot)
        return nullptr;
    const auto saved = states_.find(slot);
    return saved == states_.end() ? nullptr : &saved->second;
}

void Arm64ThreadContexts::complete_wait(
    std::uint32_t slot, Cpu64& cpu, std::uint64_t x0, std::optional<bool> carry)
{
    auto& state = active_ == slot ? cpu.state() : states_.at(slot);
    state.x[0] = x0;
    if (carry) {
        constexpr std::uint32_t carry_flag = 1U << 29U;
        state.pstate &= ~carry_flag;
        if (*carry)
            state.pstate |= carry_flag;
        state.x[1] = 0;
    }
}

void Arm64ThreadContexts::reset_after_exec(
    std::uint32_t survivor, Cpu64& cpu, const Arm64State& initial)
{
    auto context = states_.extract(survivor);
    if (context.empty())
        throw std::logic_error { "missing ARM64 exec survivor" };
    cpu.clear_exclusive_state();
    cpu.state() = initial;
    context.mapped() = cpu.state();
    states_.clear();
    states_.insert(std::move(context));
    active_ = survivor;
}

void Arm64ThreadContexts::retire(std::uint32_t slot, Cpu64& cpu)
{
    if (active_ == slot) {
        cpu.clear_exclusive_state();
        active_.reset();
    }
    states_.erase(slot);
}

} // namespace ilemu::runtime_detail
