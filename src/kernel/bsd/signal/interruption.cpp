// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>

namespace ilemu {

bool CompatibilityKernel::interrupt_thread_wait(Cpu& cpu, bool restart)
{
    const auto processor = cpu.processor_id();
    const bool signal_suspend = thread_wait_kind(processor) == WaitKind::SignalSuspend;
    if (userland_hle_.pending_call(processor))
        return false;
    // XNU sleep returns ERESTART only for interruptible BSD operations.
    // select/poll/kevent, connect, psynch and Mach waits have their own
    // interruption results. Queued writes here have transferred no bytes.
    const bool restartable = restart &&
        (thread_wait_kind(processor) == WaitKind::Child ||
            pending_recvmsgs_.contains(processor) ||
            pending_socket_reads_.contains(processor) ||
            pending_host_accepts_.contains(processor) ||
            pending_host_writes_.contains(processor) ||
            pending_baseband_writes_.contains(processor) ||
            pending_unix_accepts_.contains(processor) ||
            thread_wait_kind(processor) == WaitKind::Flock ||
            thread_wait_kind(processor) == WaitKind::RecordLock);
    std::optional<BsdSyscallContext> entry;
    if (restartable) {
        if (const auto saved = pending_bsd_entries_.find(processor);
            saved != pending_bsd_entries_.end())
            entry = saved->second;
    }
    bool completed = false;
    if (const auto send = pending_mach_sends_.find(processor);
        send != pending_mach_sends_.end()) {
        {
            std::lock_guard lock { shared_state_->mach_mutex };
            using State = KernelSharedState::MachSendWaiters::State;
            const auto& ticket = send->second.ticket;
            if (!ticket->ready(shared_state_->clock.now()))
                ticket->state.store(State::Interrupted, std::memory_order_release);
        }
        completed = complete_pending_mach_send(cpu);
        // A granted send wins. Its combined receive can still encounter the
        // pending abort at a second wait within the same kernel invocation.
    }
    if (!completed && pending_mach_receives_.contains(processor)) {
        completed = deliver_pending_mach_if_ready_locked(cpu, true);
        if (!completed) {
            std::lock_guard mach_lock { shared_state_->mach_mutex };
            shared_state_->cancel_mach_receives_locked(process_.pid,
                static_cast<std::uint32_t>(processor));
            pending_mach_receives_.erase(processor);
            cpu.registers()[0] = darwin::mach_message::receive_interrupted;
            completed = true;
        }
    }
    if (!completed && has_pending_event_locked(processor))
        completed = deliver_pending_io_locked(cpu);
    if (!completed) {
        if (thread_wait_kind(processor) != WaitKind::None) {
            completed = interrupt_wait_record(cpu, WaitResult::Interrupted);
        } else if (pending_kevents_.erase(processor) ||
                   pending_recvmsgs_.erase(processor) ||
                   pending_socket_reads_.erase(processor) ||
                   pending_host_readiness_.erase(processor) ||
                   pending_host_connects_.erase(processor) ||
                   pending_host_accepts_.erase(processor) ||
                   pending_host_writes_.erase(processor) ||
                   pending_baseband_writes_.erase(processor) ||
                   pending_unix_accepts_.erase(processor) ||
                   pending_polls_.erase(processor) ||
                   pending_selects_.erase(processor)) {
            bsd_error(cpu, darwin::error::interrupted);
            completed = true;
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
        pending_io_poll_cache_.erase(processor);
        note_timer_deadline_transition();
        refresh_pending_event_processor_locked(processor);
        process_.waiting_for_events =
            !pending_event_processors_.empty();
    }
    return completed;
}

} // namespace ilemu
