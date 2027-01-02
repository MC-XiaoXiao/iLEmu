// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string>

namespace ilemu {
// Committed host text, independent of window systems and guest input methods.
struct TextInput {
    std::string utf8;
};
} // namespace ilemu
