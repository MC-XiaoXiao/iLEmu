// SPDX-License-Identifier: GPL-3.0-or-later
#include "foundation/userland_hle64.hpp"

#include "foundation/address_space64.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <utility>

namespace ilemu {
namespace {
    constexpr std::uint32_t call_instruction = 0xd4000001U | (UserlandHleRegistry64::call_svc << 5U);
    constexpr auto rx = MemoryPermission::Read | MemoryPermission::Execute;
    constexpr auto rw = MemoryPermission::Read | MemoryPermission::Write;
}

UserlandHleCall64::UserlandHleCall64(UserlandHleRegistry64& registry,
    std::uint32_t thread, std::shared_ptr<const Context> context,
    bool completion)
    : registry_ { registry }
    , thread_ { thread }
    , context_ { std::move(context) }
    , action_ { completion ? Action::Return : Action::Original }
{
}

std::uint64_t UserlandHleCall64::argument(std::size_t index) const
{
    const auto& state = registry_.cpu_.state();
    if (index < 8)
        return state.x[index];
    if (index - 8 > (std::numeric_limits<std::uint64_t>::max() - state.sp) / 8)
        return 0;
    return memory().read64(state.sp + (index - 8) * 8).value_or(0);
}
std::uint64_t UserlandHleCall64::result() const
{
    return registry_.cpu_.state().x[0];
}
std::uint32_t UserlandHleCall64::process_id() const
{
    return registry_.process_id_;
}
AddressSpace64& UserlandHleCall64::memory() const { return registry_.memory_; }
std::uint64_t UserlandHleCall64::intern_string(std::string_view value)
{
    return registry_.intern_string(value);
}
void UserlandHleCall64::set_return(std::uint64_t value)
{
    registry_.cpu_.state().x[0] = value;
    action_ = Action::Return;
}
void UserlandHleCall64::resume_original() { action_ = Action::Original; }
bool UserlandHleCall64::tail_call_guest_function(
    std::uint64_t address, std::span<const std::uint64_t> arguments)
{
    return registry_.call_guest(*this, address, arguments, { });
}
bool UserlandHleCall64::call_guest_function(std::uint64_t address,
    std::span<const std::uint64_t> arguments, Continuation continuation)
{
    return continuation && registry_.call_guest(*this, address, arguments,
                               std::move(continuation));
}

UserlandHleRegistry64::UserlandHleRegistry64(
    AddressSpace64& memory, Cpu64& cpu, std::uint32_t process_id)
    : memory_ { memory }
    , cpu_ { cpu }
    , process_id_ { process_id }
{
}
UserlandHleRegistry64::~UserlandHleRegistry64()
{
    for (const auto& [entry, handler] : handlers_)
        cpu_.remove_instruction_fetch_override(entry);
    for (const auto& leaf : leaves_)
        cpu_.remove_instruction_fetch_override(leaf.entry);
    cpu_.set_instruction_fetch_bypass(std::nullopt);
}
bool UserlandHleRegistry64::register_function(
    std::uint64_t entry, Handler handler)
{
    if (!handler || handlers_.contains(entry) ||
        std::ranges::find(leaves_, entry, &LeafEntry::entry) != leaves_.end() ||
        memory_.read32(entry, MemoryPermission::Execute) == call_instruction)
        return false;
    if (!cpu_.set_instruction_fetch_override(entry, call_instruction))
        return false;
    try {
        handlers_.emplace(entry, std::move(handler));
    } catch (...) {
        cpu_.remove_instruction_fetch_override(entry);
        throw;
    }
    return true;
}
bool UserlandHleRegistry64::register_leaf(std::uint64_t entry, LeafHandler handler)
{
    if (!handler || handlers_.contains(entry) ||
        std::ranges::find(leaves_, entry, &LeafEntry::entry) != leaves_.end() ||
        memory_.read32(entry, MemoryPermission::Execute) == call_instruction)
        return false;
    leaves_.push_back({ entry, std::move(handler) });
    if (cpu_.set_instruction_fetch_override(entry, call_instruction))
        return true;
    leaves_.pop_back();
    return false;
}

bool UserlandHleRegistry64::try_dispatch_leaf(std::uint32_t svc)
{
    auto& state = cpu_.state();
    if (svc != call_svc || state.pc < 4)
        return false;
    const auto leaf = std::ranges::find(leaves_, state.pc - 4, &LeafEntry::entry);
    return leaf != leaves_.end() &&
        leaf->handler(memory_, cpu_, state) == LeafResult::Completed;
}

void UserlandHleRegistry64::prepare_thread(std::uint32_t thread)
{
    const auto entry = original_instructions_.find(thread);
    cpu_.set_instruction_fetch_bypass(entry == original_instructions_.end()
                                          ? std::nullopt
                                          : std::optional { entry->second });
    if (entry != original_instructions_.end())
        original_instructions_.erase(entry);
}
void UserlandHleRegistry64::forget_thread(std::uint32_t thread)
{
    original_instructions_.erase(thread);
    pending_.erase(thread);
}
void UserlandHleRegistry64::inherit_mappings(
    const UserlandHleRegistry64& parent, std::uint32_t parent_thread,
    std::uint32_t child_thread)
{
    for (const auto& [entry, handler] : parent.handlers_)
        static_cast<void>(register_function(entry, handler));
    for (const auto& leaf : parent.leaves_)
        static_cast<void>(register_leaf(leaf.entry, leaf.handler));
    strings_ = parent.strings_;
    string_page_ = parent.string_page_;
    string_offset_ = parent.string_offset_;
    return_gate_ = parent.return_gate_;
    if (const auto pending = parent.pending_.find(parent_thread);
        pending != parent.pending_.end())
        pending_[child_thread] = pending->second;
    if (const auto original = parent.original_instructions_.find(parent_thread);
        original != parent.original_instructions_.end())
        original_instructions_[child_thread] = original->second;
}
bool UserlandHleRegistry64::dispatch(std::uint32_t svc, std::uint32_t thread, bool tried_leaf)
{
    if (svc != call_svc || cpu_.state().pc < 4)
        return false;
    const auto entry = cpu_.state().pc - 4;
    const auto leaf = std::ranges::find(leaves_, entry, &LeafEntry::entry);
    if (leaf != leaves_.end()) {
        if (tried_leaf || leaf->handler(memory_, cpu_, cpu_.state()) == LeafResult::Declined) {
            cpu_.state().pc = entry;
            original_instructions_[thread] = entry;
        }
        return true;
    }
    const auto pending = pending_.find(thread);
    if (return_gate_ != 0 && entry == return_gate_ &&
        pending != pending_.end() && !pending->second.empty()) {
        auto next = std::move(pending->second.back());
        pending->second.pop_back();
        if (pending->second.empty())
            pending_.erase(pending);
        cpu_.state().x[30] = next.context->original.x[30];
        UserlandHleCall64 call { *this, thread, std::move(next.context), true };
        next.continuation(call);
        finish(call);
        return true;
    }
    const auto handler = handlers_.find(entry);
    if (handler == handlers_.end())
        return false;
    auto original = cpu_.state();
    original.pc = entry;
    auto context = std::make_shared<const UserlandHleCall64::Context>(
        UserlandHleCall64::Context { entry, original });
    UserlandHleCall64 call { *this, thread, std::move(context), false };
    handler->second(call);
    finish(call);
    return true;
}
void UserlandHleRegistry64::finish(UserlandHleCall64& call)
{
    auto& state = cpu_.state();
    if (call.action_ == UserlandHleCall64::Action::Original) {
        state = call.context_->original;
        original_instructions_.insert_or_assign(
            call.thread_, call.context_->entry);
    } else if (call.action_ == UserlandHleCall64::Action::Return) {
        state.x[30] = call.context_->original.x[30];
        state.pc = state.x[30];
    }
}
bool UserlandHleRegistry64::call_guest(UserlandHleCall64& call,
    std::uint64_t address, std::span<const std::uint64_t> arguments,
    Handler continuation)
{
    if (address % 4 != 0 || arguments.size() > 8 ||
        !memory_.accessible(address, 4, MemoryPermission::Execute) ||
        (cpu_.state().sp & 15U) != 0)
        return false;
    const bool return_to_gate = static_cast<bool>(continuation);
    if (return_to_gate && return_gate_ == 0) {
        const auto page = memory_.allocate(AddressSpace64::user_page_size, rx);
        if (!page)
            return false;
        if (!memory_.copy_in(
                *page, std::as_bytes(std::span { &call_instruction, 1 }))) {
            static_cast<void>(
                memory_.unmap(*page, AddressSpace64::user_page_size));
            return false;
        }
        return_gate_ = *page;
    }
    if (continuation)
        pending_[call.thread_].push_back(
            { call.context_, std::move(continuation) });
    auto& state = cpu_.state();
    std::ranges::copy(arguments, state.x.begin());
    state.x[30] = return_to_gate ? return_gate_ : call.context_->original.x[30];
    state.pc = address;
    call.action_ = UserlandHleCall64::Action::Guest;
    return true;
}
std::uint64_t UserlandHleRegistry64::intern_string(std::string_view value)
{
    if (const auto found = strings_.find(value); found != strings_.end())
        return found->second;
    if (value.size() >= AddressSpace64::user_page_size)
        return 0;
    const auto size = value.size() + 1;
    if (string_page_ == 0 ||
        size > AddressSpace64::user_page_size - string_offset_) {
        const auto page = memory_.allocate(AddressSpace64::user_page_size, rw);
        if (!page)
            return 0;
        string_page_ = *page;
        string_offset_ = 0;
    }
    const auto address = string_page_ + string_offset_;
    const std::string terminated { value };
    if (!memory_.copy_in(
            address, std::as_bytes(std::span { terminated.c_str(), size })))
        return 0;
    strings_.emplace(value, address);
    string_offset_ += size;
    return address;
}
} // namespace ilemu
