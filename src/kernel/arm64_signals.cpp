// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, you can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/arm64_signals.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/arm64_darwin_kernel.hpp"
#include "kernel/arm64_process_request.hpp"

#include <span>

namespace ilemu {
namespace {

    namespace error = darwin::error;
    namespace signal = darwin::signal;

    // XNU 2422 bsd/sys/signal.h and bsd/kern/kern_sig.c.
    constexpr std::uint32_t on_stack = 0x0001U;
    constexpr std::uint32_t no_defer = 0x0010U;
    constexpr std::uint32_t with_info = 0x0040U;
    constexpr std::uint32_t user_action_flags = 0x007fU;
    constexpr std::uint32_t queried_action_flags =
        on_stack | signal::restart_action_flag | no_defer | with_info;

    std::uint64_t read_word(std::span<const std::byte, 8> bytes)
    {
        std::uint64_t value = 0;
        for (std::size_t index = 0; index < bytes.size(); ++index)
            value |= std::to_integer<std::uint64_t>(bytes[index])
                     << (index * 8U);
        return value;
    }

    void write_word(std::uint64_t value, std::span<std::byte, 8> bytes)
    {
        for (auto& byte : bytes) {
            byte = static_cast<std::byte>(value & 0xffU);
            value >>= 8U;
        }
    }

    bool ignored_by_default(std::uint32_t signum)
    {
        return signum == signal::urgent || signum == signal::child ||
               signum == signal::io || signum == signal::window_change ||
               signum == signal::information || signum == signal::resume;
    }

} // namespace

std::uint32_t Arm64SignalState::sigaction(AddressSpace64& memory,
    std::uint64_t raw_signum, std::uint64_t input, std::uint64_t output)
{
    const auto signum = static_cast<std::uint32_t>(raw_signum);
    if (signum == 0 || signum >= actions_.size() || signum == signal::kill ||
        signum == signal::stop)
        return error::invalid_argument;
    auto& action = actions_[signum];
    if (output != 0) {
        // user64_sigaction omits the trampoline. XNU copies it out before
        // reading __user64_sigaction, including when the pointers alias.
        auto flags = action.flags & queried_action_flags;
        if (signum == signal::child) {
            flags |= action.flags &
                     (signal::no_child_stop_flag | signal::no_child_wait_flag);
            if (action.handler == signal::ignore_action)
                flags |= signal::no_child_wait_flag;
        }
        std::array<std::byte, 16> raw;
        const auto bytes = std::span { raw };
        write_word(action.handler, bytes.first<8>());
        write_word((static_cast<std::uint64_t>(flags) << 32U) | action.mask,
            bytes.last<8>());
        if (!memory.copy_to_user(output, bytes))
            return error::bad_address;
    }
    if (input != 0) {
        std::array<std::byte, 24> raw;
        const auto bytes = std::span { raw };
        if (!memory.copy_out(input, bytes))
            return error::bad_address;
        const auto mask_and_flags = read_word(bytes.last<8>());
        action = {
            .handler = read_word(bytes.first<8>()),
            .trampoline = read_word(bytes.subspan<8, 8>()),
            .mask = static_cast<std::uint32_t>(mask_and_flags) &
                    ~DarwinSignalState::unmaskable,
            .flags = static_cast<std::uint32_t>(mask_and_flags >> 32U) &
                     user_action_flags,
        };
        discard_ignored(signum);
    }
    return 0;
}

std::uint32_t Arm64SignalState::sigmask(AddressSpace64& memory,
    std::size_t thread, bool thread_only, std::uint64_t how,
    std::uint64_t input, std::uint64_t output)
{
    const auto previous = masks_.mask(thread);
    if (input != 0) {
        const auto mask = memory.read32(input);
        if (!mask)
            return error::bad_address;
        const auto scope = thread_only ? DarwinSignalState::Scope::Thread
                                       : DarwinSignalState::Scope::Process;
        if (!masks_.update(
                thread, static_cast<std::uint32_t>(how), *mask, scope))
            return error::invalid_argument;
    }
    // kern_sig.c ignores copyout failure for both mask syscalls.
    if (output != 0)
        static_cast<void>(memory.write32(output, previous));
    return 0;
}

void Arm64SignalState::initialize_thread(std::size_t thread, std::size_t parent)
{
    masks_.initialize(thread, masks_.inherited_mask(parent));
}

bool Arm64SignalState::suppress_child_exit_signal() const
{
    const auto& action = actions_[signal::child];
    return action.handler == signal::ignore_action ||
           (action.flags & signal::no_child_wait_flag) != 0;
}

void Arm64SignalState::retire_thread(std::size_t thread)
{
    masks_.retire(thread);
}

void Arm64SignalState::discard_ignored(std::uint32_t signum) noexcept
{
    const auto handler = actions_[signum].handler;
    if (handler == signal::ignore_action ||
        (handler == signal::default_action && ignored_by_default(signum)))
        masks_.discard(1U << (signum - 1U));
}

void Arm64SignalState::inherit_for_image(const Arm64SignalState& parent,
    std::size_t thread, bool replace, const Arm64SpawnAttributes& attributes)
{
    const auto inherited_mask = replace ? parent.masks_.mask(thread)
                                        : parent.masks_.inherited_mask(thread);
    masks_.reset(0, attributes.signal_mask.value_or(inherited_mask));
    if (this != &parent)
        actions_ = parent.actions_;

    for (std::uint32_t signum = 1; signum < actions_.size(); ++signum) {
        auto& action = actions_[signum];
        if (attributes.signal_defaults & (1U << (signum - 1U))) {
            action = { .flags = 0 };
        } else {
            // execsigs preserves ignored dispositions and resets caught ones.
            if (action.handler != signal::ignore_action)
                action.handler = signal::default_action;
            action.flags &= ~on_stack;
        }
        discard_ignored(signum);
    }
}

void Arm64DarwinKernel::inherit_signals_for_image(
    const Arm64DarwinKernel& caller, bool replace,
    const Arm64SpawnAttributes& attributes)
{
    signals_.inherit_for_image(
        caller.signals_, caller.current_thread_slot_, replace, attributes);
}

void Arm64SignalState::inherit_for_fork(
    const Arm64SignalState& parent, std::size_t thread)
{
    masks_.reset(0, parent.masks_.inherited_mask(thread));
    actions_ = parent.actions_;
}

} // namespace ilemu
