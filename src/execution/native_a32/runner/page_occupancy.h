/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

// Repairs can run with guest TLS. Use native words so even -Oz can
// shift the chunk bit without calling an ARM EABI helper.
static uint32_t page_l2[sizeof(pages) / (64 * 32)];

static void update_occupancy(size_t first, size_t count, bool mapped)
{
    for (size_t chunk = first / 64; chunk * 64 < first + count; ++chunk) {
        const uint32_t bit = 1U << (chunk % 32);
        uint32_t *word = &page_l2[chunk / 32];
        if (mapped) {
            // Adjacent mappings usually occupy an already recorded chunk.
            // Mapping changes are serialized. Page flags publish the data.
            if (!(__atomic_load_n(word, __ATOMIC_RELAXED) & bit))
                __atomic_fetch_or(word, bit, __ATOMIC_RELEASE);
            continue;
        }
        // Only boundary chunks can still have a neighbouring mapping.
        size_t i = chunk * 64;
        const size_t end = i + 64;
        if (i < first || end > first + count) {
            // A permission update cannot change GUEST_MAPPED. This scan
            // consumes no page contents, so it needs no barrier per byte.
            while (i < end && !(__atomic_load_n(&pages[i], __ATOMIC_RELAXED) & GUEST_MAPPED))
                ++i;
            if (i != end)
                continue;
        }
        __atomic_fetch_and(word, ~bit, __ATOMIC_RELEASE);
    }
}

static size_t next_mapped_page(size_t index)
{
    while (index < sizeof(pages)) {
        const size_t chunk = index / 64;
        const uint32_t remaining = __atomic_load_n(&page_l2[chunk / 32], __ATOMIC_ACQUIRE) >> (chunk % 32);
        if (!remaining) {
            index = (chunk / 32 + 1) * (32 * 64);
            continue;
        }
        if (!(remaining & 1)) {
            index = (chunk + __builtin_ctz(remaining)) * 64;
            continue;
        }
        if (!(__atomic_load_n(&pages[index], __ATOMIC_ACQUIRE) & GUEST_MAPPED)) {
            ++index;
            continue;
        }
        return index;
    }
    return sizeof(pages);
}
