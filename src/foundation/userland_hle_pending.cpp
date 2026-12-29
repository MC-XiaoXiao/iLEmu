// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/cpu.hpp"
#include "hle_measurement.hpp"
#include "foundation/userland_hle.hpp"

#include <algorithm>
#include <bit>
#include <new>
#include <span>
#include <stdexcept>
#include <utility>

namespace ilemu {

void UserlandHleCall::suspend_until(std::function<bool()> ready,
    Continuation completion, std::uint64_t completion_sequence)
{
    if (defer_parallel_call())
        return;
    if (!ready || !completion || pending_ready_ || tail_call_address_ ||
        resume_original_ || resume_original_persistently_)
        throw std::logic_error { "invalid pending HLE continuation" };
    pending_ready_ = std::move(ready);
    pending_completion_ = std::move(completion);
    pending_ticket_.sequence = completion_sequence;
}

void UserlandHleCall::suspend_for_host(std::function<bool()> ready,
    Continuation completion, HostCompletionTicket ticket)
{
    if (defer_parallel_call())
        return;
    suspend_until(std::move(ready), std::move(completion));
    pending_ticket_ = std::move(ticket);
    pending_host_continuation_ = true;
}

bool UserlandHleRegistry::run_kernel_operation(Cpu& cpu,
    std::uint32_t process_id, std::string_view operation, Handler handler)
{
    if (!handler || pending_call(cpu.processor_id()))
        throw std::logic_error { "kernel operation already has a continuation" };
    UserlandHleCall call { *this, cpu, memory_, output_, process_id, operation };
    call.return_boundary_ = UserlandHleCall::ReturnBoundary::SavedProgramCounter;
    call.saved_arguments_ = cpu.registers();
    handler(call);
    if (!call.pending_ready_)
        return finish_call(call);
    try {
        return finish_call(call);
    } catch (const std::bad_alloc&) {
        // No guest return or worker effect is replayed. The owning kernel
        // service retains/cancels any accepted work if saving its wait fails.
        return false;
    }
}

void UserlandHleRegistry::park_call(UserlandHleCall& call)
{
    std::array<std::uint32_t, 16> arguments;
    if (call.saved_arguments_) {
        arguments = *call.saved_arguments_;
    } else {
        // Snapshot the AAPCS stack arguments together. Keep the scalar path
        // for partially mapped stacks so unreadable words still become zero
        // independently, including at the end of the guest address space.
        const auto& registers = call.cpu_.registers();
        const auto prefix = call.prefix_argument_count_;
        const auto count = 4U - prefix;
        std::copy_n(registers.begin() + prefix, count, arguments.begin());
        auto stack = std::as_writable_bytes(std::span { arguments }.subspan(count));
        const auto sp = registers[13];
        if (std::endian::native != std::endian::little ||
            sp % AddressSpace::page_size > AddressSpace::page_size - stack.size() ||
            !memory_.accessible(sp, stack.size(), MemoryPermission::Read) ||
            !memory_.copy_out(sp, stack)) {
            for (std::size_t i = count; i < arguments.size(); ++i)
                arguments[i] = call.argument(i);
        }
    }
    const auto slot = call.cpu_.processor_id();
    pending_host_calls_.insert_or_assign(
        slot, PendingHostCall { call.process_id_, process_incarnation_,
                  mapping_generation_, host_call_thread_generations_[slot],
                  call.cpu_.registers(), arguments, call.cpu_.cpsr(),
                  std::string { call.symbol_ }, call.prefix_argument_count_,
                  call.entry_address_, call.registration_id_,
                  std::move(call.pending_ticket_), call.pending_host_continuation_ &&
                      call.return_boundary_ == UserlandHleCall::ReturnBoundary::LinkRegister,
                  call.pending_host_continuation_, std::move(call.pending_ready_),
                  std::move(call.pending_completion_), call.return_boundary_ });
    if (pending_call_observer_)
        pending_call_observer_(slot, true);
    // The serial completion owner installs a replacement wait directly.
    if (pending_call_wake_ && !call.reparking_)
        pending_call_wake_(slot);
    // Even an already completed ticket parks once. The next serial kernel
    // boundary observes its retained level state, so publication cannot race
    // the scheduler's subsequent Block transition and lose a wakeup.
    call.cpu_.halt(Dynarmic::HaltReason::UserDefined5);
}

bool UserlandHleRegistry::pending_call(std::size_t processor) const
{
    return pending_host_calls_.contains(processor);
}

bool UserlandHleRegistry::has_pending_calls() const
{
    return !pending_host_calls_.empty();
}

bool UserlandHleRegistry::pending_host_continuation(std::size_t processor) const
{
    const auto pending = pending_host_calls_.find(processor);
    return pending != pending_host_calls_.end() && pending->second.host_continuation;
}

bool UserlandHleRegistry::pending_call_uses_host_wake(std::size_t processor) const
{
    const auto pending = pending_host_calls_.find(processor);
    return pending != pending_host_calls_.end() && pending->second.host_wake;
}

bool UserlandHleRegistry::pending_call_ready(std::size_t processor) const
{
    const auto pending = pending_host_calls_.find(processor);
    return pending != pending_host_calls_.end() && pending->second.ready();
}

std::optional<std::uint64_t> UserlandHleRegistry::pending_call_sequence(
    std::size_t processor) const
{
    const auto found = pending_host_calls_.find(processor);
    if (found == pending_host_calls_.end())
        return std::nullopt;
    return found->second.ticket.sequence;
}

HostCompletionTicket UserlandHleRegistry::pending_call_ticket(std::size_t processor) const
{
    const auto found = pending_host_calls_.find(processor);
    return found == pending_host_calls_.end() ? HostCompletionTicket { } : found->second.ticket;
}

EventDelivery UserlandHleRegistry::complete_pending_call(
    Cpu& cpu, std::uint32_t process_id, bool defer_siblings)
{
    const auto slot = cpu.processor_id();
    const auto found = pending_host_calls_.find(slot);
    if (found == pending_host_calls_.end())
        return EventDelivery::TopologyChanged;
    if (!found->second.ready())
        return EventDelivery::NegativeCached;
    auto pending = std::move(found->second);
    pending_host_calls_.erase(found); // one consumer, before any continuation
    if (pending_call_observer_)
        pending_call_observer_(slot, false);
    if (pending.process_id != process_id ||
        pending.incarnation != process_incarnation_ ||
        pending.mapping_generation != mapping_generation_ ||
        pending.thread_generation != host_call_thread_generations_[slot])
        return EventDelivery::TopologyChanged;
    cpu.registers() = pending.registers;
    cpu.set_cpsr(pending.cpsr);
    cpu.clear_halt();
    UserlandHleCall call { *this, cpu, memory_, output_, process_id,
        pending.symbol, pending.prefix_arguments };
    call.saved_arguments_ = pending.arguments;
    call.entry_address_ = pending.entry_address;
    call.registration_id_ = pending.registration_id;
    call.return_boundary_ = pending.return_boundary;
    call.reparking_ = defer_siblings;
    const HleMeasurement measurement;
    pending.completion(call);
    const bool completed = !call.pending_ready_;
    if (completed && pending.registration_id && measurement.enabled)
        if (const auto* registration = find_registration(pending.registration_id))
            measurement.record(registration->image_suffix, pending.symbol);
    if (!finish_call(call))
        throw std::runtime_error { "cannot resume pending HLE return path" };
    // A completion may release another parked call without a new host edge.
    if (!defer_siblings && pending_call_wake_)
        for (const auto& [other, sibling] : pending_host_calls_)
            if (other != slot && sibling.ready())
                pending_call_wake_(other);
    return completed ? EventDelivery::CompletedRunnable : EventDelivery::AdvancedReparked;
}

void UserlandHleRegistry::register_call_gate(
    std::string suffix, std::function<void(UserlandHleCall&, const Handler&)> gate)
{
    const auto entry = call_gates_.insert_or_assign(std::move(suffix), std::move(gate)).first;
    for (auto& registration : registrations_)
        if (registration.image_suffix == entry->first)
            registration.gate = &entry->second;
}

void UserlandHleRegistry::cancel_pending_call(std::size_t processor)
{
    if (pending_host_calls_.erase(processor) && pending_call_observer_)
        pending_call_observer_(processor, false);
    ++host_call_thread_generations_[processor];
}

void UserlandHleRegistry::cancel_pending_calls()
{
    if (pending_call_observer_)
        for (const auto& item : pending_host_calls_)
            pending_call_observer_(item.first, false);
    pending_host_calls_.clear();
    host_call_thread_generations_.clear();
    ++mapping_generation_;
}

} // namespace ilemu
