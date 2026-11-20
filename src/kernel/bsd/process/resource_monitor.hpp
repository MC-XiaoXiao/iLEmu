// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "network/darwin_version_route.hpp"
#include <cstdint>

namespace ilemu {
class AddressSpace;
class AddressSpace64;
struct KernelSharedState;
struct ProcessContext;
namespace kernel_bsd::resource_monitor {
inline constexpr std::uint32_t syscall_number = 446;

// Earlier supported syscall tables reserve slot 373 as nosys.
inline constexpr DarwinAbiRoute ledger_route { DarwinAbiDomain::BsdSyscall,
    373U, DarwinAbiCompatibility::VersionSensitive, DarwinGeneration::Ios6,
    DarwinGeneration::Ios10 };

// Report native missing-ledger errors until guest accounting is available.
std::uint32_t query_ledger(AddressSpace& memory, KernelSharedState& state,
    std::uint32_t command, std::uint32_t argument1,
    std::uint32_t argument2, std::uint32_t argument3);
std::uint32_t query_ledger(AddressSpace64& memory, KernelSharedState& state,
    std::uint32_t caller, std::uint32_t command, std::uint64_t argument1,
    std::uint64_t argument2, std::uint64_t argument3);

// Returns a Darwin errno (zero on success). Resource accounting is guest
// state; host process limits must never be consulted or modified here.
std::uint32_t control(AddressSpace& memory, KernelSharedState& state,
    const ProcessContext& caller, std::uint32_t pid, std::uint32_t flavor,
    std::uint32_t argument);
std::uint32_t control(AddressSpace64& memory, KernelSharedState& state,
    const ProcessContext& caller, std::uint32_t pid, std::uint32_t flavor,
    std::uint64_t argument);
}
} // namespace ilemu
