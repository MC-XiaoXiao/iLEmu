// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Freestanding ARM32 syscall regression. Use a disposable writable rootfs.
// Build with GET_CMD=62/SET_CMD=63 for early iOS 4, or 63/64 for iOS 4.3+.
// Prints PASS and exits 0, or prints FAIL and exits with the failing step.

#ifndef GET_CMD
#define GET_CMD 62
#endif
#ifndef SET_CMD
#define SET_CMD 63
#endif

.syntax unified
.arm
.globl _start
_start:
    adr r0, path
    mov r12, #10
    svc #0x80
    mov r10, #1
    adr r0, path
    movw r1, #0x602
    movw r2, #0600
    mov r12, #5
    svc #0x80
    bcs fail
    mov r8, r0
    mov r10, #2
    mov r1, #GET_CMD
    mov r2, #2
    mov r12, #92
    svc #0x80
    bcs fail
    cmp r0, #0
    bne fail
    mov r10, #3
    mov r0, r8
    mov r1, #SET_CMD
    mov r2, #4
    mov r12, #92
    svc #0x80
    bcs fail
    mov r10, #4
    mov r0, r8
    mov r1, #GET_CMD
    mov r2, #2
    mov r12, #92
    svc #0x80
    bcs fail
    cmp r0, #4
    bne fail
    mov r10, #5
    mov r0, r8
    adr r1, payload
    mov r2, #8
    mov r12, #4
    svc #0x80
    bcs fail
    cmp r0, #8
    bne fail
    mov r10, #6
    mov r0, r8
    mov r12, #6
    svc #0x80
    bcs fail
    adr r0, path
    mov r1, #0
    mov r12, #5
    svc #0x80
    bcs fail
    mov r8, r0
    mov r10, #7
    mov r1, #GET_CMD
    mov r2, #2
    mov r12, #92
    svc #0x80
    bcs fail
    cmp r0, #4
    bne fail
    mov r10, #8
    mov r0, r8
    mov r1, #SET_CMD
    mov r2, #7
    mov r12, #92
    svc #0x80
    bcc fail
    cmp r0, #22
    bne fail
    mov r10, #9
    mov r0, r8
    mov r1, #GET_CMD
    mov r2, #2
    mov r12, #92
    svc #0x80
    bcs fail
    cmp r0, #4
    bne fail
    mov r10, #10
    mov r0, #0
    mov r1, #8
    mov r2, #1
    mov r3, #1
    mov r4, r8
    mov r5, #0
    mov r6, #0
    mov r12, #197
    svc #0x80
    bcs fail
    ldr r1, [r0]
    movw r2, #0x5250
    movt r2, #0x504f
    cmp r1, r2
    bne fail
    mov r10, #11
    mov r0, r8
#if GET_CMD == 62
    mov r1, #64
#else
    mov r1, #62
#endif
    mov r2, #0
    mov r12, #92
    svc #0x80
    bcc fail
    cmp r0, #22
    bne fail
    mov r10, #12
    movw r0, #9999
    mov r1, #GET_CMD
    mov r12, #92
    svc #0x80
    bcc fail
    cmp r0, #9
    bne fail
    mov r0, #1
    adr r1, pass_message
    mov r2, #21
    mov r12, #4
    svc #0x80
    mov r0, #0
    mov r12, #1
    svc #0x80
fail:
    mov r0, #1
    adr r1, fail_message
    mov r2, #21
    mov r12, #4
    svc #0x80
    mov r0, r10
    mov r12, #1
    svc #0x80
.align 2
payload: .ascii "PROPDATA"
.align 2
path: .asciz "/var/tmp/file-protection-probe.data"
.align 2
pass_message: .ascii "PASS file protection\n"
.align 2
fail_message: .ascii "FAIL file protection\n"
