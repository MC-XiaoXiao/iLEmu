/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Millisecond watchdog requests are rounded up by the host. Keep at least
// half a millisecond even for the shortest slice, and never slide the
// original absolute expiry forward on successive same-slot handoffs.
static inline bool reuse_watchdog(uint64_t armed, uint64_t now, uint64_t requested)
{
    return armed > now && armed >= requested - 500000U && armed <= requested + 500000U;
}
