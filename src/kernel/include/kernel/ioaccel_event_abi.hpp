// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <string_view>

namespace ilemu {
class MachOImage;

// IOAccelDevice resolves this predicate from its own firmware image. Both
// contracts consume the device's queue mapping; newer firmware tests a fixed
// array of events instead of the legacy basic event representation.
struct IOAccelEventAbi {
    std::string_view predicate { "IOAccelDeviceTestEventBasic" };

    [[nodiscard]] static std::optional<IOAccelEventAbi> detect(
        const MachOImage& image);
};
} // namespace ilemu
