/* SPDX-License-Identifier: GPL-3.0-or-later */
/* start..last is a non-wrapping inclusive range. The host page tag
   covers 1..16 pages (extra pages in bits 28..31). An untagged pointer must be
   entirely within the original stack page. */
.macro check_cache start, last, tag, tmp, offsets:vararg
    .irp offset,\offsets
    bic \tmp, \tag, #0xf0000000
    cmp \tmp, \start, lsr #12
    addls \tmp, \tmp, \tag, lsr #28
    bhi 4f
    cmp \tmp, \last, lsr #12
    bhs 3f
4:
    ldr \tag, [r4, #\offset]
    .endr
.endm
.macro check_pages start, last, tag, tmp
    bic \tmp, \tag, #0xf0000000
    cmp \tmp, \start, lsr #12
    bhi 1f
    add \tmp, \tmp, \tag, lsr #28
    cmp \tmp, \last, lsr #12
    bhs 2f
1:
    add \tmp, r11, #56
    mov \tmp, \tmp, lsr #12
    cmp \tmp, \start, lsr #12
    cmpeq \tmp, \last, lsr #12
    bne .Ldraw_bad
2:
.endm

/* VBO/EBO draws publish only their original registers. Client sources
   are packed in private stack scratch BEFORE locking. r11 marks the saved
   ABI so any failed check can still use exactly the original SVC. */
.Ldraw:
    ldr r8, [r4, #draws]
    cmp r8, #1
    bne .Lfallback
#ifdef GLI_CONTEXT_FIRST
    cmp r1, #6
    bhi .Lfallback
    cmp r2, #0
#else
    cmp r0, #6
    bhi .Lfallback
    cmp r1, #0
#endif
    blt .Lfallback
    push {r0-r3,r10,r11,ip,lr}
    mov r11, sp
#ifdef GLI_CONTEXT_FIRST
    mov r0, r1
    mov r1, r2
    mov r2, r3
    cmp ip, #draw_elements
    ldreq r3, [sp, #56]
#endif
    ldr r10, [r4, #generation]
    ldr r5, [r4, #arrays]
    cmp r5, #0
    beq .Ldraw_bad
    ldr r6, [r4, #buffered]      /* latched at pointer definition */
    bic r5, r5, r6
    cmp ip, #draw_elements
    beq .Lelements
    cmp r2, #0
    ble .Ldraw_bad
    cmp r5, #0
    moveq r5, #16
    beq .Llock
    cmp r1, #0x10000
    bhs .Ldraw_bad
    cmp r2, #max_vertices
    bhi .Ldraw_bad
    b .Lclient

.Lelements:
    cmp r1, #0
    beq .Ldraw_bad
    sub r6, r2, #0x1400
    cmp r6, #1
    cmpne r6, #3
    cmpne r6, #5
    bne .Ldraw_bad
    ldr r8, [r4, #element_buffer]
    cmp r8, #0
    bne .Lebo
#ifndef GLI_CONTEXT_FIRST
    cmp r6, #5
    beq .Ldraw_bad
#endif
    b .Lclient
.Lebo:
    cmp r5, #0                   /* EBO indices are opaque in the guest */
    bne .Ldraw_bad
    mov r5, #20
    b .Llock

.Lclient:
    /* Extend scratch only for the exact stack page with an RW lease.
       Keep eight bytes above the payload for generation and alignment. */
    mov r8, sp, lsl #20
    mov r8, r8, lsr #20
    ldr r9, [r4, #scratch_stack_page]
    cmp r9, sp, lsr #12
    addeq r8, r8, #page_size
    mov r9, #max_snapshot
    add r9, r9, #24
    cmp r8, r9
    movhi r8, r9
    cmp r8, #(16 + 8)
    blo .Ldraw_bad
    sub sp, sp, r8
    stm sp, {r0-r3}
    str r10, [r11, #-4]
    cmp ip, #draw_elements
    beq .Lclient_indices
    add r0, sp, #12
    mov r3, r1
    sub r1, r11, #12             /* one fewer ABI word than DrawElements */
    b .Larrays
.Lclient_indices:
    add r0, sp, #16
    cmp r1, #max_indices
    bhi .Ldraw_bad
    cmp r3, #0x10000
    blo .Ldraw_bad
    cmp r6, #3
    moveq r6, #2
#ifdef GLI_CONTEXT_FIRST
    cmp r6, #5
    moveq r6, #4
#endif
    sub r7, r6, #1
    tst r3, r7
    bne .Ldraw_bad
    mul r7, r6, r1
    sub r8, r11, r0
    sub r8, r8, #8
    cmp r7, r8
    bhi .Ldraw_bad
    sub r7, r7, #1
    adds r7, r3, r7
    bcs .Ldraw_bad
    ldr r8, [r4, #index_page]
    check_cache r3, r7, r8, r9, index_page2, index_page3
#ifdef GLI_CONTEXT_FIRST
    /* Index and vertex data often share a client allocation. Both tag
       sets are covered by the same host read guard and generation. */
    check_cache r3, r7, r8, r9, vertex_pages, vertex_pages+4, vertex_pages+8
#endif
    check_pages r3, r7, r8, r9
3:
    mov r8, #0
    str r8, [sp, #12]            /* no guest address in the draw ABI */
    mvn r9, #0
#ifdef GLI_CONTEXT_FIRST
    cmp r6, #4
    bne .Lindices
.Lwide_indices:
    ldr r7, [r3], #4
    str r7, [r0], #4
    cmp r7, r8
    movhi r8, r7
    cmp r7, r9
    movlo r9, r7
    subs r1, r1, #1
    bne .Lwide_indices
    /* Client vertex address arithmetic assumes a 16-bit index range. */
    cmp r5, #0
    beq .Lpad
    cmp r8, #0x10000
    bhs .Ldraw_bad
    b .Lpad
#endif
.Lindices:
    cmp r6, #2
    ldrheq r7, [r3], #2
    strheq r7, [r0], #2
    ldrbne r7, [r3], #1
    strbne r7, [r0], #1
    cmp r7, r8
    movhi r8, r7
    cmp r7, r9
    movlo r9, r7
    subs r1, r1, #1
    bne .Lindices
.Lpad:
    tst r0, #3
    strbne r1, [r0], #1
    bne .Lpad
    sub r1, r11, #8
    cmp r5, #0
    beq .Lstaged                 /* VBO-only draws may use any range */
    sub r2, r8, r9
    cmp r2, #max_vertices
    bhs .Ldraw_bad
    add r2, r2, #1
    mov r3, r9
.Larrays:
    clz r6, r5
    rsb r6, r6, #31
    cmp r6, #slot_count
    bhs .Ldraw_bad
    mov r7, #1
    bic r5, r5, r7, lsl r6
    add r6, r4, r6, lsl #4
    add r6, r6, #slots
    ldm r6, {r7-r10}             /* pointer, width, stride, readable page */
    cmp r7, #0x10000
    blo .Ldraw_bad
    sub r6, r8, #1
    cmp r6, #15
    bhi .Ldraw_bad
    cmp r9, r8
    blo .Ldraw_bad
    cmp r9, #256
    bhi .Ldraw_bad
    orr r6, r7, r8
    orr r6, r6, r9
    tst r6, #3
    bne .Ldraw_bad
    sub r6, r1, r0
    mul lr, r8, r2
#ifdef GLI_CONTEXT_FIRST
    cmp lr, #1024               /* GuestFrontend::max_payload per attribute */
    bhi .Ldraw_bad
#endif
    cmp lr, r6
    bhi .Ldraw_bad
    add r6, r3, r2
    sub r6, r6, #1
    mla r6, r9, r6, r8
    sub r6, r6, #1
    adds r6, r7, r6
    bcs .Ldraw_bad
    mla r7, r9, r3, r7
    check_cache r7, r6, r10, lr, vertex_pages, vertex_pages+4, vertex_pages+8
#ifdef GLI_CONTEXT_FIRST
    check_cache r7, r6, r10, lr, index_page, index_page2, index_page3
#endif
    check_pages r7, r6, r10, lr
3:
    mov r10, r2
.Lvertex:
    mov lr, #0
.Lcomponent:
    ldr r6, [r7, lr]
    str r6, [r0], #4
    add lr, lr, #4
    cmp lr, r8
    blo .Lcomponent
    add r7, r7, r9
    subs r10, r10, #1
    bne .Lvertex
    cmp r5, #0
    bne .Larrays
.Lstaged:
    ldr r10, [r11, #-4]
    mov r6, sp
    sub r7, r0, sp
    add r5, r7, #4
    b .Llock
.Ldraw_bad:
    mov sp, r11
    pop {r0-r3,r10,r11,ip,lr}
    b .Lfallback

.section .note.GNU-stack,"",%progbits
