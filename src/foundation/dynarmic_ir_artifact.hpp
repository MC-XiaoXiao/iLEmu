// SPDX-License-Identifier: GPL-3.0-or-later
//
// Declare internal Dynarmic IR artifact helpers shared by the
// serialization implementation.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include <dynarmic/ir/basic_block.h>

namespace ilemu {

[[nodiscard]] std::optional<std::vector<std::byte>> serialize_dynarmic_ir(
    const Dynarmic::IR::Block& block);

[[nodiscard]] std::optional<Dynarmic::IR::Block> deserialize_dynarmic_ir(
    std::span<const std::byte> bytes);

} // namespace ilemu
