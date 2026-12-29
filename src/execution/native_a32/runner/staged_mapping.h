/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

// Caller holds vm_op_lock. The anonymous reservation stays inaccessible
// until every byte and the final non-executable permissions are installed.
static int stage_mapping(const IlemuA32Range *range, const uint8_t *data)
{
    const uint32_t base = range->address, size = range->size;
    if (size > ILEMU_A32_SLOT_EXTENSION)
        return EINVAL;
    const int prot = native_protection(range->protection);
    const unsigned flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE;
    long result = runner_syscall(__NR_mmap2, base, size, PROT_NONE, flags, -1, 0);
    if (syscall_error(result))
        return syscall_error(result);
    if ((uintptr_t)result != base) {
        if (CALL(__NR_munmap, result, size, 0) < 0)
            finish(1);
        return EADDRNOTAVAIL;
    }
    if (CALL(__NR_mprotect, staging_base, size, PROT_READ | PROT_WRITE) < 0)
        finish(1);
    for (uint32_t i = 0; i < size; i += ILEMU_A32_PAGE_SIZE)
        copy_page_bytes((void *)(staging_base + i), data + i);
    if ((prot & ~PROT_EXEC) != (PROT_READ | PROT_WRITE) &&
        CALL(__NR_mprotect, staging_base, size, prot & ~PROT_EXEC) < 0)
        finish(1);
    result = runner_syscall(__NR_mremap, staging_base, size, size,
                             MREMAP_FIXED | MREMAP_MAYMOVE, base, 0);
    if (syscall_error(result)) {
        // MREMAP_FIXED may already have removed some or all of the target.
        // Drop any surviving reservation while we still own vm_op_lock. The
        // NOREPLACE retry must not clobber a mapping made during lock handoff.
        int error = syscall_error(CALL(__NR_mprotect, staging_base, size, PROT_NONE));
        if (!error)
            error = syscall_error(CALL(__NR_munmap, base, size, 0));
        if (error)
            return error;
        vm_op_unlock();
        begin_quiesce();
        result = runner_syscall(__NR_mmap2, base, size, PROT_READ | PROT_WRITE, flags, -1, 0);
        error = syscall_error(result);
        if (!error && (uintptr_t)result != base) {
            CALL(__NR_munmap, result, size, 0);
            error = EADDRNOTAVAIL;
        }
        if (!error) {
            for (uint32_t i = 0; i < size; i += ILEMU_A32_PAGE_SIZE)
                copy_page_bytes((void *)(uintptr_t)(base + i), data + i);
            if (prot & PROT_EXEC)
                error = syscall_error(CALL(__ARM_NR_cacheflush, base, base + size, 0));
            if (!error && prot != (PROT_READ | PROT_WRITE))
                error = syscall_error(CALL(__NR_mprotect, base, size, prot));
            if (error)
                CALL(__NR_munmap, base, size, 0);
            else {
                fill_page_flags(&pages[base / ILEMU_A32_PAGE_SIZE], size / ILEMU_A32_PAGE_SIZE,
                                GUEST_MAPPED | range->protection);
                update_occupancy(base / ILEMU_A32_PAGE_SIZE, size / ILEMU_A32_PAGE_SIZE, true);
            }
        }
        end_quiesce();
        vm_op_lock();
        return error;
    }
    if ((uintptr_t)runner_syscall(__NR_mmap2, staging_base, size, PROT_NONE, flags, -1, 0) != staging_base)
        finish(1);
    if ((prot & PROT_EXEC) && (CALL(__ARM_NR_cacheflush, base, base + size, 0) < 0 ||
        CALL(__NR_mprotect, base, size, prot) < 0))
        finish(1);
    fill_page_flags(&pages[base / ILEMU_A32_PAGE_SIZE], size / ILEMU_A32_PAGE_SIZE, GUEST_MAPPED | range->protection);
    update_occupancy(base / ILEMU_A32_PAGE_SIZE, size / ILEMU_A32_PAGE_SIZE, true);
    return 0;
}
