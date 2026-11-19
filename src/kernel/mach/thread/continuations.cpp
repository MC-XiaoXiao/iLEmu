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
        shared_state_->cancel_mach_sends_locked(process_.pid, slot);
        if (thread_wait_kind(processor) == WaitKind::MachReceive) {
            auto& pending = std::get<PendingMachReceive>(thread_waits_[processor]->continuation);
            const auto* ticket = shared_state_->mach_receive_waiters.find(pending.wait_queue_sequence);
            if (ticket && ticket->state != KernelSharedState::MachReceiveWaiters::State::Waiting) {
                // Native termination runs its special handler after the
                // in-progress receive continuation. A completed handoff
                // therefore installs its rights even when the thread never
                // returns to user instructions. Only unselected waits abort.
                static_cast<void>(receive_mach_message_locked(
                    pending, false));
            }
        }
        shared_state_->cancel_mach_receives_locked(process_.pid, slot);
    }
    cancel_thread_wait(processor);

    exception_delivery_.cancel(*shared_state_, processor);
    synchronous_exceptions_.erase(processor);
    clear_thread_pthread_state(processor);
    disabled_thread_signals_.erase(processor);
    alternate_signal_stacks_.erase(processor);
    signal_state_.retire(processor);
    userland_hle_.cancel_pending_call(processor);
    opengles_hle_.retire_thread(processor);
    mbx2d_hle_.retire_thread(processor);
    mobile_framebuffer_hle_.retire_thread(processor);
    last_delivered_graphics_inputs_.erase(processor);
    scheduler_yields_.erase(processor);
    scheduler_handoffs_.erase(processor);
    pending_bsd_entries_.erase(processor);
    if (processor < thread_waits_.size() && thread_waits_[processor])
        thread_waits_[processor]->abort_pending = false;

    // Keep accepted host effects and process-wide descriptors alive.
    // Only retire the syscall continuation, not file_rename_effects_.


    retire_ulock_thread(processor);

    refresh_pending_event_processor_locked(processor);
}

} // namespace ilemu
