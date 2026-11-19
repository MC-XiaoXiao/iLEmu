// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "kernel/darwin_proc_info_abi.hpp"
#include "kernel/darwin_sysctl.hpp"
#include "kernel/kernel_shared_state.hpp"

#include <span>

namespace ilemu::kernel_bsd::process_information {

struct DirtyControlResult {
    std::uint32_t result;
    std::uint32_t error;
};

[[nodiscard]] DirtyControlResult dirty_control(KernelSharedState& state,
    const ProcessContext& caller, std::int32_t target_pid, std::uint32_t flavor,
    std::uint32_t flags);

void encode_short_bsd_info(
    std::span<std::byte, darwin::proc_info::short_bsd_info_size> output,
    std::uint32_t pid, const KernelSharedState::ProcessRecord& record,
    std::uint32_t extra_flags = 0);
void encode_bsd_info(
    std::span<std::byte, darwin::proc_info::bsd_info_size> output,
    std::uint32_t pid, const KernelSharedState::ProcessRecord& record,
    std::uint32_t extra_flags = 0, std::uint32_t terminal_group = UINT32_MAX);
void encode_unique_identifier(
    std::span<std::byte, darwin::proc_info::unique_identifier_info_size> output,
    const KernelSharedState::ProcessRecord& record);
void encode_kinfo_proc64(
    std::span<std::byte, darwin::sysctl::arm64_kernel_process_info_size> output,
    std::uint32_t pid, const KernelSharedState::ProcessRecord& record,
    std::uint64_t user_stack);

} // namespace ilemu::kernel_bsd::process_information
