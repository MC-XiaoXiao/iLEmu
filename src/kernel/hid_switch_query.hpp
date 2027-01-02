// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>

namespace ilemu {
class UserlandHleRegistry;
void register_hid_switch_queries(UserlandHleRegistry& registry,
    std::function<bool()> ringer_switch_active);
} // namespace ilemu
