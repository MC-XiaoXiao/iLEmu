// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <functional>
#include <memory>
#include "foundation/arm_cpu_model.hpp"
namespace ilemu {
class DyldSharedCache;
class UserlandHleRegistry;
void register_dyld_cache_lookup_hle(UserlandHleRegistry& registry,
    ArmArchitectureVersion architecture,
    std::function<std::shared_ptr<const DyldSharedCache>()> cache);
} // namespace ilemu
