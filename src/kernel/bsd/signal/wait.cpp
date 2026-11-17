// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include <kernel/kernel.hpp>
#include <kernel/darwin_abi.hpp>

#include <bit>

namespace ilemu {

void CompatibilityKernel::return_waited_signal(Cpu& cpu,
    std::uint32_t signal, std::uint32_t output)
{
    // XNU consumes the signal before copyout, including an EFAULT output.
    if (output != 0 && !memory_.write32(output, signal))
        bsd_error(cpu, darwin::error::bad_address);
    else
        bsd_success(cpu, 0);
}

void CompatibilityKernel::dispatch_bsd_signal_wait(Cpu& cpu)
{
    const auto set_address = cpu.registers()[0];
    const auto output_address = cpu.registers()[1];
    if (set_address == 0) {
        bsd_error(cpu, darwin::error::invalid_argument);
        return;
    }
    const auto set = memory_.read32(set_address);
    if (!set) {
        bsd_error(cpu, darwin::error::bad_address);
        return;
    }
    const auto signals = *set & ~DarwinSignalState::unmaskable;
    if (signals == 0) {
        bsd_error(cpu, darwin::error::invalid_argument);
        return;
    }
    const auto processor = cpu.processor_id();
    if (const auto signal = signal_state_.take_pending(processor, signals)) {
        return_waited_signal(cpu, *signal, output_address);
        return;
    }
    record_bsd_sleep();
    signal_state_.begin_wait(processor, signals);
    auto& record = thread_wait_record(processor);
    record.continuation = PendingSignalWait { signals, output_address };
    shared_state_->waitq.assert_wait(record, wait_completions_, WaitKind::SignalWait,
        { WaitKind::SignalWait, reinterpret_cast<std::uintptr_t>(&record) });
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
}

void CompatibilityKernel::finish_signal_wait(WaitRecord& record,
    std::optional<std::uint32_t> selected, std::uint32_t error)
{
    const auto& pending = std::get<PendingSignalWait>(record.continuation);
    const TaskVmEvents::Scope user_access { memory_.task_vm_events() };
    // kern_sig.c: sigwait consumes before copyout; legacy kernels convert EINTR
    // to success, and all supported kernels convert ERESTART to success.
    if (error == 0U || !signal_state_.wait_reports_interrupt()) {
        const auto signal = selected.value_or(
            static_cast<std::uint32_t>(std::countr_zero(pending.signals)) + 1U);
        signal_state_.consume(record.processor, 1U << (signal - 1U));
        error = pending.output_address != 0 && !memory_.write32(pending.output_address, signal)
            ? darwin::error::bad_address : 0U;
    }
    shared_state_->waitq.clear_wait(record,
        selected ? WaitResult::Awakened : WaitResult::Interrupted, error);
}

} // namespace ilemu
