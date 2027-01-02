// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>

namespace ilemu {
class AddressSpace;
class AddressSpace64;
struct ProcessContext;

namespace kernel_bsd::uuid_policy {
inline constexpr std::uint32_t syscall_number = 452;

[[nodiscard]] std::uint32_t control(AddressSpace& memory,
    const ProcessContext& caller, std::uint32_t operation,
    std::uint32_t uuid_address, std::uint32_t uuid_length);
[[nodiscard]] std::uint32_t control(const AddressSpace64& memory,
    std::uint32_t effective_uid, std::uint32_t operation,
    std::uint64_t uuid_address, std::uint64_t uuid_length);
} // namespace kernel_bsd::uuid_policy
} // namespace ilemu
