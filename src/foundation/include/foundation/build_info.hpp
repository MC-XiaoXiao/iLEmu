// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string_view>

namespace ilemu {

struct BuildInfo {
    std::string_view version;
    std::string_view timestamp;
    std::string_view user;

    [[nodiscard]] static const BuildInfo& current();
};

} // namespace ilemu
