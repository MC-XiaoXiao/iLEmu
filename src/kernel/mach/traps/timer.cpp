// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "kernel/mach_timer.hpp"

#include "../support.hpp"
#include "kernel/kernel.hpp"
#include "kernel/mach_clock_abi.hpp"
#include "mach/mig_wire_abi.hpp"

#include <algorithm>

namespace ilemu {
namespace {
    namespace mach = darwin::mach;
    namespace ipc = xnu::ipc;

    // XNU translates a receive right before checking the object's IKOT_TIMER.
    std::pair<std::uint32_t, std::uint32_t> resolve_timer_locked(
        const KernelSharedState& state, std::uint32_t pid, std::uint32_t name)
    {
        const auto entry = state.mach_namespaces.lookup(pid, name);
        if (!entry)
            return { mach::invalid_name, 0 };
        if ((entry->type & ipc::type_mask(ipc::Right::Receive)) == 0)
            return { mach::invalid_right, 0 };
        if (!state.mach_timers.contains(entry->object))
            return { mach::invalid_argument, 0 };
        return { mach::success, entry->object };
    }
}

std::uint32_t mach_timer::create_locked(
    KernelSharedState& state, std::uint32_t pid, Output& output)
{
    const auto object = state.allocate_mach_object();
    if (!state.mach_port_objects.create(object, pid))
        return ipc::null_name;
    state.mach_timers.emplace(
        object, KernelSharedState::MachTimer { pid, std::nullopt });
    state.mach_queues.try_emplace(object);
    const auto name = state.mach_namespaces.allocate(
        pid, object, ipc::type_mask(ipc::Right::Receive));
    if (!name) {
        mach_support::remove_port_object_locked(state, object);
        return ipc::null_name;
    }
    state.note_kernel_event_transition();
    output.write("[timer] create pid=" + std::to_string(pid) +
                 " name=" + std::to_string(*name) +
                 " object=" + std::to_string(object) + "\n");
    return *name;
}

std::uint32_t mach_timer::destroy_locked(
    KernelSharedState& state, std::uint32_t pid, std::uint32_t name)
{
    const auto [error, object] = resolve_timer_locked(state, pid, name);
    if (error != mach::success)
        return error;
    state.mach_timer_deadlines.erase(object);
    state.mach_timers.erase(object);
    state.note_kernel_event_transition();
    // Ordinary receive-right destruction drains queued messages and removes
    // the port from its sets.
    return mach_support::destroy_port_name_locked(state, pid, name)
               ? mach::success
               : mach::invalid_argument;
}

std::uint32_t mach_timer::arm_locked(KernelSharedState& state,
    std::uint32_t pid, std::uint32_t name, std::uint64_t absolute_time,
    std::uint64_t time_nanoseconds, Output& output)
{
    const auto [error, object] = resolve_timer_locked(state, pid, name);
    if (error != mach::success)
        return error;
    state.mach_timer_deadlines.upsert(object, time_nanoseconds);
    state.mach_timers.at(object).deadline = absolute_time;
    state.note_kernel_event_transition();
    if (output.enabled("[timer]"))
        output.write("[timer] arm pid=" + std::to_string(pid) + " name=" +
                     std::to_string(name) + " object=" + std::to_string(object) +
                     " deadline=" + std::to_string(absolute_time) + "\n");
    return mach::success;
}

std::pair<std::uint32_t, std::uint64_t> mach_timer::cancel_locked(
    KernelSharedState& state, std::uint32_t pid, std::uint32_t name)
{
    const auto [error, object] = resolve_timer_locked(state, pid, name);
    if (error != mach::success)
        return { error, 0 };
    auto& timer = state.mach_timers.at(object);
    const auto absolute_time = timer.deadline.value_or(0);
    timer.deadline.reset();
    state.mach_timer_deadlines.erase(object);
    state.note_kernel_event_transition();
    return { mach::success, absolute_time };
}

void mach_timer::deliver_due_locked(
    KernelSharedState& state, std::uint64_t now, Output& output)
{
    using namespace darwin::mig_wire;
    auto due = state.mach_timer_deadlines.keys_due(now);
    std::ranges::sort(due);
    for (const auto object : due) {
        // XNU mk_timer_expire_msg_t is a Mach header plus three zero uint64_t.
        KernelSharedState::MachMessage message;
        message.bytes.resize(message_header_size + 3U * sizeof(std::uint64_t));
        mach_support::write_little_word(
            message.bytes, header_bits_offset, disposition_copy_send);
        mach_support::write_little_word(message.bytes, header_size_offset,
            static_cast<std::uint32_t>(message.bytes.size()));
        mach_support::write_little_word(
            message.bytes, header_remote_port_offset, object);
        message.destination = object;
        state.enqueue_mach_message_locked(object, std::move(message));
        state.mach_timers.at(object).deadline.reset();
        state.mach_timer_deadlines.erase(object);
        output.write("[timer] expired port=" + std::to_string(object) + "\n");
    }
    if (!due.empty())
        state.note_kernel_event_transition();
}

void CompatibilityKernel::dispatch_mach_timer_trap(Cpu& cpu, std::uint32_t trap)
{
    auto& registers = cpu.registers();
    const auto name = registers[0];
    const auto legacy_result = [](std::uint32_t result) {
        return result == mach::success ? result : mach::invalid_argument;
    };
    switch (trap) {
    case 91: {
        const std::lock_guard lock { shared_state_->mach_mutex };
        registers[0] =
            mach_timer::create_locked(*shared_state_, process_.pid, output_);
        return;
    }
    case 92: {
        const std::lock_guard lock { shared_state_->mach_mutex };
        registers[0] = legacy_result(
            mach_timer::destroy_locked(*shared_state_, process_.pid, name));
        return;
    }
    case 93: {
        const auto deadline = std::uint64_t { registers[1] } |
                              (std::uint64_t { registers[2] } << 32U);
        const std::lock_guard lock { shared_state_->mach_mutex };
        registers[0] = legacy_result(mach_timer::arm_locked(
            *shared_state_, process_.pid, name, deadline, deadline, output_));
        return;
    }
    case 94: {
        const auto [error, armed_time] = [&] {
            const std::lock_guard lock { shared_state_->mach_mutex };
            return mach_timer::cancel_locked(
                *shared_state_, process_.pid, name);
        }();
        if (error != mach::success) {
            registers[0] = legacy_result(error);
            return;
        }
        const auto address = registers[1];
        if (address != 0 &&
            (!memory_.write32(
                 address, static_cast<std::uint32_t>(armed_time)) ||
                !memory_.write32(address + 4,
                    static_cast<std::uint32_t>(armed_time >> 32U)))) {
            registers[0] = mach::failure;
        } else {
            registers[0] = mach::success;
        }
        return;
    }
    default:
        registers[0] = mach::invalid_argument;
        return;
    }
}

} // namespace ilemu
