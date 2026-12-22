/* SPDX-License-Identifier: MPL-2.0 */
#include <asm/unistd.h>

.syntax unified
.text
.arm
.p2align 2

.global runner_syscall
.hidden runner_syscall
.type runner_syscall, %function
runner_syscall:
    push {r4-r7}
    mov r7, r0
    mov r0, r1
    mov r1, r2
    mov r2, r3
    add ip, sp, #16
    ldmia ip, {r3-r5}
    svc #0
.global runner_syscall_return
.hidden runner_syscall_return
runner_syscall_return:
    pop {r4-r7}
    bx lr
.size runner_syscall, .-runner_syscall

.global runner_canonical_syscall
.hidden runner_canonical_syscall
.type runner_canonical_syscall, %function
runner_canonical_syscall:
    push {r4-r7}
    mov r7, r0
    mov r0, r1
    mov r1, r2
    mov r2, r3
    add ip, sp, #16
    ldmia ip, {r3-r5}
    svc #0
.global runner_canonical_syscall_return
.hidden runner_canonical_syscall_return
runner_canonical_syscall_return:
    pop {r4-r7}
    bx lr
.size runner_canonical_syscall, .-runner_canonical_syscall

.global runner_worker_syscall
.hidden runner_worker_syscall
.type runner_worker_syscall, %function
runner_worker_syscall:
    push {r7, lr}
    mov r7, r0
    mov r0, r1
    mov r1, r2
    mov r2, r3
    mov r3, #0
    svc #0
.global runner_worker_syscall_return
.hidden runner_worker_syscall_return
runner_worker_syscall_return:
    pop {r7, pc}
.size runner_worker_syscall, .-runner_worker_syscall

.global runner_sigreturn
.hidden runner_sigreturn
.type runner_sigreturn, %function
runner_sigreturn:
    mov r7, #__NR_rt_sigreturn
    svc #0
.global runner_sigreturn_return
.hidden runner_sigreturn_return
runner_sigreturn_return:
    udf #0
.size runner_sigreturn, .-runner_sigreturn

.section .note.GNU-stack,"",%progbits
