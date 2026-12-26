/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "../../include/execution/kernel_entry.h"
#include <stdbool.h>

/* A grouped RUN shares the view. Only task-wide values are valid there.
 * Copyout must never fault, promote a page or start a new write journal. */
static inline bool ilemu_thread_trap(const IlemuKernelView *view, uint32_t number,
    bool grouped, uint32_t input, uint32_t output, bool (*writable)(uint32_t),
    uint32_t *value)
{
    if (number == 180U && view->kdebug_disabled) {
        *value = 22U;
        return true;
    }
    if (grouped)
        return false;
    if (number == 372U && view->thread_self_id) {
        *value = view->thread_self_id;
        return true;
    }
    if ((number != 48U && number != 329U) || !view->has_signal_mask || input ||
        (output && !writable(output)))
        return false;
    if (output)
        *(volatile uint32_t *)(uintptr_t)output = view->signal_mask;
    *value = 0;
    return true;
}
