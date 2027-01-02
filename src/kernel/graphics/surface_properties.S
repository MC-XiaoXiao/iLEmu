/* SPDX-License-Identifier: GPL-3.0-or-later */
.syntax unified
.arch armv6
.arm
.text
.p2align 2

/* r0 = dictionary, r1 = CFDictionaryGetValue, r2 = CFNumberGetValue,
 * r3 = count. Each stacked key becomes its signed 32-bit value, or zero
 * if absent or inexact. Keep the stack aligned across both interworking calls.
 */
    push {r4-r8, lr}
    add r4, sp, #24
    add r5, r4, r3, lsl #2
    mov r6, r0
    mov r7, r1
    mov r8, r2
.Lnext:
    cmp r4, r5
    beq .Lraw
    ldr r1, [r4]
    cmp r1, #0
    beq .Lzero
    mov r0, r6
    blx r7
    cmp r0, #0
    beq .Lzero
    mov r1, #0
    str r1, [r4]
    mov r1, #3                  /* kCFNumberSInt32Type */
    mov r2, r4
    blx r8
    cmp r0, #0
    bne .Ladvance
.Lzero:
    mov r0, #0
    str r0, [r4]
.Ladvance:
    add r4, r4, #4
    b .Lnext

/* The final two slots are raw CFBoolean and CFArray pointers. */
.Lraw:
    add r5, r5, #8
.Lpointer:
    ldr r1, [r4]
    cmp r1, #0
    moveq r0, #0
    movne r0, r6
    blxne r7
    str r0, [r4], #4
    cmp r4, r5
    blo .Lpointer
    pop {r4-r8, pc}
