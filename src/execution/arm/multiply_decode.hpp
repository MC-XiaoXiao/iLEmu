/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "arm/instruction.hpp"
#include "execution/instruction_profile.hpp"
namespace ilemu::arm {
bool decode_multiply(Instruction&, std::uint32_t, bool thumb,
    execution::ArmInstructionProfile, bool in_it_block = false) noexcept;
}
