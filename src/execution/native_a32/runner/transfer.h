/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <arm_neon.h>

// Both ends can be unaligned wire data. Each pair of NEON loads/stores
// moves a cache line, with no libc call even for a multi-page repair.
static __attribute__((noinline)) void copy_page_bytes(uint8_t *destination, const uint8_t *source, size_t size)
{
    _Static_assert(ILEMU_A32_PAGE_SIZE % 64 == 0, "whole page copy");
#pragma clang loop unroll(disable)
    do {
        const uint8x16x2_t first = vld1q_u8_x2(source);
        const uint8x16x2_t second = vld1q_u8_x2(source + 32);
        vst1q_u8_x2(destination, first);
        vst1q_u8_x2(destination + 32, second);
        source += 64;
        destination += 64;
        size -= 64;
    } while (size);
}

// The non-match skips exactly three REQUIRE_WORD sequences and ACCEPT.
#define TRANSFER_DISCARD_FILTER \
    MATCH(__NR_madvise, 0, 10), \
    REQUIRE_WORD(args[0], (uint32_t)(uintptr_t)transfer), \
    REQUIRE_WORD(args[1], sizeof(transfer)), \
    REQUIRE_WORD(args[2], MADV_DONTNEED), \
    ACCEPT

// Only the current command owner uses the scratch buffer.
static void discard_transfer(void)
{
    if (!transfer_dirty)
        return;
    if (CALL(__NR_madvise, transfer, sizeof(transfer), MADV_DONTNEED) < 0)
        memset(transfer, 0, sizeof(transfer));
    transfer_dirty = false;
}
