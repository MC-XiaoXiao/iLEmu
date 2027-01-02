// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "device_state/darwin_configuration.hpp"

namespace ilemu {

[[nodiscard]] const DarwinConfigurationEntry* darwin_configuration_for_build(
    DarwinBuildVersion build);

} // namespace ilemu
