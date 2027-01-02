// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <compare>
#include <cstdint>
#include <optional>
#include <string_view>

namespace ilemu {

// Validate a complete build code but retain only its numeric major generation.
// Release trains, revisions and beta suffixes never select compatibility.
struct DarwinBuildVersion {
    std::uint32_t generation;
    auto operator<=>(const DarwinBuildVersion&) const = default;
    [[nodiscard]] static std::optional<DarwinBuildVersion> parse(
        std::string_view build);
};

} // namespace ilemu
