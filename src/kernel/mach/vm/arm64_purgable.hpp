// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "arm64_transfer.hpp"
#include "foundation/vm_purgable.hpp"

namespace ilemu::vm_mig::arm64_purgable {

inline constexpr std::uint32_t identifier = 4818;

inline std::uint32_t control_locked(KernelSharedState& state,
    AddressSpace64& memory, std::uint64_t address, std::uint32_t command,
    std::uint32_t& value)
{
    namespace mach = darwin::mach;
    const auto input = value;
    if (command == vm_purgable::purge_all) {
        for (const auto& [pid, map] : state.arm64_task_address_spaces) {
            const auto process = state.processes.find(pid);
            if (process != state.processes.end() && !process->second.exited)
                map->purge_volatile_objects();
        }
        for (const auto& [_, entry] : state.mach_memory_entries) {
            if (entry.object && entry.object->purgable)
                entry.object->purgable->purge_if_volatile();
        }
    } else {
        if (command != vm_purgable::get_state && command != vm_purgable::set_state)
            return mach::invalid_argument;
        if (command == vm_purgable::set_state &&
            (input & ~vm_purgable::argument_mask) != 0)
            return mach::invalid_argument;
        constexpr auto page_mask = AddressSpace64::page_size - 1U;
        address &= ~page_mask;
        const auto region = memory.region_at_or_after(address);
        if (!region || region->address > address)
            return mach::invalid_address;
        if (!has_permission(region->permissions, MemoryPermission::Write))
            return 2U; // KERN_PROTECTION_FAILURE
        if (!region->purgable)
            return mach::invalid_argument;
        const auto result = region->purgable->control(command, input);
        if (!result)
            return mach::invalid_argument;
        value = *result;
    }
    return mach::success;
}

inline std::optional<std::uint32_t> dispatch_locked(
    KernelSharedState& state, KernelSharedState::MachMessage& request)
{
    using namespace darwin::mig_wire;
    using mach_support::read_little_word;
    namespace mach = darwin::mach;

    const auto error = [&](std::uint32_t result) {
        return mach_ipc::enqueue_kernel_reply_locked(
            state, request, identifier, std::array { 0U, 1U, result });
    };
    const auto bytes = std::span<const std::byte>(request.bytes);
    if (bytes.size() != 48U ||
        (read_little_word(bytes, 0U) & message_complex_bit))
        return error(darwin::mig::bad_arguments);
    auto* memory = arm64_transfer::target_memory_locked(state, request);
    if (!memory)
        return error(mach::invalid_argument);

    const auto command = read_little_word(bytes, 40U);
    const auto input = read_little_word(bytes, 44U);
    auto output = input;
    const auto status = control_locked(state, *memory,
        arm64_transfer::wide_argument(bytes, 32U), command, output);
    if (status != mach::success)
        return error(status);
    return mach_ipc::enqueue_kernel_reply_locked(
        state, request, identifier, std::array { 0U, 1U, mach::success, output });
}
} // namespace ilemu::vm_mig::arm64_purgable
