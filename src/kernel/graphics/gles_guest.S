/* SPDX-License-Identifier: MPL-2.0 */
.syntax unified
.arch armv6
.arm
.text
.p2align 2

.equ owner_tls, 0
.equ owner_stack_page, 4
.equ enabled, 8
.equ publication_busy, 12
.equ write_offset, 16
.equ has_program, 20
.equ draws, 24
.equ arrays, 28
.equ buffered, 32
.equ array_buffer, 36
.equ element_buffer, 40
.equ texture_slot, 44
.equ texture_limit, 48
.equ index_page, 52
.equ generation, 56
.equ vertex_array, 60
.equ slots, 64
.equ header_size, 368
.equ ring_size, 32768
.equ page_size, 4096
.equ max_vertices, 16
.equ max_indices, 64
.equ max_snapshot, (44 * max_vertices + 2 * max_indices)

/* Opcode order must match the host command table. */
.macro commands emit
    \emit LoadIdentity, 0, 0
    \emit PushMatrix, 1, 0
    \emit PopMatrix, 2, 0
    \emit ActiveTexture, 3, 1
    \emit ClientActiveTexture, 4, 1
    \emit Enable, 5, 1
    \emit Disable, 6, 1
    \emit MatrixMode, 7, 1
    \emit DepthMask, 8, 1
    \emit FrontFace, 9, 1
    \emit CullFace, 10, 1
    \emit EnableClientState, 11, 1
    \emit DisableClientState, 12, 1
    \emit BindTexture, 13, 2
    \emit BlendFunc, 14, 2
    \emit PixelStorei, 15, 2
    \emit BindBuffer, 16, 2
    \emit AlphaFunc, 17, 2
    \emit Translatef, 18, 3
    \emit Scalef, 19, 3
    \emit TexParameteri, 20, 3
    \emit TexParameterf, 21, 3
    \emit TexEnvi, 22, 3
    \emit TexEnvf, 23, 3
    \emit NormalPointer, 24, 3
    \emit Rotatef, 25, 4
    \emit ClearColor, 26, 4
    \emit Viewport, 27, 4
    \emit Scissor, 28, 4
    \emit ColorMask, 29, 4
    \emit Color4f, 30, 4
    \emit Color4ub, 31, 4
    \emit VertexPointer, 32, 4
    \emit ColorPointer, 33, 4
    \emit TexCoordPointer, 34, 4
    \emit Orthof, 35, 6
    \emit Frustumf, 36, 6
    \emit LoadMatrixf, 37, matrix
    \emit MultMatrixf, 38, matrix
    \emit TexEnvfv, 39, env
    \emit LineWidth, 40, 1
    \emit StencilMask, 41, 1
    \emit BlendEquationOES, 42, 1
    \emit DepthFunc, 43, 1
    \emit UseProgram, 44, 1
    \emit EnableVertexAttribArray, 45, 1
    \emit DisableVertexAttribArray, 46, 1
    \emit BlendEquation, 47, 1
    \emit BlendEquationSeparate, 48, 2
    \emit BlendEquationSeparateOES, 49, 2
    \emit BlendFuncSeparate, 50, 4
    \emit BlendFuncSeparateOES, 51, 4
    \emit Uniform1i, 52, 2
    \emit Uniform1f, 53, 2
    \emit Uniform4f, 54, 5
    \emit VertexAttribPointer, 55, 6
    \emit VertexAttrib4f, 56, 5
    \emit Uniform1fv, 57, v1
    \emit Uniform2fv, 58, v2
    \emit Uniform3fv, 59, v3
    \emit Uniform4fv, 60, v4
    \emit UniformMatrix3fv, 61, m3
    \emit UniformMatrix4fv, 62, m4
    \emit UniformMatrix2fv, 63, m2
    \emit Uniform2f, 64, 3
    \emit Uniform3f, 65, 4
    \emit BindFramebuffer, 66, 2
    \emit DrawArrays, 67, draw
    \emit DrawElements, 68, draw
.endm

.macro entry name, opcode, kind
    .word .L\name - .Lblob, .L\name\()_fallback - .Lblob
.endm
.Lblob:
    commands entry

.macro check_stack name
    /* A bad stack cannot be used to save registers. */
    adr ip, .L\name\()_fallback
    cmp sp, #0x10000
    bxlo ip
    tst sp, #3
    bxne ip
.endm

