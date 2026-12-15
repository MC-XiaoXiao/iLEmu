/* SPDX-License-Identifier: MPL-2.0 */
#include "guest_host_continuation.hpp"

#include "foundation/host_file_pager.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "kernel/kernel.hpp"

#include <algorithm>

namespace ilemu {

bool GuestHostContinuation::eligible() const
{
    if (Cpu::serial_input && Cpu::serial_input->signal->generation() !=
            Cpu::serial_input->observed)
        return false;
    const auto info = scheduler_.info(thread_);
    if (!info || info->state != XnuThreadState::Running || !info->last_processor)
        return false;
    // A control-owner SVC may have dropped the framebuffer or disabled
    // the final VSync registration since this window was admitted.
    if (serial_scanout_ && (!kernel_.owns_display_scanout() ||
            !kernel_.next_display_vsync_deadline()))
        return false;
    // A host graphics ticket can split a single guest draw many times.
    // Keep the native turn across ordinary competition but honor urgent
    // work at each ticket, including the one that finishes the frame.
    const auto preemption = scheduler_.preemption_for(thread_, *info->last_processor);
    return preemption == XnuPreemption::None ||
           (serial_scanout_ && preemption == XnuPreemption::Preempt);
}

bool GuestHostContinuation::resume(Cpu& cpu, CpuRunResult& result,
    std::chrono::steady_clock::time_point deadline)
{
    while ((result.file_page_fault || kernel_.thread_awaits_host(thread_.thread)) && eligible() &&
           std::chrono::steady_clock::now() < deadline) {
        // Sample before checking the retained ticket, covering publication
        // between readiness inspection and entry into the completion wait.
        const auto observed = gles_completion_generation();
        // The coordinator admits file completion only with exclusive memory
        // ownership. Input stays detached until this serial CPU turn commits
        // it; an unfinished ticket retains the ordinary kernel wait path.
        const auto checkpoint = Cpu::serial_input
            ? std::min(deadline, std::chrono::steady_clock::now() +
                  std::chrono::microseconds { 500 })
            : deadline;
        if (result.file_page_fault &&
            !result.file_page_fault->read->wait_until(checkpoint))
            return false;
        const auto started = std::chrono::steady_clock::now();
        bool completed;
        if (result.file_page_fault) {
            cpu.complete_file_page_fault(*result.file_page_fault);
            result.file_page_fault.reset();
            completed = true;
        } else {
            if (GlesCopyAssist::pending())
                GlesCopyAssist::run(kernel_.host_wait_sequence(thread_.thread));
            completed = kernel_.deliver_pending_event(cpu);
            kernel_.invalidate_event_poll();
        }
        result.host_execution_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - started).count());
        if (kernel_.process().exited) {
            result.reason = Dynarmic::HaltReason::UserDefined1;
            return false;
        }
        if (completed) {
            result.reason = cpu.consume_requested_halt_reason();
            if (result.reason != Dynarmic::HaltReason {})
                return false;
            if (eligible() && std::chrono::steady_clock::now() < deadline)
                return true;
            result.reason = Dynarmic::HaltReason::UserDefined2;
            result.host_yielded = std::chrono::steady_clock::now() >= deadline ||
                (Cpu::serial_input && Cpu::serial_input->signal->generation() !=
                    Cpu::serial_input->observed);
            return false;
        }
        if (!kernel_.thread_awaits_host(thread_.thread) || !eligible())
            break;
        // Completing an import can park again on the subsequent copy.
        if (GlesCopyAssist::pending())
            continue;
        const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
            checkpoint - std::chrono::steady_clock::now());
        if (remaining > std::chrono::nanoseconds::zero())
            wait_gles_host_activity(observed, remaining);
    }
    return false;
}
} // namespace ilemu
