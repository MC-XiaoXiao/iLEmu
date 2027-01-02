// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ilemu {
class MachOImage;
enum class KeyboardWireProfile {
    Unavailable,
    ScalarCompact,
    ScalarExtended,
    Utf16Extended,
    Utf16ExtendedFlagsAt158
};
// Encodes committed text for the firmware's GraphicsServices key events.
// Window-system composition belongs to the host; UIKit owns text editing.
class GraphicsServicesKeyboard {
public:
    using Payload = std::vector<std::byte>;
    [[nodiscard]] static std::optional<std::vector<Payload>> encode(
        std::string_view utf8, KeyboardWireProfile profile);
    [[nodiscard]] static KeyboardWireProfile detect(const MachOImage& image);
};
} // namespace ilemu
