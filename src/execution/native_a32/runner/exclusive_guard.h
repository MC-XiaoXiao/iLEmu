/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

static inline bool ilemu_a32_arm_store_exclusive(uint32_t opcode)
{
    return (opcode >> 28) != 0xf &&
        (opcode & UINT32_C(0x0f900ff0)) == UINT32_C(0x01800f90);
}
