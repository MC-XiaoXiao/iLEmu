/* SPDX-License-Identifier: GPL-3.0-or-later */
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
#define GLI_CONTEXT_FIRST
.equ index_page3, 320
.equ vertex_pages, 324
.equ scratch_stack_page, 464
.equ header_size, 468
.equ slot_count, 16
.equ draw_arrays, 93
.equ draw_elements, draw_arrays + 1
.equ ring_size, 65536
.equ page_size, 4096
.equ max_vertices, 128
.equ max_indices, 512
.equ max_snapshot, 3584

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
    \emit Clear, 65, 1
    \emit LoadIdentity, 66, 0
    \emit PushMatrix, 67, 0
    \emit PopMatrix, 68, 0
    \emit ClientActiveTexture, 69, 1
    \emit MatrixMode, 70, 1
    \emit EnableClientState, 71, 1
    \emit DisableClientState, 72, 1
    \emit ShadeModel, 73, 1
    \emit AlphaFunc, 74, 2
    \emit Fogf, 75, 2
    \emit Hint, 76, 2
    \emit TexEnvi, 77, 3
    \emit TexEnvf, 78, 3
    \emit Translatef, 79, 3
    \emit Scalef, 80, 3
    \emit NormalPointer, 81, 3
    \emit Color4f, 82, 4
    \emit Color4ub, 83, 4
    \emit Rotatef, 84, 4
    \emit VertexPointer, 85, 4
    \emit ColorPointer, 86, 4
    \emit TexCoordPointer, 87, 4
    \emit Orthof, 88, 6
    \emit Frustumf, 89, 6
    \emit LoadMatrixf, 90, matrix
    \emit MultMatrixf, 91, matrix
    \emit Fogfv, 92, fog
    \emit DrawArrays, 93, draw
    \emit DrawElements, 94, draw
.endm
#include "gles_guest_entry.inc"

.macro registers count
gles_enqueue_\count:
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
    registers 0
    registers 1
    registers 2
    registers 3
    registers 4
    registers 5
    registers 6

gles_enqueue_draw:
    mov r7, #0
    b .Lbegin

.macro uniform kind, bytes
gles_enqueue_\kind:
    mov r7, #\bytes
    b .Lbegin
.endm
    uniform v1, 4
    uniform v2, 8
    uniform v3, 12
    uniform v4, 16
    uniform m2, 16
    uniform m3, 36
    uniform m4, 64

gles_enqueue_matrix:
    mov r6, r1
    mov r7, #64
    mov r5, #68
    b .Lbegin
gles_enqueue_fog:
    sub r8, r1, #0xb00
    cmp r8, #0x66               /* GL_FOG_COLOR */
    bne .Lfallback
    mov r6, r2
    mov r7, #16
    mov r5, #24
