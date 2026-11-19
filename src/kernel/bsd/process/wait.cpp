// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_signal_context.hpp"

#include <algorithm>
#include <mutex>

namespace ilemu {

std::optional<CompatibilityKernel::ChildWaitResult>
CompatibilityKernel::try_wait_locked(const PendingWait& request)
{
    // XNU kern_exit.c holds a child busy from selection through copyout and
    // reaping. Keep that ownership here instead of splitting it between the
    // syscall and runtime poller; a copyout error must retain the zombie.
    const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
    const bool information = request.information_selector.has_value();
    const bool observe = information && (request.options & 0x20U); // WNOWAIT
    const auto contract = shared_state_->darwin_version;
    const auto copy_information = [&](std::uint32_t pid, std::uint32_t code,
                                      std::uint32_t status) {
        darwin::signal_context::SignalInfo info { };
        info.signal = darwin::signal::child;
        info.pid = pid;
        info.code = code;
        info.status = status;
        return memory_.copy_to_user(request.status_address, std::as_bytes(std::span { &info, 1 }));
    };
    bool has_child = false;
    for (auto child = shared_state_->processes.begin();
        child != shared_state_->processes.end(); ++child) {
        const auto pid = child->first;
        auto& record = child->second;
        if (record.parent_pid != process_.pid ||
            !request.matches(pid, record.membership->group()))
            continue;
        has_child = true;
        if (!record.exited) {
            if (information) {
                const auto stop_mask =
                    (contract < DarwinGeneration::IphoneOs2) ? 8U : 0x7fU;
                const auto event = record.child_wait_status.peek(record.signal_stopped,
                    (request.options & stop_mask) != 0, (request.options & 0x10U) != 0);
                if (!event)
                    continue;
                const bool continued = *event == ChildWaitStatus::Kind::Continue;
                const bool identified = (contract >= DarwinGeneration::Ios5);
                const auto event_pid = continued ? record.child_wait_status.continuation_pid()
                    : identified ? pid : 0U;
                const auto code = continued ? 6U : identified ? 5U : 0U;
                if (!copy_information(event_pid, code, record.child_wait_status.stop_signal()))
                    return ChildWaitResult { 0, darwin::error::bad_address };
                else {
                    // waitid consumes only after successful copyout.
                    if (!observe)
                        record.child_wait_status.consume(*event);
                    return ChildWaitResult { 0 };
                }
            }
            const auto status = record.child_wait_status.take(record.signal_stopped,
                request.options);
            if (status) {
                if (request.status_address != 0 &&
                    !memory_.write32(request.status_address, *status))
                    return ChildWaitResult { 0, darwin::error::bad_address };
                return ChildWaitResult { pid };
            }
            continue;
        }
        if (information && !(request.options & 4U)) // WEXITED
            continue;
        const auto status = record.termination_signal != 0
                                ? record.termination_signal & 0x7fU
                                : (record.exit_status & 0xffU) << 8U;
        const bool identified = (contract >= DarwinGeneration::Ios5);
        const bool copied = information
            ? copy_information(identified ? pid : 0U,
                  identified ? (record.termination_signal != 0 ? 2U : 1U) : 0U,
                  status >> 8U)
            : request.status_address == 0 || memory_.write32(request.status_address, status);
        if (!copied) {
            return ChildWaitResult { 0, darwin::error::bad_address };
        }
        if (observe) {
            return ChildWaitResult { 0 };
        }
        if (request.resource_usage_address != 0 &&
            !record.exit_resource_usage.copyout(memory_, request.resource_usage_address)) {
            return ChildWaitResult { 0, darwin::error::bad_address };
        }
        shared_state_->processes.at(process_.pid).children_resource_usage.add(
            record.exit_resource_usage);
        shared_state_->processes.erase(child);
        shared_state_->mark_process_display_snapshot_dirty_locked();
        // Reaping the final child wakes other waiters to return ECHILD.
        const bool no_children = std::none_of(shared_state_->processes.begin(),
            shared_state_->processes.end(), [this](const auto& entry) {
                return entry.second.parent_pid == process_.pid;
            });
        if (no_children && signal_state_.needs_last_child_check(request.processor))
            signal_state_.reaped_last_child(request.processor);
        return ChildWaitResult { information ? 0U : pid };
    }
    if (!has_child) {
        return ChildWaitResult { 0, darwin::error::no_child_process };
    }
    if (request.options & 1U) { // WNOHANG
        return ChildWaitResult { 0 };
    }
    return std::nullopt;
}

void CompatibilityKernel::dispatch_wait(Cpu& cpu, bool information)
{
    const auto& registers = cpu.registers();
    auto target = static_cast<std::int32_t>(registers[information ? 1 : 0]);
    if (information) {
        const auto option_mask =
            (shared_state_->darwin_version < DarwinGeneration::IphoneOs2)
                ? 0x3fU
                : 0x7fU;
        if (registers[3] == 0 || (registers[3] & ~option_mask) != 0 ||
            ((registers[0] == 1U || registers[0] == 2U) && target < 0)) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
    }
    // wait4(pid=0) snapshots the calling group at entry. A later group
    // transition must not retarget a sleeping invocation.
    if (!information && target == 0)
        target = static_cast<std::int32_t>(0U - process_.membership->group());
    PendingWait request { target, registers[information ? 2 : 1],
        information ? 0U : registers[3], registers[information ? 3 : 2],
        cpu.processor_id(),
        information ? std::optional { registers[0] } : std::nullopt };
    if (const auto result = try_wait_locked(request)) {
        if (result->error)
            bsd_error(cpu, result->error);
        else
            bsd_success(cpu, result->value);
        complete_child_waits_locked();
        return;
    }
    ++shared_state_->processes.at(process_.pid).voluntary_context_switches;
    auto& record = thread_wait_record(cpu.processor_id());
    record.continuation = request;
    shared_state_->waitq.assert_wait(record, wait_completions_, WaitKind::Child,
        { WaitKind::Child, process_.pid });
    bsd_success(cpu, 0);
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
}

void CompatibilityKernel::complete_child_waits_locked()
{
    const WaitEvent event { WaitKind::Child, process_.pid };
    bool completed;
    do {
        completed = false;
        const auto* waiters = shared_state_->waitq.waiters(event);
        if (!waiters)
            return;
        for (auto position = waiters->begin(); position != waiters->end();) {
            auto& record = static_cast<WaitRecord&>(*position++);
            auto& request = std::get<PendingWait>(record.continuation);
            if (const auto result = try_wait_locked(request)) {
                request.error = result->error;
                shared_state_->waitq.clear_wait(record, WaitResult::Awakened,
                    result->value);
                completed = true;
                if (!shared_state_->waitq.waiters(event))
                    return;
            }
        }
    } while (completed);
    const auto* waiters = shared_state_->waitq.waiters(event);
    shared_state_->processes.at(process_.pid).voluntary_context_switches +=
        static_cast<std::uint32_t>(waiters->size());
}

} // namespace ilemu
