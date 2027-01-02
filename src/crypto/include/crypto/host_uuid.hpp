// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

namespace ilemu {

// A fresh canonical UUID from the host platform's UUID implementation.
[[nodiscard]] std::string make_host_uuid();

} // namespace ilemu
