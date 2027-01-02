// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "foundation/arm_cpu_model.hpp"

namespace ilemu {
class UserlandHleRegistry;
void register_unicode_search_hle(
    UserlandHleRegistry& registry, ArmArchitectureVersion architecture);
} // namespace ilemu
