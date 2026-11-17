// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/cpu.hpp"
#include "foundation/userland_hle.hpp"

#include <algorithm>
#include <cassert>
#include <new>
#include <stdexcept>
#include <utility>

namespace ilemu {

void UserlandHleCall::suspend_for_host(std::shared_ptr<HostCompletionSource> source,
    Continuation completion, std::uint64_t completion_sequence)
{
    assert(source);
    suspend_for_host(std::vector { std::move(source) },
        std::move(completion), completion_sequence);
}

void UserlandHleCall::suspend_for_host(
    std::vector<std::shared_ptr<HostCompletionSource>> sources,
    Continuation completion, std::uint64_t completion_sequence)
{
    assert(completion && !pending_completion_ && !tail_call_address_ &&
        !resume_original_ && !resume_original_persistently_);
    pending_sources_ = std::move(sources);
    pending_completion_ = std::move(completion);
    pending_sequence_ = completion_sequence;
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
    if (!call.pending_completion_)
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
    for (std::size_t i = 0; i < arguments.size(); ++i)
        arguments[i] = call.argument(i);
    const auto slot = call.cpu_.processor_id();
    const auto generation = ++next_host_completion_generation_;
    const auto remaining = std::max(std::size_t { 1 }, call.pending_sources_.size());
    pending_host_calls_.insert_or_assign(
        slot, PendingHostCall { call.process_id_, process_incarnation_,
                  mapping_generation_, host_call_thread_generations_[slot],
                  call.cpu_.registers(), arguments, call.cpu_.cpsr(),
                  std::string { call.symbol_ }, call.prefix_argument_count_,
                  call.entry_address_, call.registration_id_,
                  call.pending_sequence_, call.pending_host_continuation_ &&
                      call.return_boundary_ == UserlandHleCall::ReturnBoundary::LinkRegister,
                  generation, remaining, std::move(call.pending_sources_),
                  std::move(call.pending_completion_), call.return_boundary_ });
    const auto& pending = pending_host_calls_.at(slot);
    const HostCompletionToken token { slot, generation };
    if (pending.sources.empty())
        host_completions_->publish(token);
    else
        for (const auto& source : pending.sources)
            source->subscribe(host_completions_, token);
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

bool UserlandHleRegistry::pending_call_ready(std::size_t processor) const
{
    const auto pending = pending_host_calls_.find(processor);
    return pending != pending_host_calls_.end() && pending->second.remaining == 0;
}

std::optional<std::uint64_t> UserlandHleRegistry::pending_call_sequence(
    std::size_t processor) const
{
    const auto found = pending_host_calls_.find(processor);
    if (found == pending_host_calls_.end())
        return std::nullopt;
    return found->second.sequence;
}

void UserlandHleRegistry::service_host_completions()
{
    for (const auto token : host_completions_->take()) {
        const auto found = pending_host_calls_.find(token.processor);
        if (found == pending_host_calls_.end() ||
            found->second.completion_generation != token.generation)
            continue;
        auto& pending = found->second;
        assert(pending.remaining != 0);
        if (--pending.remaining == 0)
            ready_host_calls_.insert(token.processor);
    }
}

std::optional<std::size_t> UserlandHleRegistry::next_ready_call() const
{
    if (ready_host_calls_.empty())
        return std::nullopt;
    return *ready_host_calls_.begin();
}

bool UserlandHleRegistry::complete_pending_call(
    Cpu& cpu, std::uint32_t process_id)
{
    const auto slot = cpu.processor_id();
    const auto found = pending_host_calls_.find(slot);
    if (found == pending_host_calls_.end() || found->second.remaining != 0)
        return false;
    auto pending = std::move(found->second);
    pending_host_calls_.erase(found); // one consumer, before any continuation
    ready_host_calls_.erase(slot);
    if (pending.process_id != process_id ||
        pending.incarnation != process_incarnation_ ||
        pending.mapping_generation != mapping_generation_ ||
        pending.thread_generation != host_call_thread_generations_[slot])
        return false;
    cpu.registers() = pending.registers;
    cpu.set_cpsr(pending.cpsr);
    cpu.clear_halt();
    UserlandHleCall call { *this, cpu, memory_, output_, process_id,
        pending.symbol, pending.prefix_arguments };
    call.saved_arguments_ = pending.arguments;
    call.entry_address_ = pending.entry_address;
    call.registration_id_ = pending.registration_id;
    call.return_boundary_ = pending.return_boundary;
    pending.completion(call);
    const bool completed = !call.pending_completion_;
    if (!finish_call(call))
        throw std::runtime_error { "cannot resume pending HLE return path" };
    return completed;
}

void UserlandHleRegistry::register_call_gate(
    std::string suffix, std::function<void(UserlandHleCall&, Handler)> gate)
{
    call_gates_.insert_or_assign(std::move(suffix), std::move(gate));
}

void UserlandHleRegistry::cancel_pending_call(std::size_t processor)
{
    pending_host_calls_.erase(processor);
    ready_host_calls_.erase(processor);
    ++host_call_thread_generations_[processor];
}

void UserlandHleRegistry::cancel_pending_calls()
{
    pending_host_calls_.clear();
    ready_host_calls_.clear();
    host_call_thread_generations_.clear();
    ++mapping_generation_;
}

} // namespace ilemu
