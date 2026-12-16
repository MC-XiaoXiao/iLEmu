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
.equ header_size, 32
.equ page_size, 4096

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
.endm

.macro entry name, opcode, kind
    .word .L\name - .Lblob, .L\name\()_fallback - .Lblob
.endm
.Lblob:
    commands entry

.macro trampoline name, opcode, kind
.L\name:
    .ifc \kind,6
    /* A bad stack cannot be used to save registers. */
    adr ip, .L\name\()_fallback
    cmp sp, #0x10000
    bxlo ip
    tst sp, #3
    bxne ip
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

gles_enqueue_6:
    push {r4-r9}
    add r6, sp, #24
    mov r5, #28
    mov r7, #8
    b .Lbegin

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
    cmp r8, #1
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
    bne .Lfallback
    mov r9, #1
    strex r4, r9, [r8]
    cmp r4, #0
    bne .Lfallback
    sub r4, r8, #publication_busy
    ldr r8, [r4, #write_offset]
    cmp r8, #header_size
    blo .Lunlock_fallback
    tst r8, #3
    bne .Lunlock_fallback
    rsb r9, r5, #page_size
    cmp r8, r9
    bhi .Lunlock_fallback

    add r9, r8, r5
    add r8, r4, r8
    orr ip, r5, ip, lsl #16
    str ip, [r8], #4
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
    beq .Lpublish
.Lcopy:
    ldr ip, [r6], #4
    str ip, [r8], #4
    subs r7, r7, #4
    bne .Lcopy
.Lpublish:
    str r9, [r4, #write_offset]
    mov ip, #0
    str ip, [r4, #publication_busy]
    pop {r4-r9}
    bx lr

.Lunlock_fallback:
    mov r9, #0
    str r9, [r4, #publication_busy]
.Lfallback:
    bic r4, pc, #0xff
    bic r4, r4, #0xf00
    add r5, r4, ip, lsl #3
    ldr ip, [r5, #4]
    add ip, r4, ip
    pop {r4-r9}
    bx ip

.section .note.GNU-stack,"",%progbits
