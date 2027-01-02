/* SPDX-License-Identifier: GPL-3.0-or-later */
.syntax unified
.arch armv6
.arm
.text
.p2align 2

/* The legacy constructor consumes (allocator, timeLo, timeHi, x) in r0-r3
 * and (y, z, options) on the stack. Dispatch only a non-null event, then
 * balance its create reference. All calls use the firmware's BLX targets.
 */
    push {r4-r8, lr}
    sub sp, sp, #16
    add ip, sp, #40
    ldmia ip!, {r4-r6}
    stmia sp, {r4-r6}
    ldmia ip, {r4-r8}
    blx r4
    movs r4, r0
    beq .Ldone
    mov r0, r7
    cmp r8, #0
    moveq r1, r4
    movne r1, #0
    movne r2, #0
    movne r3, r4
    blx r5
    mov r0, r4
    blx r6
    mov r0, #1
.Ldone:
    add sp, sp, #16
    pop {r4-r8, pc}
