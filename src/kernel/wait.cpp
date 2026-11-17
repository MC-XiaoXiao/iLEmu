// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/mach_clock_abi.hpp"
#include "mach/transport/message_trace.hpp"

namespace ilemu {

void CompatibilityKernel::retire_waits()
{
    for (const auto& record : thread_waits_) {
        if (record && record->kind == WaitKind::Psynch)
            apply_psynch_mutex_qos(shared_state_->psynch_runtime->cancel_wait(
                { record->pid, record->processor }, true));
    }
    cancel_thread_waits();
}

CompatibilityKernel::WaitRecord& CompatibilityKernel::thread_wait_record(
    std::size_t processor)
{
    if (processor >= thread_waits_.size())
        thread_waits_.resize(processor + 1U);
    auto& record = thread_waits_[processor];
    if (!record) {
        record = std::make_unique<WaitRecord>();
        record->owner = this;
        record->pid = process_.pid;
        record->processor = static_cast<std::uint32_t>(processor);
    }
    assert(record->kind == WaitKind::None);
    return *record;
}

WaitKind CompatibilityKernel::thread_wait_kind(std::size_t processor) const
{
    return processor < thread_waits_.size() && thread_waits_[processor]
        ? thread_waits_[processor]->kind : WaitKind::None;
}

void CompatibilityKernel::cancel_thread_wait(std::size_t processor)
{
    if (thread_wait_kind(processor) == WaitKind::None)
        return;
    auto& record = *thread_waits_[processor];
    if (record.kind == WaitKind::Ulock)
        finish_ulock_wait(processor);
    shared_state_->waitq.cancel(record);
    record.continuation = std::monostate {};
}

void CompatibilityKernel::cancel_thread_waits()
{
    for (std::size_t processor = 0; processor < thread_waits_.size(); ++processor)
        cancel_thread_wait(processor);
}

void CompatibilityKernel::expire_thread_waits(std::uint64_t now)
{
    const auto deadline = wait_completions_.next_deadline();
    if (!deadline || *deadline > now)
        return;
    for (auto* record : wait_completions_.due(now)) {
        if (record->kind == WaitKind::Psynch)
            apply_psynch_mutex_qos(shared_state_->psynch_runtime->cancel_wait(
                { record->pid, record->processor }));
        if (record->kind == WaitKind::Ulock)
            detach_ulock_wait(*thread_waits_[record->processor]);
        shared_state_->waitq.clear_wait(*record, WaitResult::TimedOut);
    }
}

bool CompatibilityKernel::interrupt_wait_record(Cpu& cpu, WaitResult result)
{
    auto& record = *thread_waits_[cpu.processor_id()];
    if (record.result == WaitResult::Waiting) {
        if (record.kind == WaitKind::Psynch)
            apply_psynch_mutex_qos(shared_state_->psynch_runtime->cancel_wait(
                { record.pid, record.processor }));
        if (record.kind == WaitKind::Ulock)
            detach_ulock_wait(record);
        shared_state_->waitq.clear_wait(record, result);
    }
    return complete_thread_wait(cpu);
}

bool CompatibilityKernel::complete_thread_wait(Cpu& cpu)
{
    auto& record = *thread_waits_[cpu.processor_id()];
    if (record.result == WaitResult::Waiting)
        return false;
    if (record.kind == WaitKind::Psynch) {
        const auto result = record.result;
        const auto value = record.value;
        if (result == WaitResult::Awakened)
            shared_state_->psynch_runtime->finish_wait(
                { record.pid, record.processor });
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        if (result == WaitResult::Awakened)
            bsd_success(cpu, value);
        else
            bsd_error(cpu, result == WaitResult::TimedOut ? 60U
                                                        : darwin::error::interrupted);
        cpu.clear_halt();
        return true;
    }
    if (record.kind == WaitKind::Ulock) {
        const auto result = record.result;
        const auto pending = std::get<PendingUlockWait>(record.continuation);
        const auto remaining = finish_ulock_wait(cpu.processor_id());
        wait_completions_.consume(record);
        record.continuation = std::monostate {};
        if (result == WaitResult::Awakened)
            bsd_success(cpu, static_cast<std::uint32_t>(remaining));
        else {
            const auto error = result == WaitResult::TimedOut ? 60U : darwin::error::interrupted;
            if ((pending.flags & 0x01000000U) != 0U)
                bsd_success(cpu, 0U - error);
            else
                bsd_error(cpu, error);
        }
        cpu.clear_halt();
        return true;
    }
    assert(record.kind == WaitKind::Semaphore);
    const auto pending = std::get<PendingSemaphoreWait>(record.continuation);
    const auto result = record.result;
    wait_completions_.consume(record);
    record.continuation = std::monostate {};
    if (pending.bsd_result) {
        if (result == WaitResult::Terminated)
            bsd_error(cpu, darwin::error::invalid_argument);
        else if (result == WaitResult::TimedOut)
            bsd_error(cpu, 60U);
        else if (result == WaitResult::Interrupted || result == WaitResult::Aborted)
            bsd_error(cpu, darwin::error::interrupted);
        else
            bsd_success(cpu, 0);
    } else {
        cpu.registers()[0] = result == WaitResult::Terminated ? darwin::mach::terminated
            : result == WaitResult::TimedOut ? darwin::mach::operation_timed_out
            : result == WaitResult::Awakened ? darwin::mach::success
                                            : darwin::mach::aborted;
    }
    if (mach_transport::flow_for_process(*shared_state_, process_.pid)) {
        output_.line("[perf] semaphore-flow phase=complete pid=" + std::to_string(process_.pid) +
            " cpu=" + std::to_string(cpu.processor_id()) +
            " object=" + std::to_string(pending.semaphore) +
            " time-ns=" + std::to_string(mach_transport::flow_timestamp()) +
            " awakened=" + std::to_string(result == WaitResult::Awakened) +
            " timed-out=" + std::to_string(result == WaitResult::TimedOut) +
            " terminated=" + std::to_string(result == WaitResult::Terminated));
    }
    cpu.clear_halt();
    return true;
}

} // namespace ilemu
