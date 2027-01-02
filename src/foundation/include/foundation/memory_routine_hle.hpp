// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "foundation/arm_cpu_model.hpp"

namespace ilemu {
class UserlandHleRegistry;
class UserlandHleCall;
struct FirmwareRoutine;

// The legacy fill ABI also supports private demand-zero and COW destinations.
void accelerate_legacy_memset(UserlandHleCall& call, const FirmwareRoutine& fingerprint);
void register_memory_routine_hle(
    UserlandHleRegistry& registry, ArmArchitectureVersion architecture);
} // namespace ilemu
