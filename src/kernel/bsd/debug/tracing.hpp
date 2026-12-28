/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "foundation/darwin_errno.hpp"

namespace ilemu::bsd::debug {

// Guest kdebug tracing is disabled. XNU reports EINVAL in this state.
inline constexpr auto trace_status = darwin::error::invalid_argument;

} // namespace ilemu::bsd::debug
