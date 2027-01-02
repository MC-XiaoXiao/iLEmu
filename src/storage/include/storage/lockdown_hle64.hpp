// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "device_state/lockdown_state.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace ilemu {
class DyldSharedCache;
class UserlandHleRegistry64;
class UserlandHleCall64;
enum class PublicStateReadSource { ConfiguredModel, OriginalFunction };
using PublicStateReadObserver = std::function<void(const UserlandHleCall64&,
    PublicStateReadSource, std::string_view property)>;

struct LockdownPublicFunctions64 {
    std::uint64_t copy_value { };
    std::uint64_t copy_activation_state { };
    std::uint64_t copy_brick_state { };
    std::uint64_t activation_key { };
    std::uint64_t brick_key { };
    std::uint64_t create_string { };
    std::uint64_t equal { };
    std::uint64_t boolean_false { };
    std::uint64_t boolean_true { };
};

[[nodiscard]] std::optional<LockdownPublicFunctions64>
resolve_lockdown_public_functions64(const DyldSharedCache& cache);

// Same public read boundary as register_lockdown_hle. Preserve registers
// nothing; unrelated queries execute the original function and stock daemon.
void register_lockdown_hle64(UserlandHleRegistry64& registry,
    std::shared_ptr<const LockdownPublicModel> model,
    LockdownPublicFunctions64 functions, std::uint64_t slide = 0,
    PublicStateReadObserver observer = { });
} // namespace ilemu
