/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "arm/instruction.hpp"
#include "execution/instruction_profile.hpp"
namespace ilemu::arm {
bool decode_floating_immediate(Instruction&, std::uint32_t, bool,
    execution::VfpRegisterProfile, execution::ArmInstructionProfile,
    execution::VfpInstructionProfile) noexcept;
}