.macro trampoline name, opcode, kind
.L\name:
    .ifc \kind,5
    check_stack \name
    .endif
    .ifc \kind,6
    check_stack \name
    .endif
    .ifc \kind,draw
    check_stack \name
    mov ip, sp, lsl #20
    cmp ip, #(56 << 20)
    blo .L\name\()_fallback
    .endif
    mov ip, #\opcode
    b gles_enqueue_\kind
.L\name\()_fallback:
    svc #0
.endm
    commands trampoline

/* Keep ip as the opcode until no fallback is possible. r5 is the
   record size, r6 the optional source, r7 the number of copied bytes. */
.macro registers count
gles_enqueue_\count:
    push {r4-r9}
    mov r5, #(4 + 4 * \count)
    mov r7, #0
    b .Lbegin
.endm
    registers 0
    registers 1
    registers 2
    registers 3
    registers 4

gles_enqueue_draw:
    push {r4-r9}
    mov r7, #0
    b .Lbegin

gles_enqueue_5:
    push {r4-r9}
    add r6, sp, #24
    mov r5, #24
    mov r7, #4
    b .Lbegin

gles_enqueue_6:
    push {r4-r9}
    add r6, sp, #24
    mov r5, #28
    mov r7, #8
    b .Lbegin

/* Replace the final pointer with inline floats. Keep count and transpose
   in the record so direct and queued setters see the same argument layout. */
.macro uniform kind, bytes, matrix
gles_enqueue_\kind:
    push {r4-r9}
    cmp r0, #0
    blt .Lfallback
    cmp r1, #1
    bne .Lfallback
    .if \matrix
    cmp r2, #0
    bne .Lfallback
    mov r6, r3
    mov r5, #(16 + \bytes)
    .else
    mov r6, r2
    mov r5, #(12 + \bytes)
    .endif
    mov r7, #\bytes
    b .Lbegin
.endm
    uniform v1, 4, 0
    uniform v2, 8, 0
    uniform v3, 12, 0
    uniform v4, 16, 0
    uniform m2, 16, 1
    uniform m3, 36, 1
    uniform m4, 64, 1

gles_enqueue_matrix:
    push {r4-r9}
    mov r6, r0
    mov r5, #68
    mov r7, #64
    b .Lbegin

gles_enqueue_env:
    push {r4-r9}
    mov r6, r2
    sub r5, r1, #0x2200
    cmp r5, #1
    moveq r7, #16
    movne r7, #4
    add r5, r7, #12

.Lbegin:
    bic r4, pc, #0xff
    bic r4, r4, #0xf00
    add r4, r4, #page_size
    ldr r8, [r4, #enabled]
    sub r8, r8, #1
    cmp r8, #1
    bhi .Lfallback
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
    cmp ip, #67
    bhs .Ldraw
    /* Only opcodes 57..63 dereference uniform pointers. */
    sub r8, ip, #57
    cmp r8, #6
    bhi .Lprobe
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
    /* At most 64 bytes can touch two pages. Fault before taking the lock. */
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
    /* A GLI transition can retire us between the probe and the lock. */
    /* Mode 1 is the original one-page setter queue. Mode 2 also owns
       the array shadow and the remaining pages of the draw ring. */
    ldr r9, [r4, #enabled]
    ldr r8, [r4, #write_offset]
    tst r8, #3
    bne .Lunlock_fallback
    cmp r9, #2
    beq .Lextended
    cmp r9, #1
    bne .Lunlock_fallback
    cmp r8, #32
    blo .Lunlock_fallback
    cmp ip, #63
    bhs .Lunlock_fallback
    rsb r9, r5, #page_size
    b .Lcapacity
.Lextended:
    cmp r8, #header_size
    blo .Lunlock_fallback
    rsb r9, r5, #ring_size
.Lcapacity:
    cmp r8, r9
    bhi .Lunlock_fallback

    cmp ip, #67
    blo .Lsetter
    ldr r9, [r4, #draws]
    cmp r9, #1
    ldreq r9, [r4, #generation]
    cmpeq r9, r10
    bne .Lunlock_fallback
    b .Lrecord
.Lsetter:
    /* UseProgram(0) unbinds immediately. Only the host can confirm a bind. */
    cmp ip, #44
    cmpeq r0, #0
    streq r0, [r4, #has_program]
.Lrecord:
    add r9, r8, r5
    add r8, r4, r8
    orr r5, r5, ip, lsl #16
    str r5, [r8], #4
    bic r5, r5, #0xff0000
    sub r5, r5, r7
    cmp r5, #8
    strhs r0, [r8], #4
    cmp r5, #12
    strhs r1, [r8], #4
    cmp r5, #16
    strhs r2, [r8], #4
    cmp r5, #20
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
    cmp ip, #67
    blo .Lshadow
.Lpublish:
    str r9, [r4, #write_offset]
    mov r5, #0
    str r5, [r4, #publication_busy]
    cmp ip, #67
    movhs sp, r11
    pophs {r0-r3,r10,r11,ip,lr}
    pop {r4-r9}
    bx lr

.Lunlock_fallback:
    mov r9, #0
    str r9, [r4, #publication_busy]
.Llock_fallback:
    cmp ip, #67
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
    cmp ip, #16
    beq .Lbind
    cmp ip, #4
    beq .Ltexture
    cmp ip, #45
    cmpne ip, #46
    beq .Lattrib_enable
    cmp ip, #11
    cmpne ip, #12
    beq .Lclient_enable
    cmp ip, #55
    beq .Lattrib
    cmp ip, #24
    beq .Lnormal
    sub r5, ip, #32
    cmp r5, #2
    bhi .Lpublish
    cmp r5, #0
    moveq r5, #8
    cmp r5, #1
    moveq r5, #10
    cmp r5, #2
    ldreq r5, [r4, #texture_slot]
    cmp r0, #2
    blo .Luncertain
    cmp r5, #10
    bne .Lpointer
    cmp r0, #4
    bne .Luncertain
    b .Lpointer
.Lnormal:
    mov r5, #9
    mov r3, r2
    mov r2, r1
    mov r1, r0
    mov r0, #3
    b .Lpointer
.Lattrib:
    cmp r0, #8
    bhs .Luncertain
    mov r5, r0
    mov r0, r1
    mov r1, r2
    sub r6, r8, #8              /* use the recorded stack arguments */
    ldm r6, {r2,r3}
.Lpointer:
    cmp r5, #19
    bhs .Luncertain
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
    cmp r5, #8
    bhs .Luncertain
.Lshort:
    tst r0, #1                  /* two or four components */
    bne .Luncertain
    lsl r0, r0, #1
    b .Lwidth
.Lbyte:
    cmp r6, #1                  /* four UNSIGNED_BYTE components */
    cmpeq r0, #4
    bne .Luncertain
    cmp r5, #8
    blo .Lwidth
    cmp r5, #10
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
.Ltexture:
    sub r5, r0, #0x8400
    sub r5, r5, #0xc0
    ldr r6, [r4, #texture_limit]
    cmp r5, r6
    addlo r5, r5, #11
    strlo r5, [r4, #texture_slot]
    b .Lpublish
.Lattrib_enable:
    cmp r0, #8
    bhs .Luncertain
    mov r5, r0
    b .Lenable_array
.Lclient_enable:
    sub r5, r0, #0x8000
    sub r5, r5, #0x74
    cmp r5, #2
    addls r5, r5, #8
    bls .Lenable_array
    cmp r5, #4
    bne .Luncertain
    ldr r5, [r4, #texture_slot]
.Lenable_array:
    mov r6, #1
    mov r6, r6, lsl r5
    ldr r7, [r4, #arrays]
    cmp ip, #11
    cmpne ip, #45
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
    cmp r0, #6
    bhi .Lfallback
    cmp r1, #0
    blt .Lfallback
    push {r0-r3,r10,r11,ip,lr}
    mov r11, sp
    ldr r10, [r4, #generation]
    ldr r5, [r4, #arrays]
    cmp r5, #0
    beq .Ldraw_bad
    ldr r6, [r4, #buffered]      /* latched at pointer definition */
    bic r5, r5, r6
    cmp ip, #68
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
    bne .Ldraw_bad
    ldr r8, [r4, #element_buffer]
    cmp r8, #0
    beq .Lclient
    cmp r5, #0                   /* EBO indices are opaque in the guest */
    bne .Ldraw_bad
    mov r5, #20
    b .Llock

.Lclient:
    /* Use only the space available in this stack page. Keep eight bytes
       above the payload for generation and alignment. */
    mov r8, sp, lsl #20
    mov r8, r8, lsr #20
    cmp r8, #(16 + max_snapshot + 8)
    movhi r8, #(16 + max_snapshot + 8)
    cmp r8, #(16 + 8)
    blo .Ldraw_bad
    sub sp, sp, r8
    stm sp, {r0-r3}
    str r10, [r11, #-4]
    cmp ip, #68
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
    check_pages r3, r7, r8, r9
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
    cmp r6, #19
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
    check_pages r7, r6, r10, lr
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
