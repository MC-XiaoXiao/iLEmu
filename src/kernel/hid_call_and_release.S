/* SPDX-License-Identifier: GPL-3.0-or-later */
.syntax unified
.arch armv6
.arm
.text
.p2align 2

/* r0-r3 hold the final firmware call's arguments. Preserve the retained
 * event while the callback (or report release) runs, then release it.
 * The stack supplies the call target, CFRelease and the event pointer.
 */
    push {r4-r6, lr}
    add ip, sp, #16
    ldmia ip, {r4-r6}
    blx r4
    mov r0, r6
    blx r5
    pop {r4-r6, pc}
