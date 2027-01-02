// SPDX-License-Identifier: GPL-3.0-or-later
//
// Adapt legacy AppSupport database entry points while retaining
// firmware-owned behavior.

#pragma once

namespace ilemu {

class UserlandHleRegistry;

// Narrow compatibility boundary for legacy AppSupport database entry points.
void register_app_support_hle(UserlandHleRegistry& registry);

} // namespace ilemu
