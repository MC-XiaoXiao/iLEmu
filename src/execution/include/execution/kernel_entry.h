/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <stdint.h>

enum IlemuTimeofdayMode {
    ILEMU_TIMEOFDAY_HOST = 0,
    ILEMU_TIMEOFDAY_REGISTERS = 1,
    ILEMU_TIMEOFDAY_COPYOUT = 2,
};

/* The per-thread has_signal_mask wire word was originally a boolean.
 * Advertise extensions only with bit zero set, so old runners still see
 * exactly the same permission. Older hosts send only zero or one. */
enum IlemuThreadEntryFlags {
    ILEMU_THREAD_SIGNAL_MASK = 1U,
    ILEMU_THREAD_CANCEL_QUERY = 2U,
    ILEMU_THREAD_RW_DOWNGRADE_STUB = 4U,
    ILEMU_THREAD_RW_UPGRADE_STUB = 8U,
};

/* Immutable for one execution window. No pointers, handles or authority to
 * mutate a task. A worker can use this entry without acquiring a VM lock or
 * calling out to a device. Every other trap returns to the owning kernel. */
typedef struct {
    uint32_t pid, uid, euid, gid, egid;
    uint32_t register_timeofday; /* IlemuTimeofdayMode */
    uint64_t boot_host_ns;
    uint64_t wall_offset_ns;
    uint32_t thread_self_id, signal_mask;
    uint32_t has_signal_mask, kdebug_disabled;
} IlemuKernelView;

static inline int ilemu_kernel_identity(const IlemuKernelView *view, uint32_t number,
                                       uint32_t *value)
{
    switch (number) {
    case 20: *value = view->pid; break;
    case 24: *value = view->uid; break;
    case 25: *value = view->euid; break;
    case 43: *value = view->egid; break;
    case 47: *value = view->gid; break;
    case 327: *value = 0; break; /* issetugid */
    default: return 0;
    }
    return 1;
}
