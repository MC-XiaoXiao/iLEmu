/* SPDX-License-Identifier: GPL-3.0-or-later */
.syntax unified
.arch armv6
.arm
.text
.p2align 2

/* r0 = append, r1 = release, r2 = number of children (at least one).
 * The incoming stack holds a hand followed by its children, each with
 * twelve stack words, four register words and a BLX target. Only the
 * guest consumes these addresses. The caller owns all argument records.
 */
    push {r4-r8, r10, r11, lr}
    add r4, sp, #32
    mov r5, r0
    mov r6, r1
    mov r8, r2
    mov r10, #0
    sub sp, sp, #48
.Lcreate:
    mov ip, sp
    .rept 3
    ldmia r4!, {r0-r3}
    stmia ip!, {r0-r3}
    .endr
    ldmia r4!, {r0-r3, ip}
    blx ip
    cmp r0, #0
    beq .Lfailed
    cmp r10, #0
    moveq r10, r0
    beq .Lcreate

    mov r11, r0
    mov r0, r10
    mov r1, r11
    mov r2, #0
    blx r5
    mov r0, r11
    blx r6
    subs r8, r8, #1
    bne .Lcreate
    mov r0, r10
    b .Ldone
.Lfailed:
    /* The hand owns all previously appended children. */
    cmp r10, #0
    movne r0, r10
    blxne r6
    mov r0, #0
.Ldone:
    add sp, sp, #48
    pop {r4-r8, r10, r11, pc}
