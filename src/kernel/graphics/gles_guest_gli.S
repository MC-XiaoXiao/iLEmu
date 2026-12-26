/* SPDX-License-Identifier: MPL-2.0 */
.syntax unified
.arch armv6
.arm
.text
.p2align 2

.equ owner_tls, 0
.equ owner_context, 4
.equ enabled, 8
.equ publication_busy, 12
.equ write_offset, 16
.equ has_program, 20
.equ draws, 24
.equ arrays, 28
.equ buffered, 32
.equ array_buffer, 36
.equ element_buffer, 40
.equ owner_stack_page, 44
.equ index_page2, 48
.equ index_page, 52
.equ generation, 56
.equ vertex_array, 60
.equ slots, 64
.equ linked_programs, 336
.equ header_size, 344
.equ ring_size, 65536
.equ page_size, 4096
.equ max_vertices, 32
.equ max_indices, 256
.equ max_snapshot, (44 * max_vertices + 2 * max_indices)

/* Keep in sync with GuestFrontend::gli_commands. */
.macro commands emit
    \emit ActiveTexture, 0, 1
    \emit Enable, 1, 1
    \emit Disable, 2, 1
    \emit DepthMask, 3, 1
    \emit FrontFace, 4, 1
    \emit CullFace, 5, 1
    \emit LineWidth, 6, 1
    \emit StencilMask, 7, 1
    \emit DepthFunc, 8, 1
    \emit UseProgram, 9, 1
    \emit EnableVertexAttribArray, 10, 1
    \emit DisableVertexAttribArray, 11, 1
    \emit BlendEquation, 12, 1
    \emit ClearDepthf, 13, 1
    \emit ClearStencil, 14, 1
    \emit BindTexture, 15, 2
    \emit BindBuffer, 16, 2
    \emit BlendFunc, 17, 2
    \emit PixelStorei, 18, 2
    \emit BlendEquationSeparate, 19, 2
    \emit BindFramebuffer, 20, 2
    \emit BindFramebufferOES, 21, 2
    \emit BindRenderbuffer, 22, 2
    \emit BindRenderbufferOES, 23, 2
    \emit BindSampler, 24, 2
    \emit DepthRangef, 25, 2
    \emit PolygonOffset, 26, 2
    \emit StencilMaskSeparate, 27, 2
    \emit VertexAttrib1f, 28, 2
    \emit Uniform1f, 29, 2
    \emit Uniform1i, 30, 2
    \emit TexParameteri, 31, 3
    \emit TexParameterf, 32, 3
    \emit StencilFunc, 33, 3
    \emit StencilOp, 34, 3
    \emit VertexAttrib2f, 35, 3
    \emit Uniform2f, 36, 3
    \emit Uniform2i, 37, 3
    \emit ClearColor, 38, 4
    \emit Viewport, 39, 4
    \emit Scissor, 40, 4
    \emit ColorMask, 41, 4
    \emit BlendColor, 42, 4
    \emit BlendFuncSeparate, 43, 4
    \emit BlendFuncSeparateOES, 44, 4
    \emit StencilFuncSeparate, 45, 4
    \emit StencilOpSeparate, 46, 4
    \emit VertexAttrib3f, 47, 4
    \emit Uniform3f, 48, 4
    \emit Uniform3i, 49, 4
    \emit VertexAttrib4f, 50, 5
    \emit Uniform4f, 51, 5
    \emit Uniform4i, 52, 5
    \emit VertexAttribPointer, 53, 6
    \emit Uniform1fv, 54, v1
    \emit Uniform2fv, 55, v2
    \emit Uniform3fv, 56, v3
    \emit Uniform4fv, 57, v4
    \emit Uniform1iv, 58, v1
    \emit Uniform2iv, 59, v2
    \emit Uniform3iv, 60, v3
    \emit Uniform4iv, 61, v4
    \emit UniformMatrix2fv, 62, m2
    \emit UniformMatrix3fv, 63, m3
    \emit UniformMatrix4fv, 64, m4
    \emit DrawArrays, 65, draw
    \emit DrawElements, 66, draw
.endm
.macro entry name, opcode, kind
    .word .L\name - .Lblob, .L\name\()_fallback - .Lblob
.endm
.Lblob:
    commands entry


/* Each entry is exactly three words. A bad SP cannot even save r4.
   Compute the fallback PC using only ip, preserving the complete call. */
.Lbad_stack:
    add ip, ip, ip, lsl #1
    add ip, ip, #1
    add pc, pc, ip, lsl #2
.macro trampoline name, opcode, kind
.L\name:
    mov ip, #\opcode
    b gles_enqueue_\kind
