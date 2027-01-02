/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "arm/instruction.hpp"

namespace ilemu::arm {
bool decode_simd_transfer(Instruction&, std::uint32_t, bool thumb) noexcept;
}
