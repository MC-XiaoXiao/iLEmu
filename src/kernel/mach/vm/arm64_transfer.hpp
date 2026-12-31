// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "../../bsd/security/sandbox.hpp"
#include "../transport/kernel_reply.hpp"
#include "foundation/address_space64.hpp"

#include <new>

namespace ilemu::vm_mig::arm64_transfer {

inline constexpr std::uint32_t read = 4804;
inline constexpr std::uint32_t copy = 4807;
inline constexpr std::uint32_t read_overwrite = 4808;

inline bool handles(std::uint32_t identifier)
{
    return identifier == read || identifier == copy || identifier == read_overwrite;
}

// The caller has copied in the destination right and holds mach_mutex.
// Resolve only live guest task-control objects and their registered maps.
inline AddressSpace64* task_memory_for_object_locked(const KernelSharedState& state,
    std::uint32_t object)
{
    const auto task = state.task_port_pids.find(object);
    if (task == state.task_port_pids.end())
        return nullptr;
    const auto process = state.processes.find(task->second);
    const auto memory = state.arm64_task_address_spaces.find(task->second);
    return process != state.processes.end() && !process->second.exited &&
            memory != state.arm64_task_address_spaces.end()
        ? memory->second : nullptr;
}

inline AddressSpace64* target_memory_locked(const KernelSharedState& state,
    const KernelSharedState::MachMessage& request)
{
    return request.destination_send_object == request.destination
        ? task_memory_for_object_locked(state, request.destination) : nullptr;
}

inline bool requires_verified_execution_locked(const KernelSharedState& state,
    const KernelSharedState::MachMessage& request, const AddressSpace64& target)
{
    return target.requires_verified_execution() ||
        bsd::sandbox::enforce_locked(state, request.sender_pid,
            { .operation = "load-unsigned-code" }) != 0;
}

inline std::uint64_t wide_argument(
    std::span<const std::byte> bytes, std::size_t offset)
{
    using mach_support::read_little_word;
    return std::uint64_t { read_little_word(bytes, offset) } |
           (std::uint64_t { read_little_word(bytes, offset + 4U) } << 32U);
}

inline std::optional<std::uint32_t> dispatch_locked(KernelSharedState& state,
    KernelSharedState::MachMessage& request, std::uint32_t identifier)
{
    using namespace darwin::mig_wire;
    using mach_support::read_little_word;
    namespace mach = darwin::mach;
    const auto reply = [&](std::uint32_t result) {
        return mach_ipc::enqueue_kernel_reply_locked(
            state, request, identifier, std::array { 0U, 1U, result });
    };
    const bool reading = identifier == read;
    const auto bytes = std::span<const std::byte>(request.bytes);
    if (bytes.size() != (reading ? 48U : 56U) ||
        (read_little_word(bytes, 0) & message_complex_bit) != 0)
        return reply(darwin::mig::bad_arguments);

    auto* memory = target_memory_locked(state, request);
    if (!memory)
        return reply(mach::invalid_argument);

    const auto source = wide_argument(bytes, 32U);
    const auto length = wide_argument(bytes, 40U);
    if (length > mach_support::maximum_ool_payload)
        return reply(mach::resource_shortage);
    const auto size = static_cast<std::size_t>(length);
    if (!memory->accessible(source, size, MemoryPermission::None))
        return reply(mach::invalid_address);
    if (!memory->accessible(source, size, MemoryPermission::Read))
        return reply(2U); // KERN_PROTECTION_FAILURE

    const auto target = reading ? 0U : wide_argument(bytes, 48U);
    auto* destination = memory;
    if (identifier == read_overwrite) {
        // mach_vm_copy operates within one map. mach_vm_read_overwrite
        // instead writes into the sender's already allocated buffer.
        const auto sender = state.arm64_task_address_spaces.find(request.sender_pid);
        if (sender == state.arm64_task_address_spaces.end() || !sender->second)
            return reply(mach::invalid_argument);
        destination = sender->second;
    }
    if (!reading) {
        if (!destination->accessible(target, size, MemoryPermission::None))
            return reply(mach::invalid_address);
        if (!destination->accessible(target, size, MemoryPermission::Write))
            return reply(2U);
    }

    std::vector<std::byte> snapshot;
    try {
        snapshot.resize(size);
        if (!memory->copy_out(source, snapshot))
            return reply(mach::invalid_address);
        if (!reading) {
            // A snapshot preserves the source even when both ranges overlap.
            if (!destination->write(target, snapshot))
                return reply(mach::invalid_address);
            if (identifier == read_overwrite) {
                const std::array payload { 0U, 1U, mach::success,
                    static_cast<std::uint32_t>(length), static_cast<std::uint32_t>(length >> 32U) };
                return mach_ipc::enqueue_kernel_reply_locked(state, request, identifier, payload);
            }
            return reply(mach::success);
        }
    } catch (const std::bad_alloc&) {
        return reply(mach::resource_shortage);
    }

    const auto count = static_cast<std::uint32_t>(length);
    const std::array payload { 1U, 0U, count, ool_descriptor_metadata(false),
        0U, 1U, count };
    std::vector<KernelSharedState::MachMessage::OolPayload> buffers;
    buffers.push_back({ complex_descriptor_base, std::move(snapshot) });
    // The common receive path widens the descriptor and maps the snapshot
    // in the receiving task, keeping it independent of the source map.
    return mach_ipc::enqueue_kernel_reply_locked(state, request, identifier,
        payload, {}, {}, true, std::move(buffers));
}

} // namespace ilemu::vm_mig::arm64_transfer
