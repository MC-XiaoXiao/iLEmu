// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "arm64_transfer.hpp"

namespace ilemu::vm_mig::arm64_region {

inline constexpr std::uint32_t identifier = 4816U;

inline std::optional<std::uint32_t> dispatch_locked(KernelSharedState& state,
    AddressSpace64& memory, const ProcessContext& process,
    KernelSharedState::MachMessage& request)
{
    using namespace darwin::mig_wire;
    using mach_support::read_little_word;
    namespace mach = darwin::mach;
    const auto error = [&](std::uint32_t status) {
        return mach_ipc::enqueue_kernel_reply_locked(
            state, request, identifier, std::array { 0U, 1U, status });
    };
    const auto bytes = std::span { request.bytes };
    if (bytes.size() != 48U ||
        (read_little_word(bytes, header_bits_offset) & message_complex_bit) != 0)
        return error(darwin::mig::bad_arguments);
    const auto task = state.task_port_pids.find(request.destination);
    const auto reply = request.reply_object
        ? state.mach_port_objects.lookup(*request.reply_object) : std::nullopt;
    if (request.destination_send_object != request.destination ||
        task == state.task_port_pids.end() || task->second != process.pid ||
        !reply || reply->receive_owner != process.pid)
        return error(mach::invalid_argument);

    constexpr std::uint32_t basic_64_flavor = 9U, basic_32_flavor = 10U;
    constexpr std::uint32_t basic_64_count = 9U, basic_32_count = 8U;
    const auto flavor = read_little_word(bytes, 40U);
    const auto count = flavor == basic_64_flavor ? basic_64_count
        : flavor == basic_32_flavor ? basic_32_count : 0U;
    if (count == 0U || read_little_word(bytes, 44U) < count)
        return error(mach::invalid_argument);
    const auto mapping = memory.user_mapping_at_or_after(
        arm64_transfer::wide_argument(bytes, 32U));
    if (!mapping)
        return error(mach::invalid_address);

    const auto low = [](std::uint64_t value) {
        return static_cast<std::uint32_t>(value);
    };
    const auto high = [](std::uint64_t value) {
        return static_cast<std::uint32_t>(value >> 32U);
    };
    const auto& region = mapping->region;
    const auto size = region.end - region.address;
    const std::array payload {
        1U, 0U, 0U, port_descriptor_metadata(disposition_move_send),
        0U, 1U, low(region.address), high(region.address),
        low(size), high(size), count,
        static_cast<std::uint32_t>(region.permissions),
        static_cast<std::uint32_t>(region.maximum_permissions),
        static_cast<std::uint32_t>(region.inheritance),
        static_cast<std::uint32_t>(mapping->shared), 0U,
        low(mapping->backing_offset),
        count == basic_64_count ? high(mapping->backing_offset) : 0U,
        0U, 0U
    };
    // XNU 2422 returns a null object-name descriptor for basic regions.
    return mach_ipc::enqueue_kernel_reply_locked(state, request, identifier,
        std::span { payload }.first(11U + count), {}, {}, true);
}

} // namespace ilemu::vm_mig::arm64_region
