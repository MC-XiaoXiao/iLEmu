/* SPDX-License-Identifier: GPL-3.0-or-later */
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
.equ index_page2, 496
.equ index_page3, 500
.equ vertex_pages, 504
.equ scratch_stack_page, 516
.equ linked_programs, 520
.equ header_size, 648
.equ slot_count, 27
.equ draw_arrays, 74
.equ draw_elements, draw_arrays + 1
.equ ring_size, 65536
.equ page_size, 4096
.equ max_vertices, 64
.equ max_indices, 256
.equ max_snapshot, 3584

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
    \emit BindFramebufferOES, 67, 2
    \emit BindRenderbuffer, 68, 2
    \emit BindRenderbufferOES, 69, 2
    \emit Uniform1iv, 70, v1
    \emit Uniform2iv, 71, v2
    \emit Uniform3iv, 72, v3
    \emit Uniform4iv, 73, v4
    \emit DrawArrays, 74, draw
    \emit DrawElements, 75, draw
.endm

#include "gles_guest_entry.inc"

.macro registers count
gles_enqueue_\count:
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
    mov r7, #0
    b .Lbegin

gles_enqueue_5:
    add r6, sp, #24
    mov r5, #24
    mov r7, #4
    b .Lbegin

gles_enqueue_6:
    add r6, sp, #24
    mov r5, #28
    mov r7, #8
    b .Lbegin

/* Replace the final pointer with inline floats. Keep count and transpose
   in the record so direct and queued setters see the same argument layout. */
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
    mov r6, r0
    mov r5, #68
    mov r7, #64
    b .Lbegin

gles_enqueue_env:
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
    cmp ip, #63
    cmphs r8, #0
    beq .Lfallback              /* extensions require mode 2 */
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
    cmp ip, #70
    bhs .Luniform
    sub r8, ip, #57
    cmp r8, #6
    bls .Luniform
    cmn r0, #1
    bne .Lprobe
    sub r8, ip, #52
    cmp r8, #2
    bls .Lscalar_noop
    sub r8, ip, #64
    cmp r8, #1
    bhi .Lprobe
.Lscalar_noop:
    ldr r8, [r4, #has_program]
    cmp r8, #1
    beq .Lnoop
    b .Lfallback
.Luniform:
    /* The one-page setter ABI only accepts one value at a valid location.
       Keep no-op elision and batched records in the extended queue. */
    ldr r8, [r4, #enabled]
    cmp r8, #1
    bne .Luniform_program
    cmp r0, #0
    blt .Lfallback
    cmp r1, #1
    bne .Lfallback
.Luniform_program:
    ldr r8, [r4, #has_program]
    cmp r8, #1
    bne .Lfallback
    cmn r0, #1
    beq .Lnoop
    cmp r0, #0
    blt .Lfallback
    cmp r1, #0
    beq .Lnoop
    cmp r1, #128
    bhi .Lfallback
    mul r7, r1, r7
    cmp r7, #512
    bhi .Lfallback
    sub r8, ip, #61
    cmp r8, #2
    movhi r6, r2
    addhi r5, r7, #12
    bhi .Lprobe
    cmp r2, #0
    bne .Lfallback
    mov r6, r3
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

    cmp ip, #draw_arrays
    blo .Lsetter
    ldr r9, [r4, #draws]
    cmp r9, #1
    ldreq r9, [r4, #generation]
    cmpeq r9, r10
    bne .Lunlock_fallback
    b .Lrecord
.Lsetter:
    /* Bit zero is always clear. Unknown names require host validation. */
    cmp ip, #44
    bne .Lrecord
    ldr r6, [r4, #enabled]
    cmp r6, #1
    bne .Llookup
    cmp r0, #0
    streq r0, [r4, #has_program]
    b .Lrecord
.Llookup:
    mov r6, #0
    cmp r0, #1024
    bhs .Lprogram
    add r9, r4, #linked_programs
    mov r6, r0, lsr #5
    ldr r6, [r9, r6, lsl #2]
    and r9, r0, #31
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
    moveq r5, #16
    cmp r5, #1
    moveq r5, #18
    cmp r5, #2
    ldreq r5, [r4, #texture_slot]
    cmp r0, #2
    blo .Luncertain
    cmp r5, #18
    bne .Lpointer
    cmp r0, #4
    bne .Luncertain
    b .Lpointer
.Lnormal:
    mov r5, #17
    mov r3, r2
    mov r2, r1
    mov r1, r0
    mov r0, #3
    b .Lpointer
.Lattrib:
    cmp r0, #16
    bhs .Luncertain
    mov r5, r0
    mov r0, r1
    mov r1, r2
    sub r6, r8, #8              /* use the recorded stack arguments */
    ldm r6, {r2,r3}
.Lpointer:
    cmp r5, #27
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
    cmp r5, #16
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
    cmp r5, #16
    blo .Lwidth
    cmp r5, #18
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
    addlo r5, r5, #19
    strlo r5, [r4, #texture_slot]
    b .Lpublish
.Lattrib_enable:
    cmp r0, #16
    bhs .Luncertain
    mov r5, r0
    b .Lenable_array
.Lclient_enable:
    sub r5, r0, #0x8000
    sub r5, r5, #0x74
    cmp r5, #2
    addls r5, r5, #16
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

#include "gles_guest_draw.inc"
