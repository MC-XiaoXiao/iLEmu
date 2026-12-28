// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "arm64_transfer.hpp"
#include "foundation/output.hpp"

namespace ilemu::vm_mig::arm64_remap {

inline constexpr std::uint32_t identifier = 4813;

inline std::optional<std::uint32_t> dispatch_locked(KernelSharedState& state,
    KernelSharedState::MachMessage& request, Output& output)
{
    using namespace darwin::mig_wire;
    using arm64_transfer::wide_argument;
    using mach_support::read_little_word;
    namespace mach = darwin::mach;
    using Transfer = KernelSharedState::MachMessage::PortTransfer;

    const auto fail = [&](std::uint32_t result) {
        return mach_ipc::enqueue_kernel_reply_locked(
            state, request, identifier, std::array { 0U, 1U, result });
    };
    const auto bytes = std::span<const std::byte>(request.bytes);
    if (bytes.size() != 92U || (read_little_word(bytes, 0U) & message_complex_bit) == 0 ||
        read_little_word(bytes, 24U) != 1U ||
        read_little_word(bytes, 36U) != port_descriptor_metadata(disposition_copy_send))
        return fail(darwin::mig::bad_arguments);

    const auto input = std::ranges::find(request.port_transfers,
        complex_descriptor_base, &Transfer::descriptor_offset);
    if (input == request.port_transfers.end() || input->array_index ||
        input->right != xnu::ipc::Right::Send)
        return fail(mach::invalid_argument);
    auto* source = arm64_transfer::task_memory_for_object_locked(state, input->object);
    auto* target = arm64_transfer::target_memory_locked(state, request);
    if (!source || !target)
        return fail(mach::invalid_argument);

    constexpr auto hardware_page_mask = AddressSpace64::page_size - 1U;
    constexpr auto user_page_mask = AddressSpace64::user_page_size - 1U;
    constexpr std::uint32_t return_data_address = 0x10'0000U;
    constexpr auto user_flags = mach::vm_flags_anywhere | mach::vm_flags_overwrite |
        return_data_address;
    const auto target_base = wide_argument(bytes, 48U) & ~user_page_mask;
    const auto requested_size = wide_argument(bytes, 56U);
    const auto align_mask = wide_argument(bytes, 64U);
    const auto flags = read_little_word(bytes, 72U);
    const auto address = wide_argument(bytes, 76U);
    const auto copy = read_little_word(bytes, 84U) != 0;
    const auto inheritance = read_little_word(bytes, 88U);
    const auto source_base = address & ~hardware_page_mask;
    const auto data_offset = (flags & return_data_address) != 0
        ? address - source_base : 0;
    if (requested_size == 0 ||
        requested_size > UINT64_MAX - data_offset - hardware_page_mask ||
        align_mask == UINT64_MAX || (align_mask & (align_mask + 1U)) != 0 ||
        (flags & ~user_flags) != 0 || inheritance > 2U)
        return fail(mach::invalid_argument);
    const auto length =
        (requested_size + data_offset + hardware_page_mask) & ~hardware_page_mask;
    if (length > UINT64_MAX - source_base)
        return fail(mach::invalid_address);
    if (length > mach_support::maximum_ool_payload)
        return fail(mach::resource_shortage);

    const auto anywhere = (flags & mach::vm_flags_anywhere) != 0;
    const auto alignment = std::max(AddressSpace64::user_page_size, align_mask + 1U);
    if (!anywhere) {
        if (target_base == 0 || target_base >= AddressSpace64::user_address_end ||
            length > AddressSpace64::user_address_end - target_base)
            return fail(mach::invalid_address);
        if ((target_base & align_mask) != 0)
            return fail(mach::no_space);
    }
    const auto mode = (flags & mach::vm_flags_overwrite) != 0
        ? AddressSpace64::MappingMode::Replace : AddressSpace64::MappingMode::Exclusive;

    std::uint32_t current = 7;
    std::uint32_t maximum = 7;
    std::optional<std::uint64_t> mapped;
    try {
        std::vector<AddressSpace64::MappingRegion> regions;
        const auto source_end = source_base + length;
        for (auto cursor = source_base; cursor < source_end;) {
            auto region = source->region_at_or_after(cursor);
            if (!region || region->address > cursor)
                return fail(mach::invalid_address);
            const auto end = std::min(region->end, source_end);
            if (has_permission(region->permissions, MemoryPermission::Execute) &&
                arm64_transfer::requires_verified_execution_locked(state, request, *target) &&
                !source->verified_code(cursor, end - cursor))
                return fail(2U); // KERN_PROTECTION_FAILURE
            current &= static_cast<std::uint32_t>(region->permissions);
            maximum &= static_cast<std::uint32_t>(region->maximum_permissions);
            region->address = cursor - source_base;
            cursor = end;
            region->end = cursor - source_base;
            region->inheritance = static_cast<VmInheritance>(inheritance);
            regions.push_back(std::move(*region));
        }
        const auto pages = source->share_pages(source_base, length);
        if (!pages)
            return fail(mach::invalid_address);
        mapped = target->map_page_backings(target_base, *pages, regions, alignment,
            anywhere ? std::nullopt : std::optional { mode }, copy);
    } catch (const std::bad_alloc&) {
        return fail(mach::resource_shortage);
    }
    if (!mapped)
        return fail(mach::no_space);
    const auto result_address = *mapped + data_offset;
    output.line("[vm] arm64 remap pid=" + std::to_string(request.sender_pid) +
        " source=" + std::to_string(address) +
        " target=" + std::to_string(result_address) +
        " size=" + std::to_string(requested_size) +
        " copy=" + std::to_string(copy));
    return mach_ipc::enqueue_kernel_reply_locked(state, request, identifier,
        std::array { 0U, 1U, mach::success, static_cast<std::uint32_t>(result_address),
            static_cast<std::uint32_t>(result_address >> 32U), current, maximum });
}
} // namespace ilemu::vm_mig::arm64_remap
