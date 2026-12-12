/* SPDX-License-Identifier: MPL-2.0 */

.syntax unified
.arch armv6
.arm
.text
.p2align 2

.equ data_page_offset, 4096
.equ owner_tls, 0
.equ active_blend, 4
.equ blend_feature, 8
.equ first_blend, 12
.equ second_blend, 32
.equ blend_complex, 16
.equ owner_stack_page, 52
.equ active_source, 56
.equ first_source, 60
.equ second_source, 76
.equ validated_handles, 92

/* Keep these argument masks and the feature word in sync with mbx2d_abi.hpp. */
.equ feature_blend, 0x10000000
.equ simple_source_factor_mask, 0x00700000
.equ simple_destination_factor_mask, 0x07000000
.equ complex_source_factor_mask, 0x00000007
.equ complex_destination_factor_mask, 0x00000070
.equ complex_operation_mask, 0x00000700

/* The installer copies .text and patches each listed fallback SVC. */
.Lblob:
    .word mbx_guest_blend_simple - .Lblob, .Lsimple_fallback - .Lblob
    .word mbx_guest_blend_complex - .Lblob, .Lcomplex_fallback - .Lblob
    .word mbx_guest_enable - .Lblob, .Lenable_fallback - .Lblob
    .word mbx_guest_disable - .Lblob, .Ldisable_fallback - .Lblob
    .word mbx_guest_set_source_surface - .Lblob, .Lsource_fallback - .Lblob

.macro load_owned_data fallback
    push {r4, r5}
    adr r4, .Lblob
    add r4, r4, #data_page_offset
    ldr r5, [r4, #owner_tls]
    mrc p15, 0, ip, c13, c0, 3
    cmp r5, ip
    bne \fallback
    cmp r5, #0
    bne .Lowned\@

    ldr r5, [r4, #owner_stack_page]
    cmp r5, #0
    beq \fallback
    /* Compare the caller's stack page using the SP from before the push. */
    add ip, sp, #8
    cmp r5, ip, lsr #12
    bne \fallback
.Lowned\@:
.endm

.macro select_inactive_slot active, first, second
    /* Both offsets are fixed even when the active index has an invalid value. */
    ldr ip, [r4, #\active]
    cmp ip, #1
    addeq r5, r4, #\second
    addne r5, r4, #\first
    moveq ip, #2
    movne ip, #1
.endm

.macro return_success
    mov r0, #0
    pop {r4, r5}
    bx lr
.endm

.type mbx_guest_blend_simple, %function
mbx_guest_blend_simple:
    and ip, r0, #simple_source_factor_mask
    cmp ip, #simple_source_factor_mask
    and ip, r1, #simple_destination_factor_mask
    beq .Lsimple_extended_source
    cmp ip, #simple_destination_factor_mask
    beq .Lsimple_fallback
    b .Lsimple_arguments_valid
.Lsimple_extended_source:
    cmp ip, #simple_destination_factor_mask
    bne .Lsimple_fallback
.Lsimple_arguments_valid:
    load_owned_data .Lsimple_restore_fallback
    select_inactive_slot active_blend, first_blend, second_blend

    and r3, r2, #0xff
    mov r2, #0
    stmia r5, {r0-r3}
    str r2, [r5, #blend_complex]
    /* Publish only after the new slot has been completely written. */
    str ip, [r4, #active_blend]
    return_success
.Lsimple_restore_fallback:
    pop {r4, r5}
.Lsimple_fallback:
    svc #0
.size mbx_guest_blend_simple, .-mbx_guest_blend_simple

.type mbx_guest_blend_complex, %function
mbx_guest_blend_complex:
    tst r0, #complex_source_factor_mask
    beq .Lcomplex_fallback
    tst r1, #complex_destination_factor_mask
    beq .Lcomplex_fallback
    tst r2, #complex_operation_mask
    beq .Lcomplex_fallback
    load_owned_data .Lcomplex_restore_fallback
    select_inactive_slot active_blend, first_blend, second_blend

    and r3, r3, #0xff
    stmia r5, {r0-r3}
    mov r0, #1
    str r0, [r5, #blend_complex]
    str ip, [r4, #active_blend]
    return_success
.Lcomplex_restore_fallback:
    pop {r4, r5}
.Lcomplex_fallback:
    svc #0
.size mbx_guest_blend_complex, .-mbx_guest_blend_complex

.type mbx_guest_enable, %function
mbx_guest_enable:
    cmp r0, #feature_blend
    bne .Lenable_fallback
    load_owned_data .Lenable_restore_fallback
    mov r0, #2
    str r0, [r4, #blend_feature]
    return_success
.Lenable_restore_fallback:
    pop {r4, r5}
.Lenable_fallback:
    svc #0
.size mbx_guest_enable, .-mbx_guest_enable

.type mbx_guest_disable, %function
mbx_guest_disable:
    cmp r0, #feature_blend
    bne .Ldisable_fallback
    load_owned_data .Ldisable_restore_fallback
    mov r0, #1
    str r0, [r4, #blend_feature]
    return_success
.Ldisable_restore_fallback:
    pop {r4, r5}
.Ldisable_fallback:
    svc #0
.size mbx_guest_disable, .-mbx_guest_disable

.type mbx_guest_set_source_surface, %function
mbx_guest_set_source_surface:
    load_owned_data .Lsource_restore_fallback
    /* A zero handle unbinds the source. Match the full handle on a table hit. */
    cmp r0, #0
    beq .Lsource_valid
    and ip, r0, #0xff
    add r5, r4, #validated_handles
    ldr r5, [r5, ip, lsl #2]
    cmp r5, r0
    bne .Lsource_restore_fallback
.Lsource_valid:
    select_inactive_slot active_source, first_source, second_source
    stmia r5, {r0-r3}
    str ip, [r4, #active_source]
    return_success
.Lsource_restore_fallback:
    pop {r4, r5}
.Lsource_fallback:
    svc #0
.size mbx_guest_set_source_surface, .-mbx_guest_set_source_surface

.section .note.GNU-stack,"",%progbits
