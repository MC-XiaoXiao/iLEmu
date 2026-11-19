// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Implement the guest sandbox compatibility query boundary.

#include "sandbox.hpp"

#include "foundation/address_space.hpp"
#include "foundation/address_space64.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <span>

namespace ilemu::bsd::sandbox {
namespace {

    constexpr std::uint32_t initialize_compiled_profile = 0U;
    constexpr std::uint32_t initialize_named_profile = 1U;
    constexpr std::uint32_t submit_policy_update = 15U;
    constexpr std::uint32_t path_filter = 1U;
    constexpr std::size_t request_word_count = 6U;
    constexpr std::size_t maximum_operation_size = 256U;
    constexpr std::size_t maximum_path_size = 4096U;
    constexpr std::size_t maximum_policy_update_size = 1U << 20U;

} // namespace

CallResult dispatch(AddressSpace& memory, DarwinVersion version,
    std::uint32_t operation, std::uint32_t argument)
{
    const auto policy_update = operation == submit_policy_update;
    if (operation != check_operation && operation != initialize_named_profile &&
        operation != initialize_compiled_profile && !policy_update)
        return CallResult::Unsupported;
    if (policy_update && (version < DarwinGeneration::Ios6))
        return CallResult::Unsupported;
    const auto slot_size = (version >= DarwinGeneration::Ios6) ? 8U : 4U;
    const auto slot_count = operation == initialize_named_profile ? 1U
        : operation == initialize_compiled_profile ? 2U
        : policy_update ? 3U : request_word_count;
    const auto request_size = static_cast<std::uint32_t>(slot_count) * slot_size;
    if (argument == 0U ||
        argument >
            std::numeric_limits<std::uint32_t>::max() -
                (request_size - 1U)) {
        return CallResult::BadAddress;
    }

    std::array<std::uint64_t, request_word_count> request { };
    for (std::size_t index = 0; index < slot_count; ++index) {
        const auto address = argument + static_cast<std::uint32_t>(index) * slot_size;
        const std::optional<std::uint64_t> value = slot_size == 8U
            ? memory.read64(address)
            : std::optional<std::uint64_t> { memory.read32(address) };
        if (!value)
            return CallResult::BadAddress;
        request[index] = *value;
    }

    if (operation == initialize_compiled_profile) {
        // The compiled declaration carries a profile pointer and byte length
        // in ABI-sized slots. Validate the complete guest buffer without
        // allocating a host copy or installing a host policy. Like named
        // initialization below, this belongs to the existing non-enforcing
        // compatibility provider; it is not a compiled-policy interpreter.
        const auto profile_address = request[0];
        const auto profile_size = request[1];
        if (profile_size == 0U)
            return CallResult::InvalidArgument;
        if (profile_address == 0U || profile_address > UINT32_MAX ||
            profile_size > UINT32_MAX ||
            profile_size > (std::uint64_t { 1 } << 32U) - profile_address ||
            !memory.accessible(static_cast<std::uint32_t>(profile_address),
                static_cast<std::size_t>(profile_size), MemoryPermission::Read))
            return CallResult::BadAddress;
        return CallResult::Success;
    }

    if (operation == initialize_named_profile) {
        if (request[0] == 0U || request[0] > UINT32_MAX)
            return CallResult::BadAddress;
        const auto name = memory.read_c_string(
            static_cast<std::uint32_t>(request[0]), maximum_path_size);
        if (!name)
            return CallResult::BadAddress;
        if (name->empty())
            return CallResult::InvalidArgument;
        // Named-profile initialization uses the same non-enforcing guest
        // provider as checks below. No host sandbox policy is installed.
        return CallResult::Success;
    }

    if (operation == submit_policy_update) {
        const auto payload_address = request[0];
        const auto payload_size = request[1];
        // The last slot packs the identifier pointer in its low word and the
        // target user's ID in its high word.
        const auto identifier_address =
            static_cast<std::uint32_t>(request[2] & UINT32_MAX);
        if (payload_size == 0U || payload_size > maximum_policy_update_size)
            return CallResult::InvalidArgument;
        if (payload_address == 0U || payload_address > UINT32_MAX ||
            payload_size > (std::uint64_t { 1 } << 32U) - payload_address ||
            !memory.accessible(static_cast<std::uint32_t>(payload_address),
                static_cast<std::size_t>(payload_size), MemoryPermission::Read) ||
            identifier_address == 0U)
            return CallResult::BadAddress;
        const auto identifier = memory.read_c_string(
            identifier_address, maximum_path_size);
        if (!identifier)
            return CallResult::BadAddress;
        // The native serialized request is valid. This provider does not
        // install or enforce a host Sandbox policy.
        return identifier->empty() ? CallResult::InvalidArgument
                                   : CallResult::Success;
    }

    if (request[0] == 0U || request[0] > UINT32_MAX ||
        request[2] == 0U || request[2] > UINT32_MAX ||
        (request[3] == path_filter && request[4] > UINT32_MAX))
        return CallResult::BadAddress;
    const auto decision_address = static_cast<std::uint32_t>(request[0]);
    const auto operation_name_address = static_cast<std::uint32_t>(request[2]);
    const auto filter_kind = request[3];
    const auto filter_address = static_cast<std::uint32_t>(request[4]);
    if (!memory.read_c_string(operation_name_address, maximum_operation_size))
        return CallResult::BadAddress;
    if (filter_kind == path_filter &&
        !memory.read_c_string(filter_address, maximum_path_size)) {
        return CallResult::BadAddress;
    }

    // The compatibility kernel does not install or enforce a Sandbox MAC
    // policy. A check therefore has no policy denial to report. Returning
    // ENOSYS here makes libsandbox treat that absence as a denied operation.
    constexpr std::array<std::uint32_t, 2> allowed { 0U, 0U };
    if (!memory.copy_in(decision_address, std::as_bytes(std::span { allowed })))
        return CallResult::BadAddress;
    return CallResult::Success;
}

std::uint32_t check_arm64(AddressSpace64& memory, KernelSharedState& state,
    std::uint32_t caller, std::uint64_t argument)
{
    namespace error = darwin::error;
    constexpr std::size_t slot_size = sizeof(std::uint64_t);
    constexpr std::size_t darwin_path_max = 1024U;
    constexpr std::uint64_t check_flags_mask = 3U;
    // iOS 7 libsystem_sandbox supplies six 64-bit slots on ARM64:
    // verdict pointer, signed PID, operation name, filter, filter value, flags.
    std::array<std::byte, request_word_count * slot_size> raw;
    if (argument == 0U || !memory.copy_out(argument, raw))
        return error::bad_address;
    const auto slot = [&](std::size_t index) {
        std::uint64_t value = 0;
        for (std::size_t byte = 0; byte < slot_size; ++byte) {
            value |=
                std::to_integer<std::uint64_t>(raw[index * slot_size + byte])
                << (byte * 8U);
        }
        return value;
    };
    const auto verdict_address = slot(0);
    const auto raw_pid = slot(1);
    const auto operation_address = slot(2);
    const auto filter = slot(3);
    const auto path_address = slot(4);
    if (raw_pid == 0 || raw_pid > std::numeric_limits<std::int32_t>::max() ||
        (slot(5) & ~check_flags_mask) != 0U)
        return error::invalid_argument;
    if (filter != path_filter)
        return error::not_supported;
    const auto operation =
        memory.read_c_string(operation_address, maximum_operation_size);
    if (!operation)
        return memory.accessible(operation_address, maximum_operation_size,
                   MemoryPermission::Read)
                   ? error::name_too_long
                   : error::bad_address;
    if (operation->empty())
        return error::invalid_argument;
    if (*operation != "file-read-data")
        return error::not_supported;
    const auto path = memory.read_c_string(path_address, darwin_path_max);
    if (!path)
        return memory.accessible(
                   path_address, darwin_path_max, MemoryPermission::Read)
                   ? error::name_too_long
                   : error::bad_address;
    if (path->empty())
        return error::invalid_argument;

    const auto pid = static_cast<std::uint32_t>(raw_pid);
    {
        const std::lock_guard lock { state.mach_mutex };
        const auto subject = state.processes.find(pid);
        if (subject == state.processes.end() || subject->second.exited)
            return error::no_such_process;
        if (pid != caller)
            return error::operation_not_permitted;
    }

    // The guest record carries no evaluated exec-time Seatbelt label. Path
    // existence and unsigned entitlement data cannot establish permission.
    // A nonzero verdict fails closed in libsystem_sandbox even when callers
    // distinguish policy denial from an unsupported syscall.
    constexpr std::uint64_t denied = 1U;
    return memory.write64(verdict_address, denied) ? 0U : error::bad_address;
}

} // namespace ilemu::bsd::sandbox
