/* SPDX-License-Identifier: GPL-3.0-or-later */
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

#include "trampoline.h"

.macro label name
.global \name
.hidden \name
\name:
.endm

.macro entry name
    .type runner_tramp_\name, %function
    label runner_tramp_\name
.endm

// No GOT or writable pointer is consulted by guest-mode code.
.hidden trampoline_ro_anchor
.macro load_ro reg
    movw \reg, #:lower16:(trampoline_ro_anchor - (.Lbase\@ + 8))
    movt \reg, #:upper16:(trampoline_ro_anchor - (.Lbase\@ + 8))
.Lbase\@:
    ldr \reg, [pc, \reg]
.endm

.macro fallback name
    label runner_tramp_fallback_\name
    svc #0x80
    label runner_tramp_return_\name
    udf #0
    .size runner_tramp_\name, .-runner_tramp_\name
.endm

// r4 holds the state and r5 the sequence through the final read barrier.
.macro guest_clock fail, tod
    load_ro r4
    ldr r5, [r4, #TS_SEQ]
    tst r5, #1
    bne \fail
    dmb ish
    ldr ip, [r4, #TS_ENABLED]
    cmp ip, #0
    beq \fail
.if \tod
    ldr ip, [r4, #(TS_TAIL + 4)]
    cmp ip, #0
    moveq r6, #2
    movne r6, #1
    ldr ip, [r4, #TS_TOD]
    cmp ip, r6
    bne \fail
.endif
    ldrd r6, r7, [r4, #TS_TICKS]
    orrs ip, r6, r7
    beq \fail
    ldr ip, [r4, #TS_FREQUENCY]
    cmp ip, #0
    beq \fail
    isb
    mrrc p15, 1, r0, r1, c14
    subs r0, r0, r6
    sbcs r1, r1, r7
    bne \fail
    cmp r0, ip
    bhs \fail

    // floor(ticks * (whole + high / 2^32 + low / 2^64))
    ldr r2, [r4, #TS_LOW]
    umull r3, r6, r0, r2
    ldr r2, [r4, #TS_HIGH]
    umlal r6, r1, r0, r2
    ldr r2, [r4, #TS_WHOLE]
    mla r3, r0, r2, r1
    ldrd r0, r1, [r4, #TS_NS]
    adds r0, r0, r3
    adc r1, r1, #0
    ldrd r6, r7, [r4, #TS_BOOT]
    and r2, r6, r7
    cmn r2, #1
    beq \fail
    subs r0, r0, r6
    sbcs r1, r1, r7
    blo \fail
.if \tod
    ldrd r6, r7, [r4, #TS_WALL]
    adds r0, r0, r6
    adcs r1, r1, r7
    mvnhs r0, #0
    mvnhs r1, #0
.endif
    dmb ish
    ldr ip, [r4, #TS_SEQ]
    cmp ip, r5
    bne \fail
.endm

.macro mach_clock name, prefix
entry \name
    // A stale counter can fail after r0-r3 have already been used.
    // Keep the original SVC inputs and flags until the sequence commits.
    mrs ip, apsr
    push {r0-r7, ip, lr}
    label runner_\prefix\()_push_after
    guest_clock .Lmach_fail\@, 0
    strd r0, r1, [sp]
    b .Lmach_pop\@
.Lmach_fail\@:
    movs ip, #1
.Lmach_pop\@:
    pop {r0-r7, ip, lr}
    label runner_\prefix\()_pop_after
    bne .Lmach_svc\@
    msr apsr_nzcvq, ip
    label runner_\prefix\()_ret_flags_after
    mvn ip, #2
    bx lr
.Lmach_svc\@:
    label runner_\prefix\()_svc_start
    msr apsr_nzcvq, ip
    label runner_\prefix\()_svc_flags_after
    mvn ip, #2
    fallback \name
.endm

label runner_trampoline_start
mach_clock mach_absolute_time, mach

entry gettimeofday_reg
    mrs ip, apsr
    push {r0-r7, ip, lr}
    label runner_tod_push_after
    guest_clock runner_tod_restore, 1
    // split_nanoseconds: high half of wall * 0x44b82fa09.
    movw r2, #0xfa09
    movt r2, #0x4b82
    umull r3, r6, r0, r2
    mov r7, #0
    umlal r6, r7, r1, r2
    mov r2, #4
    umlal r6, r7, r0, r2
    add r7, r7, r1, lsl #2
    movw r2, #0xca00
    movt r2, #0x3b9a
    mls r3, r7, r2, r0
    cmp r3, r2
    addhs r7, r7, #1
    subhs r3, r3, r2
    // floor(2^32 / 1000), followed by the one-unit residual correction.
    movw r2, #0x8937
    movt r2, #0x41
    umull r6, r1, r3, r2
    mov r2, #1000
    mls r6, r1, r2, r3
    cmp r6, r2
    adc r1, r1, #0
    mov r0, r7
    ldr r6, [r4, #(TS_TAIL + 4)]
    cmp r6, #0
    bne .Ltod_reg
    // iOS 10: only the common tv != NULL, tz == NULL case. Never
    // promote a guard, cross a page, or write into our saved frame.
    ldr ip, [r4, #TS_ALLOW_COPYOUT]
    cmp ip, #0
    beq runner_tod_restore
    ldr r3, [sp, #4]
    cmp r3, #0
    bne runner_tod_restore
    ldr r3, [sp]
    cmp r3, #0
    beq runner_tod_restore
    tst r3, #3
    bne runner_tod_restore
    sub r6, r3, sp
    add r6, r6, #4
    cmp r6, #44
    blo runner_tod_restore
    adds ip, r3, #8
    bcs runner_tod_restore
    sub ip, ip, #1
    eor ip, ip, r3
    cmp ip, #4096
    bhs runner_tod_restore
    ldr ip, [r4, #TS_PAGES]
    ldrb ip, [ip, r3, lsr #12]
    cmp ip, #TS_CANONICAL_RW
    cmpne ip, #TS_PRIVATE_RW
    cmpne ip, #TS_TRACKED_RW
    bne runner_tod_restore
    dmb ish
    stm r3, {r0, r1}
    label runner_tod_stored
    pop {r0-r7, ip, lr}
    label runner_tod_committed_pop
    mov r0, #0
    mov r1, #0
    mov r2, #0
    bic ip, ip, #(1 << 29)
    msr apsr_nzcvq, ip
    label runner_tod_flags_after
    mov ip, #116
    bx lr
    label runner_tod_committed_end
.Ltod_reg:
    ldr ip, [r4, #(TS_STUB + 4)]
    add ip, ip, r6
    // Keep tv and tz live through BX for asynchronous restart.
    ldr r3, [sp]
    ldr r2, [sp, #4]
    add sp, sp, #16
    label runner_tod_skip_after
    pop {r4-r7}
    label runner_tod_pop_after
    add sp, sp, #8
    label runner_tod_drop_after
    cmp r1, #0x100000
    bx ip
    label runner_tod_restore
    ldr ip, [r4, #(TS_TAIL + 4)]
    cmp ip, #0
    pop {r0-r7, ip, lr}
    label runner_tod_restore_after
    moveq r2, #0
    movne r3, r0
    msr apsr_nzcvq, ip
    label runner_tod_restore_flags_after
    mov ip, #116
    fallback gettimeofday_reg

.macro error_tail kind, error
    load_ro ip
    ldr r0, [ip, #(TS_STUB + 4 * \kind)]
    ldr ip, [ip, #(TS_TAIL + 4 * \kind)]
    add ip, r0, ip
    mov r0, #\error
    bx ip
.endm

.macro kdebug name, kind, pushed, single
    entry \name
    // IP is the only scratch register until the error is committed.
    load_ro ip
    ldr ip, [ip, #TS_ENABLED]
    cmp ip, #0
    beq .Lslow\@
    load_ro ip
    ldr ip, [ip, #TS_KDEBUG]
    cmp ip, #0
    beq .Lslow\@
    error_tail \kind, 22
.Lslow\@:
    mov ip, sp
    push {r4, r5}
    label \pushed
.if \single
    ldr r4, [ip]
.else
    ldm ip, {r4, r5}
.endif
    mov ip, #180
    fallback \name
.endm

kdebug kdebug_trace, 2, runner_kdebug_push_after, 0
kdebug kdebug_trace_10, 3, runner_kdebug_10_push_after, 1

entry gettid
    load_ro ip
    ldr ip, [ip, #TS_ENABLED]
    cmp ip, #0
    beq .Lgettid_slow
    error_tail 4, 3
.Lgettid_slow:
    mov ip, #256
    orr ip, ip, #30
    fallback gettid

.macro identity name, offset, number
    entry \name
    load_ro ip
    ldr ip, [ip, #TS_ENABLED]
    cmp ip, #0
    beq .Lslow\@
.if \offset
    load_ro ip
    ldr r0, [ip, #\offset]
.else
    mov r0, #0
.endif
    mov r1, #0
    cmp r1, #1
.Lslow\@:
    movw ip, #\number
    bxlo lr
    fallback \name
.endm

identity getuid, TS_UID, 24
identity geteuid, TS_EUID, 25
identity getgid, TS_GID, 47
identity getegid, TS_EGID, 43
identity issetugid, 0, 327
mach_clock mach_absolute_time_alt, mach_alt
label runner_trampoline_end
    udf #0

.section .note.GNU-stack,"",%progbits
