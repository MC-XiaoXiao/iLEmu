// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>

namespace ilemu {

bool CompatibilityKernel::abort_thread(
    Cpu& cpu, bool safely, bool kernel_entry_pending)
{
    // Current cancellable continuations use THREAD_ABORTSAFE in XNU: Mach
    // messages, clocks, semaphores, psynch and BSD PCATCH waits. Both abort
    // APIs may interrupt these. Accepted asynchronous filesystem operations
    // have no safe cancellation point and must finish before user return.
    const auto processor = cpu.processor_id();
    if (exception_delivery_.waiting(processor)) {
        // Exception RPC is not an abort-safe user syscall. A full abort
        // destroys its private receive right and resumes the saved context.
        if (safely) return false;
        cancel_thread_wait(processor);
        cpu.clear_halt();
        refresh_pending_event_processor_locked(processor);
        return true;
    }
    if (kernel_entry_pending || has_pending_event_locked(processor)) {
        auto& record = processor < thread_waits_.size() && thread_waits_[processor]
            ? *thread_waits_[processor] : thread_wait_record(processor);
        record.abort_pending = true;
        if (!kernel_entry_pending)
            return complete_thread_abort(cpu);
    }
    // A runnable thread consumes the abort AST before its next user
    // instruction. Do not poison a later user-initiated syscall.
    return false;
}

bool CompatibilityKernel::complete_thread_abort(Cpu& cpu)
{
    const auto processor = cpu.processor_id();
    if (!thread_abort_pending(processor))
        return false;
    const auto completed = interrupt_thread_wait(cpu, false);
    if (completed || !has_pending_event_locked(processor))
        thread_waits_[processor]->abort_pending = false;
    return completed;
}

} // namespace ilemu
