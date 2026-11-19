// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>

namespace ilemu {
namespace {

    // kern_exit.c/kern_lockf.c/uipc_syscalls.c: PCATCH may return ERESTART.
    // sys_generic.c/kern_event.c/connect convert ERESTART to EINTR; Mach and
    // psynch continuations publish their own interruption result.
    constexpr auto restartable_waits = [] {
        std::array<bool, static_cast<std::size_t>(WaitKind::UserlandCall) + 1U> table {};
        for (const auto kind : { WaitKind::Child, WaitKind::Recvmsg,
                 WaitKind::SocketRead, WaitKind::HostAccept, WaitKind::HostWrite,
                 WaitKind::UnixAccept, WaitKind::Flock, WaitKind::RecordLock })
            table[static_cast<std::size_t>(kind)] = true;
        return table;
    }();

} // namespace

bool CompatibilityKernel::interrupt_thread_wait(Cpu& cpu, bool restart)
{
    const auto processor = cpu.processor_id();
    const bool signal_suspend = thread_wait_kind(processor) == WaitKind::SignalSuspend;
    if (userland_hle_.pending_call(processor))
        return false;
    if (thread_wait_kind(processor) == WaitKind::FileRename)
        service_completed_file_renames();
    if (thread_wait_kind(processor) == WaitKind::FileIo ||
        thread_wait_kind(processor) == WaitKind::AioSuspend)
        service_file_io();
    HostSocketEvents::instance().commit();
    service_host_wait_completions();
    const bool restartable = restart &&
        restartable_waits[static_cast<std::size_t>(thread_wait_kind(processor))];
    std::optional<BsdSyscallContext> entry;
    if (restartable) {
        if (const auto saved = pending_bsd_entries_.find(processor);
            saved != pending_bsd_entries_.end())
            entry = saved->second;
    }
    bool completed = false;
    if (thread_wait_kind(processor) == WaitKind::MachSend) {
        {
            using State = KernelSharedState::MachSendWaiters::State;
            auto& record = *thread_waits_[processor];
            if (record.result == WaitResult::Waiting) {
                const auto& ticket = std::get<PendingMachSend>(record.continuation).ticket;
                const bool interrupted = shared_state_->mach_send_waiters.interrupt(ticket,
                    record.deadline && shared_state_->clock.now() >= *record.deadline
                        ? State::TimedOut : State::Interrupted, shared_state_->clock.now());
                shared_state_->waitq.clear_wait(record,
                    interrupted ? WaitResult::Interrupted : WaitResult::Awakened);
            }
        }
        completed = complete_pending_mach_send(cpu);
        // A granted send wins. Its combined receive can still encounter the
        // pending abort at a second wait within the same kernel invocation.
    }
    if (!completed && has_pending_event_locked(processor))
        completed = thread_wait_kind(processor) == WaitKind::MachReceive
            ? deliver_pending_mach_if_ready_locked(cpu, true)
            : complete_thread_wait(cpu);
    if (!completed && !thread_wait_uninterruptible(processor)) {
        if (thread_wait_kind(processor) != WaitKind::None) {
            completed = interrupt_wait_record(cpu, WaitResult::Interrupted);
        }
    }
    if (completed) {
        if (entry && (cpu.cpsr() & 0x20000000U) &&
            cpu.registers()[0] == darwin::error::interrupted) {
            cpu.registers() = entry->registers;
            cpu.registers()[15] -= (entry->cpsr & 0x20U) ? 2U : 4U;
            cpu.set_cpsr(entry->cpsr);
        }
        if (!signal_suspend || !caught_signal_ready(processor))
            signal_state_.resume(processor);
        cpu.clear_halt();

        refresh_pending_event_processor_locked(processor);
    }
    return completed;
}

} // namespace ilemu
