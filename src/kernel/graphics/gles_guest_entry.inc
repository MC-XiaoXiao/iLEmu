/* SPDX-License-Identifier: GPL-3.0-or-later */
.macro entry name, opcode, kind
    .word .L\name - .Lblob, .L\name\()_fallback - .Lblob
.endm
/* PC-relative offsets remain valid across page boundaries. The GLI
   image places its writable ring immediately after the rounded text. */
.macro blob_address reg, offset
    ldr \reg, 1f
    add \reg, pc, \reg
    b 2f
1:  .word \offset - (1b - .Lblob)
2:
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
    b .Lentry
.L\name\()_fallback:
    svc #0
.endm
    commands trampoline

/* Dispatch after one shared stack check. The byte table holds word
   offsets from the first handler, leaving ip intact for SVC fallback. */
.macro kind_offset name, opcode, kind
    .byte (gles_enqueue_\kind - .Lhandlers) / 4
.endm
.Lkinds:
    commands kind_offset
.p2align 2
.Lentry:
    cmp sp, #0x10000
    blo .Lbad_stack
    cmn sp, #12
    bcs .Lbad_stack
    tst sp, #3
    bne .Lbad_stack
    tst sp, #0xfc0               /* all saved registers stay on this page */
    beq .Lbad_stack
    push {r4-r9}
    adr r4, .Lkinds
    ldrb r5, [r4, ip]
    add pc, pc, r5, lsl #2
    nop
.Lhandlers:
