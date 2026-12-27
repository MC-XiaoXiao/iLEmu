/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "../protocol.h"
#include <stdbool.h>

// Register calls snapshot their arguments before returning to the guest.
// Keep multi-destination clock writes behind replay of that journal.
static inline bool ilemu_thread_entry_ordered(const IlemuKernelView *view,
    uint32_t number, unsigned pending_register_calls)
{
    return !pending_register_calls || number != 116U ||
        view->register_timeofday != ILEMU_TIMEOFDAY_COPYOUT;
}

/* Every carrier uses its own request, including single-thread runs.
 * Copyout must never fault, promote a page or start a new write journal. */
static inline bool ilemu_thread_trap(const IlemuKernelView *view,
    const IlemuA32ThreadView *thread, uint32_t number,
    uint32_t input, uint32_t output, bool (*writable)(uint32_t),
    uint32_t *value)
{
    if (number == 286U) {
        *value = 3U; // ESRCH, no temporary credentials
        return true;
    }
    if (number == 180U && view->kdebug_disabled) {
        *value = 22U;
        return true;
    }
    if (number == 372U && thread->thread_self_id) {
        *value = thread->thread_self_id;
        return true;
    }
    if ((number != 48U && number != 329U) || !thread->has_signal_mask || input ||
        (output && !writable(output)))
        return false;
    if (output)
        *(volatile uint32_t *)(uintptr_t)output = thread->signal_mask;
    *value = 0;
    return true;
}

static inline void write_clock_pair(uint32_t address, uint32_t low, uint32_t high)
{
    if (address) {
        volatile uint32_t *out = (volatile uint32_t *)(uintptr_t)address;
        out[0] = low;
        out[1] = high;
    }
}

static inline bool ilemu_timeofday_copyout(uint32_t tv, uint32_t tz, uint32_t mach,
    uint64_t wall, uint64_t now, bool (*writable)(uint32_t))
{
    if (!writable(tv) || !writable(tz) || !writable(mach))
        return false;
    write_clock_pair(tv, (uint32_t)(wall / 1000000000U),
        (uint32_t)(wall % 1000000000U) / 1000U);
    write_clock_pair(tz, 0, 0);
    write_clock_pair(mach, (uint32_t)now, (uint32_t)(now >> 32));
    return true;
}