.Lbegin:
    blob_address r4, ((.Lend - .Lblob + page_size - 1) & -page_size)
    ldr r8, [r4, #enabled]
    cmp r8, #2
    bne .Lfallback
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
    cmp ip, #draw_arrays
    bhs .Ldraw
    cmp ip, #65                 /* Clear and fixed-function setters */
    bhs .Lprobe
    cmp ip, #54
    bhs .Luniform
    cmn r1, #1
    bne .Lprobe
    /* Scalar uniform opcodes are paired by component count. */
    sub r8, ip, #29
    cmp r8, #1
    bls .Lscalar_noop
    sub r8, ip, #36
    cmp r8, #1
    bls .Lscalar_noop
    sub r8, ip, #48
    cmp r8, #4
    bhi .Lprobe
    cmp ip, #50                 /* VertexAttrib4f */
    beq .Lprobe
.Lscalar_noop:
    ldr r8, [r4, #has_program]
    cmp r8, #1
    beq .Lnoop
    b .Lfallback
.Luniform:
    ldr r8, [r4, #has_program]
    cmp r8, #1
    bne .Lfallback
    cmn r1, #1
    beq .Lnoop
    cmp r1, #0
    blt .Lfallback
    cmp r2, #0
    beq .Lnoop
    cmp r2, #128
    bhi .Lfallback
    mul r7, r2, r7
    cmp r7, #512
    bhi .Lfallback
    cmp ip, #62
    movlo r6, r3
    addlo r5, r7, #12
    blo .Lprobe
    cmp r3, #0
    bne .Lfallback
    ldr r6, [sp, #24]
    add r5, r7, #16
.Lprobe:
    cmp r7, #0
    beq .Llock
    cmp r6, #0x10000
    blo .Lfallback
    tst r6, #3
    bne .Lfallback
    adds r8, r6, r7
    bcs .Lfallback
    /* At most 512 bytes can touch two pages. Fault before taking the lock. */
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
    cmp ip, #draw_arrays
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
    cmp ip, #draw_arrays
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

    cmp ip, #draw_arrays
    blo .Lsetter
    ldr r9, [r4, #draws]
    cmp r9, #1
    ldreq r9, [r4, #generation]
    cmpeq r9, r10
    bne .Lunlock_fallback
    b .Lrecord
.Lsetter:
    cmp ip, #65
    bne .Lprogram_check
    ldr r6, [r4, #draws]
    cmp r6, #0
    beq .Lunlock_fallback
    bics r6, r1, #0x4500
    bne .Lunlock_fallback
    b .Lrecord
.Lprogram_check:
    /* Bit zero is always clear. Unknown names require host validation. */
    cmp ip, #9
    bne .Lrecord
    mov r6, #0
    cmp r1, #1024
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
    cmp ip, #draw_arrays
    blo .Largs
    cmp r7, #0
    bne .Lcopy
    stm r8, {r0-r2}
    cmp ip, #draw_elements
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
    /* Only staged draws and inline data have >= 16 bytes. The setters
       that need r1-r3 for their shadow have at most 12 stack bytes. */
    cmp r7, #16
    blo .Lcopy_word
.Lcopy_block:
    ldmia r6!, {r0-r3}
    stmia r8!, {r0-r3}
    sub r7, r7, #16
    cmp r7, #16
    bhs .Lcopy_block
    cmp r7, #0
    beq .Lpublish
.Lcopy_word:
    ldr r5, [r6], #4
    str r5, [r8], #4
    subs r7, r7, #4
    bne .Lcopy_word
.Lupdate:
    ldr r5, [r4, #draws]
    cmp r5, #1
    bne .Lpublish
    cmp ip, #draw_arrays
    blo .Lshadow
.Lpublish:
    str r9, [r4, #write_offset]
    mov r5, #0
    str r5, [r4, #publication_busy]
    cmp ip, #draw_arrays
    movhs sp, r11
    pophs {r0-r3,r10,r11,ip,lr}
.Lnoop:
    pop {r4-r9}
    bx lr

.Lunlock_fallback:
    mov r9, #0
    str r9, [r4, #publication_busy]
.Llock_fallback:
    cmp ip, #draw_arrays
    bhs .Ldraw_bad
.Lfallback:
    blob_address r4, 0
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
    cmp r6, #4                  /* INT, UNSIGNED_INT, FLOAT or FIXED */
    cmpne r6, #5
    cmpne r6, #6
    cmpne r6, #12
    moveq r0, r0, lsl #2
    beq .Lwidth
    cmp r6, #2                  /* SHORT, UNSIGNED_SHORT or HALF_FLOAT */
    cmpne r6, #11
    beq .Lshort
    cmp r6, #3
    bne .Lbyte
.Lshort:
    lsl r0, r0, #1
    b .Lwidth
.Lbyte:
    cmp r6, #1                  /* BYTE or UNSIGNED_BYTE */
    bhi .Luncertain
.Lwidth:
    /* Non-word formats are valid in VBOs and disabled slots. Only the
       client copy loop needs word alignment, which it checks per draw. */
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

#include "gles_guest_draw.inc"
.text
.Lend:
