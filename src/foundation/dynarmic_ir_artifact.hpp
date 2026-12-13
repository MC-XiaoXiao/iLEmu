// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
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
