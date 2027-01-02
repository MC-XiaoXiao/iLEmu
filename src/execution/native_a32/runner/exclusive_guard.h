/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <stdbool.h>
#include <stdint.h>

static inline bool ilemu_a32_arm_store_exclusive(uint32_t opcode)
{
    return (opcode >> 28) != 0xf &&
        (opcode & UINT32_C(0x0f900ff0)) == UINT32_C(0x01800f90);
}

// Halfwords in fetch order. STREX has an imm8 offset, while STREXB/H/D
// encode the status register in the low nibble of the second halfword.
static inline bool ilemu_a32_thumb_store_exclusive(uint16_t first, uint16_t second)
{
    if ((first & 0xfff0U) == 0xe840U)
        return true;
    return (first & 0xfff0U) == 0xe8c0U &&
        ((second & 0x0fe0U) == 0x0f40U || (second & 0x00f0U) == 0x0070U);
}
