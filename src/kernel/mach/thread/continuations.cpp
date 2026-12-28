// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/kernel.hpp"

#include <algorithm>
#include <cstdint>
#include <mutex>
#include <utility>

namespace ilemu {

void CompatibilityKernel::retire_thread_continuations(std::size_t processor)
{
    // The caller owns kernel dispatch serialization. Retire shared wait
    // registrations before dropping the continuation that owns their state.
    const auto slot = static_cast<std::uint32_t>(processor);
    apply_psynch_mutex_qos(shared_state_->psynch_runtime->cancel_wait(
        DarwinPsynchThread { process_.pid, slot }, true));
    {
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        shared_state_->cancel_mach_sends_locked(process_.pid, slot);
        if (const auto pending = pending_mach_receives_.find(processor);
            pending != pending_mach_receives_.end()) {
            const auto* ticket = shared_state_->mach_receive_waiters.find(
                pending->second.wait_queue_sequence);
            if (ticket && ticket->state != KernelSharedState::MachReceiveWaiters::State::Waiting) {
                // Native termination runs its special handler after the
                // in-progress receive continuation. A completed handoff
                // therefore installs its rights even when the thread never
                // returns to user instructions. Only unselected waits abort.
                static_cast<void>(receive_mach_message_locked(
                    pending->second, true, false));
            }
        }
        shared_state_->cancel_mach_receives_locked(process_.pid, slot);
        const auto waiter = std::pair { process_.pid, slot };
        if (const auto pending = pending_semaphore_waits_.find(processor);
            pending != pending_semaphore_waits_.end()) {
            if (auto* semaphore = pending_semaphore_state_locked(pending->second)) {
                std::erase(semaphore->waiters, waiter);
            }
        }
        shared_state_->semaphore_wakeups.erase(waiter);
        shared_state_->semaphore_terminations.erase(waiter);
        shared_state_->clear_display_observations_locked(process_.pid, slot);
    }

    exception_delivery_.cancel(*shared_state_, processor);
    synchronous_exceptions_.erase(processor);
    clear_thread_pthread_state(processor);
    disabled_thread_signals_.erase(processor);
    alternate_signal_stacks_.erase(processor);
    signal_state_.retire(processor);
    userland_hle_.cancel_pending_call(processor);
    if (processor < graphics_waits_.size())
        graphics_waits_[processor].reset();
    opengles_hle_.retire_thread(processor, memory_);
    mbx2d_hle_.retire_thread(processor);
    mobile_framebuffer_hle_.retire_thread(processor);
    last_delivered_graphics_inputs_.erase(processor);
    scheduler_yields_.erase(processor);
    scheduler_handoffs_.erase(processor);
    pending_waits_.erase(processor);
    pending_bsd_entries_.erase(processor);
    pending_thread_aborts_.erase(processor);
    pending_mach_sends_.erase(processor);
    pending_mach_receives_.erase(processor);
    pending_kevents_.erase(processor);
    pending_recvmsgs_.erase(processor);
    pending_socket_reads_.erase(processor);
    pending_host_readiness_.erase(processor);
    host_socket_watches_.erase(processor);
    socket_watch_stamps_.erase(processor);
    closed_host_socket_waits_.erase(processor);
    pending_host_connects_.erase(processor);
    pending_host_accepts_.erase(processor);
    pending_host_writes_.erase(processor);
    // Keep accepted host effects and process-wide descriptors alive.
    // Only retire the syscall continuation, not file_rename_effects_.
    if (const auto pending = pending_file_ios_.find(processor); pending != pending_file_ios_.end()) {
        pending->second->abandoned = true;
        if (!pending->second->request && !pending->second->sync_request)
            pending->second->cancelled = true;
        pending_file_ios_.erase(pending);
    }
    pending_aio_suspends_.erase(processor);
    pending_file_renames_.erase(processor);
    pending_filesystem_dispatches_.erase(processor);
    pending_file_mappings_.erase(processor);
    pending_file_page_faults_.erase(processor);
    pending_process_images_.erase(processor);
    pending_baseband_writes_.erase(processor);
    pending_unix_accepts_.erase(processor);
    pending_flocks_.erase(processor);
    pending_record_locks_.erase(processor);
    pending_polls_.erase(processor);
    pending_selects_.erase(processor);
    pending_timers_.erase(processor);
    pending_semaphore_waits_.erase(processor);
    pending_psynch_waits_.erase(processor);
    retire_ulock_thread(processor);
    pending_signal_suspends_.erase(processor);
    pending_signal_waits_.erase(processor);
    pending_io_poll_cache_.erase(processor);
    refresh_pending_event_processor_locked(processor);
    note_timer_deadline_transition();
    process_.waiting_for_events =
        !pending_event_processors_.empty() || !pending_waits_.empty();
}

} // namespace ilemu
