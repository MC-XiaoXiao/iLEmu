/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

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
