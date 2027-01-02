/* SPDX-License-Identifier: GPL-3.0-or-later */
.syntax unified
.arch armv6
.arm
.text
.p2align 2

/* The caller passes the sensor constructor's first four arguments in
 * registers, and the four firmware entry points on the stack. Keep both
 * objects alive across delivery. r0/r1 describe the borrowed bytes and
 * r2/r3 transfer the retained data and event to the ordinary release path.
 */
    push {r4-r6, lr}
    sub sp, sp, #8
    mov ip, #0
    str ip, [sp]
    ldr ip, [sp, #24]
    blx ip
    movs r4, r0
    moveq r5, #0
    beq .Lempty

    mov r0, #0
    mov r1, r4
    mov r2, #0
    ldr ip, [sp, #28]
    blx ip
    movs r5, r0
    beq .Lempty

    ldr ip, [sp, #32]
    blx ip
    mov r6, r0
    mov r0, r5
    ldr ip, [sp, #36]
    blx ip
    mov r1, r6
    b .Ldone
.Lempty:
    mov r0, #0
    mov r1, #0
.Ldone:
    mov r2, r5
    mov r3, r4
    add sp, sp, #8
    pop {r4-r6, pc}