.L\name\()_fallback:
    svc #0
.endm
    commands trampoline

.macro check_stack
    cmp sp, #0x10000
    blo .Lbad_stack
    cmn sp, #12
    bcs .Lbad_stack
    tst sp, #3
    bne .Lbad_stack
    tst sp, #0xfc0               /* all saved registers stay on this page */
    beq .Lbad_stack
    push {r4-r9}
.endm

.macro registers count
gles_enqueue_\count:
    check_stack
    mov r5, #(4 + 4 * \count)
    .if \count > 3
    add r6, sp, #24
    .if \count > 4
    add r8, r6, #(4 * (\count - 4))
    eor r8, r8, r6
    movs r8, r8, lsr #12
    bne .Lfallback
    .endif
    mov r7, #(4 * (\count - 3))
    .else
    mov r7, #0
    .endif
    b .Lbegin
.endm
    registers 1
    registers 2
    registers 3
    registers 4
    registers 5
    registers 6

gles_enqueue_draw:
    check_stack
    mov r7, #0
    b .Lbegin

.macro uniform kind, bytes
gles_enqueue_\kind:
    check_stack
    mov r7, #\bytes
    b .Luniform
.endm
    uniform v1, 4
    uniform v2, 8
    uniform v3, 12
    uniform v4, 16
    uniform m2, 16
    uniform m3, 36
    uniform m4, 64
.Luniform:
    cmp r1, #0
    blt .Lfallback
    sub r8, r2, #1
    cmp r8, #63
    bhi .Lfallback
    mul r7, r2, r7
    cmp r7, #256
    bhi .Lfallback
    cmp ip, #62
    bhs .Lmatrix
    mov r6, r3
    add r5, r7, #12
    b .Lbegin
