/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

// Used with guest TLS installed. A single 4 KiB memcpy_inline expands to
// hundreds of instructions at each call site on ARMv7. Keep the NEON copy
// in a small loop and allow unaligned wire payloads in either direction.
static inline void copy_page_bytes(uint8_t *destination, const uint8_t *source)
{
    _Static_assert(ILEMU_A32_PAGE_SIZE % 128 == 0, "whole page copy");
#pragma clang loop unroll(disable)
    for (unsigned i = 0; i < ILEMU_A32_PAGE_SIZE; i += 128)
        __builtin_memcpy_inline(destination + i, source + i, 128);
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
