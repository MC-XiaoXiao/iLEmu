/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>

static inline bool ilemu_arm_condition_passed(uint32_t condition, uint32_t cpsr)
{
    const bool n = (cpsr & (UINT32_C(1) << 31)) != 0;
    const bool z = (cpsr & (UINT32_C(1) << 30)) != 0;
    const bool c = (cpsr & (UINT32_C(1) << 29)) != 0;
    const bool v = (cpsr & (UINT32_C(1) << 28)) != 0;
    switch (condition) {
    case 0: return z;
    case 1: return !z;
    case 2: return c;
    case 3: return !c;
    case 4: return n;
    case 5: return !n;
    case 6: return v;
    case 7: return !v;
    case 8: return c && !z;
    case 9: return !c || z;
    case 10: return n == v;
    case 11: return n != v;
    case 12: return !z && n == v;
    case 13: return z || n != v;
    case 14: return true;
    default: return false;
    }
}