.Lmatrix:
    cmp r3, #0
    bne .Lfallback
    ldr r6, [sp, #24]
    add r5, r7, #16

.Lbegin:
    bic r4, pc, #0xff
    bic r4, r4, #0xf00
    add r4, r4, #page_size
    ldr r8, [r4, #enabled]
    sub r8, r8, #1
    cmp r8, #1
    bhi .Lfallback
    ldr r8, [r4, #owner_context]
    cmp r8, r0
    bne .Lfallback
    ldr r8, [r4, #owner_tls]
    mrc p15, 0, r9, c13, c0, 3
    cmp r8, r9
    bne .Lfallback
    cmp r8, #0
    bne .Lcheck_source
    ldr r8, [r4, #owner_stack_page]
    cmp r8, #0
    beq .Lfallback
    add r9, sp, #24
    cmp r8, r9, lsr #12
    bne .Lfallback

.Lcheck_source:
    cmp ip, #65
    bhs .Ldraw
    cmp ip, #54
    blo .Lprobe
    ldr r8, [r4, #has_program]
    cmp r8, #1
    bne .Lfallback
.Lprobe:
    cmp r7, #0
    beq .Llock
    cmp r6, #0x10000
    blo .Lfallback
    tst r6, #3
    bne .Lfallback
    adds r8, r6, r7
    bcs .Lfallback
    /* At most 256 bytes can touch two pages. Fault before taking the lock. */
    ldr r8, [r6]
    sub r9, r7, #4
    ldr r8, [r6, r9]

.Llock:
    add r8, r4, #publication_busy
    ldrex r9, [r8]
    cmp r9, #0
    bne .Llock_fallback
    mov r9, #1
    strex r4, r9, [r8]
    cmp r4, #0
    bne .Llock_fallback
    sub r4, r8, #publication_busy
    ldr r9, [r4, #enabled]
    cmp r9, #2
    bne .Lunlock_fallback
    /* Ownership can change while a peer drains the old queue. */
    cmp ip, #65
    ldrhs r8, [r11]             /* saved GLIContext for draws */
    movlo r8, r0
    ldr r9, [r4, #owner_context]
    cmp r9, r8
    bne .Lunlock_fallback
    ldr r8, [r4, #owner_tls]
    mrc p15, 0, r9, c13, c0, 3
    cmp r8, r9
    bne .Lunlock_fallback
    cmp r8, #0
    bne .Lcursor
    ldr r8, [r4, #owner_stack_page]
    cmp r8, #0
    beq .Lunlock_fallback
    cmp ip, #65
    addhs r9, r11, #56
    addlo r9, sp, #24
    cmp r8, r9, lsr #12
    bne .Lunlock_fallback
.Lcursor:
    ldr r8, [r4, #write_offset]
    tst r8, #3
    bne .Lunlock_fallback
.Lextended:
    cmp r8, #header_size
    blo .Lunlock_fallback
    rsb r9, r5, #ring_size
.Lcapacity:
    cmp r8, r9
    bhi .Lunlock_fallback

    cmp ip, #65
    blo .Lsetter
    ldr r9, [r4, #draws]
    cmp r9, #1
    ldreq r9, [r4, #generation]
    cmpeq r9, r10
    bne .Lunlock_fallback
    b .Lrecord
.Lsetter:
    /* Bit zero is always clear. Unknown names require host validation. */
    cmp ip, #9
    bne .Lrecord
    mov r6, #0
    cmp r1, #64
    bhs .Lprogram
    add r9, r4, #linked_programs
    mov r6, r1, lsr #5
    ldr r6, [r9, r6, lsl #2]
    and r9, r1, #31
    mov r6, r6, lsr r9
    and r6, r6, #1
.Lprogram:
    str r6, [r4, #has_program]
.Lrecord:
    add r9, r8, r5
    add r8, r4, r8
    orr r5, r5, ip, lsl #16
    str r5, [r8], #4
    bic r5, r5, #0xff0000
    sub r5, r5, r7
    cmp ip, #65
    blo .Largs
    cmp r7, #0
    bne .Lcopy
    stm r8, {r0-r2}
    cmp ip, #66
    streq r3, [r8, #12]
    b .Lpublish
.Largs:
    cmp r5, #8
    strhs r1, [r8], #4
    cmp r5, #12
    strhs r2, [r8], #4
    cmp r5, #16
    strhs r3, [r8], #4
    cmp r7, #0
    beq .Lupdate
.Lcopy:
    ldr r5, [r6], #4
    str r5, [r8], #4
    subs r7, r7, #4
    bne .Lcopy
.Lupdate:
    ldr r5, [r4, #draws]
    cmp r5, #1
    bne .Lpublish
    cmp ip, #65
    blo .Lshadow
.Lpublish:
    str r9, [r4, #write_offset]
    mov r5, #0
    str r5, [r4, #publication_busy]
    cmp ip, #65
    movhs sp, r11
    pophs {r0-r3,r10,r11,ip,lr}
    pop {r4-r9}
    bx lr

.Lunlock_fallback:
    mov r9, #0
    str r9, [r4, #publication_busy]
.Llock_fallback:
    cmp ip, #65
    bhs .Ldraw_bad
.Lfallback:
    bic r4, pc, #0xff
    bic r4, r4, #0xf00
    add r5, r4, ip, lsl #3
    ldr ip, [r5, #4]
    add ip, r4, ip
    pop {r4-r9}
    bx ip

/* Mirror only the state needed to own a draw. The host rebuilds this from
   the validated GL state after live calls. Fail closed until that boundary
   if a pointer setter might not have taken effect. */
.Lshadow:
    mov r0, r1
    mov r1, r2
    mov r2, r3
    cmp ip, #16
    beq .Lbind
    cmp ip, #10
    cmpne ip, #11
    beq .Lattrib_enable
    cmp ip, #53
    bne .Lpublish
.Lattrib:
    cmp r0, #16
    bhs .Luncertain
    mov r5, r0
    mov r0, r1
    mov r1, r2
    sub r6, r8, #8              /* use the recorded stack arguments */
    ldm r6, {r2,r3}
.Lpointer:
    sub r6, r0, #1
    cmp r6, #3
    bhi .Luncertain
    cmp r2, #0
    blt .Luncertain
    sub r6, r1, #0x1400
    cmp r6, #6                  /* FLOAT or FIXED */
    cmpne r6, #12
    moveq r0, r0, lsl #2
    beq .Lwidth
    cmp r6, #2                  /* SHORT, or UNSIGNED_SHORT for ES2 */
    beq .Lshort
    cmp r6, #3
    bne .Lbyte
.Lshort:
    tst r0, #1                  /* two or four components */
    bne .Luncertain
    lsl r0, r0, #1
    b .Lwidth
.Lbyte:
    cmp r6, #1                  /* four UNSIGNED_BYTE components */
    cmpeq r0, #4
    bne .Luncertain
.Lwidth:
    mov r6, #1
    mov r6, r6, lsl r5
    ldr r7, [r4, #buffered]
    ldr r8, [r4, #array_buffer]
    cmp r8, #0
    orrne r7, r7, r6
    strne r7, [r4, #buffered]
    bne .Lpublish
    ldr r8, [r4, #vertex_array]
    cmp r8, #0
    bne .Luncertain
    bic r7, r7, r6
    str r7, [r4, #buffered]
    cmp r2, #0
    moveq r2, r0
    add r5, r4, r5, lsl #4
    str r3, [r5, #slots]
    str r0, [r5, #(slots+4)]
    str r2, [r5, #(slots+8)]
    b .Lpublish
.Lbind:
    sub r5, r0, #0x8800
    cmp r5, #0x92
    streq r1, [r4, #array_buffer]
    cmp r5, #0x93
    streq r1, [r4, #element_buffer]
    b .Lpublish
.Lattrib_enable:
    cmp r0, #16
    bhs .Luncertain
    mov r5, r0
.Lenable_array:
    mov r6, #1
    mov r6, r6, lsl r5
    ldr r7, [r4, #arrays]
    cmp ip, #10
    orreq r7, r7, r6
    bicne r7, r7, r6
    str r7, [r4, #arrays]
    b .Lpublish
.Luncertain:
    mov r5, #0
    str r5, [r4, #draws]
    b .Lpublish

/* start..last is a non-wrapping inclusive range. The host page tag
   covers one page, or two with bit 31 set. An untagged pointer must be
   entirely within the original stack page. */
.macro check_cache start, last, tag, tmp, offsets:vararg
    .irp offset,\offsets
    bic \tmp, \tag, #0x80000000
    cmp \tmp, \start, lsr #12
    addls \tmp, \tmp, \tag, lsr #31
    bhi 4f
    cmp \tmp, \last, lsr #12
    bhs 3f
4:
    ldr \tag, [r4, #\offset]
    .endr
.endm
.macro check_pages start, last, tag, tmp
    bic \tmp, \tag, #0x80000000
    cmp \tmp, \start, lsr #12
    bhi 1f
    add \tmp, \tmp, \tag, lsr #31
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
    cmp r1, #6
    bhi .Lfallback
    cmp r2, #0
    blt .Lfallback
    push {r0-r3,r10,r11,ip,lr}
    mov r11, sp
    mov r0, r1
    mov r1, r2
    mov r2, r3
    cmp ip, #66
    ldreq r3, [sp, #56]
    ldr r10, [r4, #generation]
    ldr r5, [r4, #arrays]
    cmp r5, #0
    beq .Ldraw_bad
    ldr r6, [r4, #buffered]      /* latched at pointer definition */
    bic r5, r5, r6
    cmp ip, #66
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
    cmp r6, #5
    beq .Ldraw_bad
    b .Lclient
.Lebo:
    cmp r5, #0                   /* EBO indices are opaque in the guest */
    bne .Ldraw_bad
    mov r5, #20
    b .Llock

.Lclient:
    /* Use only the space available in this stack page. Keep eight bytes
       above the payload for generation and alignment. */
    mov r8, sp, lsl #20
    mov r8, r8, lsr #20
    mov r9, #max_snapshot
    add r9, r9, #24
    cmp r8, r9
    movhi r8, r9
    cmp r8, #(16 + 8)
    blo .Ldraw_bad
    sub sp, sp, r8
    stm sp, {r0-r3}
    str r10, [r11, #-4]
    cmp ip, #66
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
    check_cache r3, r7, r8, r9, index_page2, 320
    check_pages r3, r7, r8, r9
3:
    mov r8, #0
    str r8, [sp, #12]            /* no guest address in the draw ABI */
    mov r9, #1
.Lindices:
    cmp r6, #2
    ldrheq r7, [r3], #2
    strheq r7, [r0], #2
    ldrbne r7, [r3], #1
    strbne r7, [r0], #1
    cmp r5, #0
    beq .Lnext_index
    cmp r7, #max_vertices
    bhs .Ldraw_bad
    orr r8, r8, r9, lsl r7
.Lnext_index:
    subs r1, r1, #1
    bne .Lindices
.Lpad:
    tst r0, #3
    strbne r1, [r0], #1
    bne .Lpad
    add r9, r8, #1
    tst r9, r8                   /* dense indices 0..max only */
    bne .Ldraw_bad
    clz r2, r8
    rsb r2, r2, #32
    mov r3, #0
    sub r1, r11, #8
    cmp r5, #0
    beq .Lstaged
.Larrays:
    clz r6, r5
    rsb r6, r6, #31
    cmp r6, #16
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
    cmp lr, r6
    bhi .Ldraw_bad
    add r6, r3, r2
    sub r6, r6, #1
    mla r6, r9, r6, r8
    sub r6, r6, #1
    adds r6, r7, r6
    bcs .Ldraw_bad
    mla r7, r9, r3, r7
    check_cache r7, r6, r10, lr, 324, 328, 332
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
