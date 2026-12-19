/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

/* Immutable for one execution window. No pointers, handles or authority to
 * mutate a task. A worker can use this entry without acquiring a VM lock or
 * calling out to a device. Every other trap returns to the owning kernel. */
typedef struct {
    uint32_t pid, uid, euid, gid, egid;
    uint32_t register_timeofday;
    uint64_t boot_host_ns;
    uint64_t wall_offset_ns;
} IlemuKernelView;

/* A port operation with only scalar arguments and one register result.
 * The host resolves every name in the live namespace of the admitted task. */
typedef struct {
    uint32_t trap, task, member, set;
} IlemuPortCall;

static inline int ilemu_port_call(uint32_t trap)
{
    return trap == 20 || trap == 22 || trap == 23 || trap == 26 || trap == 28 || trap == 29;
}

/* These traps can wait for the owning VM to join before any IPC effect.
 * This says nothing about permission to execute the operation locally. */
static inline int ilemu_parkable_mach_trap(uint32_t trap)
{
    return (trap >= 31 && trap <= 39) || trap == 27 || ilemu_port_call(trap);
}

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
