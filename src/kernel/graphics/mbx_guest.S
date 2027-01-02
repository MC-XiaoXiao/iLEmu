/* SPDX-License-Identifier: GPL-3.0-or-later */

.syntax unified
.arch armv6
.arm
.text
.p2align 2

.equ data_page_offset, 4096
.equ owner_tls, 0
.equ active_simple_blend, 4
.equ blend_feature, 8
.equ first_simple_blend, 12
.equ second_simple_blend, 32
.equ blend_complex, 16
.equ active_complex_blend, 52
.equ first_complex_blend, 56
.equ second_complex_blend, 76
.equ owner_stack_page, 96
.equ active_source, 100
.equ first_source, 104
.equ second_source, 120
.equ active_destination, 136
.equ first_destination, 140
.equ second_destination, 156
.equ active_scale, 172
.equ first_scale, 176
.equ second_scale, 184
.equ active_rotation, 192
.equ first_rotation, 196
.equ second_rotation, 200
.equ active_scissor, 204
.equ rotation_feature, 205
.equ first_scissor, 208
.equ second_scissor, 224
.equ publication_busy, 240
.equ validated_handles, 244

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
    .word mbx_guest_source - .Lblob, .Lsource_fallback - .Lblob
    .word mbx_guest_destination - .Lblob, .Ldestination_fallback - .Lblob
    .word mbx_guest_scale - .Lblob, .Lscale_fallback - .Lblob
    .word mbx_guest_rotation - .Lblob, .Lrotation_fallback - .Lblob
    .word mbx_guest_scissor - .Lblob, .Lscissor_fallback - .Lblob

.macro load_owned_data fallback
    push {r4, r5}
    /* The installer maps this blob at a 4 KiB page boundary. */
    bic r4, pc, #0xff
    bic r4, r4, #0xf00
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

/* A nested setter must not overwrite an interrupted writer's private
   slot. Never wait for the interrupted writer, even on a failed STREX.
   Preserve argument registers until all fallback checks have passed. */
.macro begin_publication fallback
    add r5, r4, #publication_busy
    ldrex ip, [r5]
    cmp ip, #0
    mov ip, #1
    strexeq r4, ip, [r5]
    cmpeq r4, #0
    bne \fallback
    sub r4, r5, #publication_busy
.endm

.macro end_publication
    mov ip, #0
    str ip, [r4, #publication_busy]
.endm

.macro select_inactive_slot active, first, second, mask=0
    /* Both offsets are fixed even when the active index has an invalid value. */
    ldr ip, [r4, #\active]
.if \mask
    and ip, ip, #\mask
.endif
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
    begin_publication .Lsimple_restore_fallback
    and ip, r0, #simple_source_factor_mask
    cmp ip, #simple_source_factor_mask
    beq .Lsimple_select_complex
    select_inactive_slot active_simple_blend, first_simple_blend, second_simple_blend, 3

    and r3, r2, #0xff
    mov r2, #0
    stmia r5, {r0-r3}
    str r2, [r5, #blend_complex]
    /* Publish only after the new slot has been completely written. */
    str ip, [r4, #active_simple_blend]
    end_publication
    return_success
.Lsimple_select_complex:
    /* Select without changing either equation's stored parameters. */
    ldr ip, [r4, #active_simple_blend]
    orr ip, ip, #4
    str ip, [r4, #active_simple_blend]
    end_publication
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
    begin_publication .Lcomplex_restore_fallback
    select_inactive_slot active_complex_blend, first_complex_blend, second_complex_blend

    and r3, r3, #0xff
    stmia r5, {r0-r3}
    mov r0, #1
    str r0, [r5, #blend_complex]
    str ip, [r4, #active_complex_blend]
    end_publication
    return_success
.Lcomplex_restore_fallback:
    pop {r4, r5}
.Lcomplex_fallback:
    svc #0
.size mbx_guest_blend_complex, .-mbx_guest_blend_complex

.macro set_feature name, value
.type mbx_guest_\name, %function
mbx_guest_\name:
    /* Rotation is the next capability word following blend. */
    sub ip, r0, #feature_blend
    cmp ip, #1
    bhi .L\name\()_fallback
    load_owned_data .Lrestore\@
    cmp r0, #feature_blend
    mov ip, #\value
    streq ip, [r4, #blend_feature]
.if \value == 2
    strbne ip, [r4, #rotation_feature]
.else
    /* Disabling rotation also ends clipping. Publish both bytes together. */
    movne ip, #0x100
    addne ip, ip, #3
    strhne ip, [r4, #active_scissor]
.endif
    return_success
.Lrestore\@:
    pop {r4, r5}
.L\name\()_fallback:
    svc #0
.size mbx_guest_\name, .-mbx_guest_\name
.endm

set_feature enable, 2
set_feature disable, 1

.macro publish_state name, registers, binding=0
.type mbx_guest_\name, %function
mbx_guest_\name:
    load_owned_data .Lrestore\@
    begin_publication .Lrestore\@
.if \binding
    /* A zero handle unbinds either surface. Match all bits on a table hit. */
    cmp r0, #0
    beq .Lvalid\@
    and ip, r0, #0xff
    add r5, r4, #validated_handles
    ldr r5, [r5, ip, lsl #2]
    cmp r5, r0
    bne .Linvalid\@
.Lvalid\@:
.endif
    select_inactive_slot active_\name, first_\name, second_\name
    stmia r5, {\registers}
    str ip, [r4, #active_\name]
    end_publication
    return_success
.if \binding
.Linvalid\@:
    end_publication
.endif
.Lrestore\@:
    pop {r4, r5}
.L\name\()_fallback:
    svc #0
.size mbx_guest_\name, .-mbx_guest_\name
.endm

publish_state source, r0-r3, 1
publish_state destination, r0-r3, 1
publish_state scale, r0-r1
publish_state rotation, r0

.type mbx_guest_scissor, %function
mbx_guest_scissor:
    load_owned_data .Lscissor_restore
    begin_publication .Lscissor_restore
    ldrb ip, [r4, #active_scissor]
    cmp ip, #1
    addeq r5, r4, #second_scissor
    addne r5, r4, #first_scissor
    moveq ip, #2
    movne ip, #1
    stmia r5, {r0-r3}
    strb ip, [r4, #active_scissor]
    end_publication
    return_success
.Lscissor_restore:
    pop {r4, r5}
.Lscissor_fallback:
    svc #0
.size mbx_guest_scissor, .-mbx_guest_scissor

.section .note.GNU-stack,"",%progbits
