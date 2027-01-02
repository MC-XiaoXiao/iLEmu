/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

// A dynamic-size memcpy can call libc with guest TLS installed.
static void copy_instruction(uint32_t pc, void *destination, bool halfword)
{
    if (halfword)
        __builtin_memcpy_inline(destination, (const void *)(uintptr_t)pc, 2);
    else
        __builtin_memcpy_inline(destination, (const void *)(uintptr_t)pc, 4);
}

static bool read_instruction(uint32_t pc, void *destination, bool halfword)
{
    const uint8_t flags = page_flags(pc);
    if (!(flags & ILEMU_A32_EXEC))
        return false;

    const uint32_t page = pc & ~(ILEMU_A32_PAGE_SIZE - 1);
    const int protection = native_protection(flags);
    const bool unreadable = !(flags & ILEMU_A32_READ);
    if (unreadable && CALL(__NR_mprotect, page, ILEMU_A32_PAGE_SIZE, protection | PROT_READ) < 0)
        return false;
    copy_instruction(pc, destination, halfword);
    if (unreadable && CALL(__NR_mprotect, page, ILEMU_A32_PAGE_SIZE, protection) < 0)
        finish(1);
    return true;
}

static bool capture_svc(IlemuA32RunResult *result)
{
    const bool thumb = (result->state.cpsr & THUMB) != 0;
    const uint32_t pc = result->state.regs[15] - (thumb ? 2 : 4);
    uint32_t instruction = 0;
    if (!read_instruction(pc, &instruction, thumb))
        return false;
    if (thumb ? (instruction & 0xff00u) != 0xdf00u : (instruction & 0x0f000000u) != 0x0f000000u)
        return false;

    result->reason = ILEMU_A32_SVC;
    result->exception_pc = pc;
    result->svc_immediate = instruction & (thumb ? 0xffu : 0xffffffu);
    return true;
}
