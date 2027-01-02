/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

// Shared by the C layout checks and the ARM loads.
#define TS_SEQ 0
#define TS_ENABLED 4
#define TS_ALLOW_COPYOUT 8
#define TS_PID 12
#define TS_UID 16
#define TS_EUID 20
#define TS_GID 24
#define TS_EGID 28
#define TS_KDEBUG 32
#define TS_TOD 36
#define TS_FREQUENCY 40
#define TS_WHOLE 44
#define TS_HIGH 48
#define TS_LOW 52
#define TS_BOOT 56
#define TS_WALL 64
#define TS_TICKS 72
#define TS_NS 80
#define TS_STUB 88
#define TS_SVC 132
#define TS_TAIL 176

#ifndef __ASSEMBLER__
#include <linux/memfd.h>

typedef struct {
    volatile uint32_t seq;
    uint32_t enabled, allow_copyout_tod;
    uint32_t pid, uid, euid, gid, egid, kdebug_disabled, register_timeofday;
    uint32_t frequency, scale_whole, scale_high, scale_low;
    uint64_t boot_host_ns, wall_offset_ns, anchor_ticks, anchor_ns;
    uint32_t stub_pc[ILEMU_A32_TRAMP_COUNT];
    uint32_t stub_svc_offset[ILEMU_A32_TRAMP_COUNT];
    uint32_t stub_tail_offset[ILEMU_A32_TRAMP_COUNT];
} IlemuA32TrampolineState;

#define CHECK_OFFSET(member, offset) \
    _Static_assert(offsetof(IlemuA32TrampolineState, member) == offset, #member)
CHECK_OFFSET(seq, TS_SEQ);
CHECK_OFFSET(enabled, TS_ENABLED);
CHECK_OFFSET(allow_copyout_tod, TS_ALLOW_COPYOUT);
CHECK_OFFSET(pid, TS_PID);
CHECK_OFFSET(uid, TS_UID);
CHECK_OFFSET(euid, TS_EUID);
CHECK_OFFSET(gid, TS_GID);
CHECK_OFFSET(egid, TS_EGID);
CHECK_OFFSET(kdebug_disabled, TS_KDEBUG);
CHECK_OFFSET(register_timeofday, TS_TOD);
CHECK_OFFSET(frequency, TS_FREQUENCY);
CHECK_OFFSET(scale_whole, TS_WHOLE);
CHECK_OFFSET(scale_high, TS_HIGH);
CHECK_OFFSET(scale_low, TS_LOW);
CHECK_OFFSET(boot_host_ns, TS_BOOT);
CHECK_OFFSET(wall_offset_ns, TS_WALL);
CHECK_OFFSET(anchor_ticks, TS_TICKS);
CHECK_OFFSET(anchor_ns, TS_NS);
CHECK_OFFSET(stub_pc, TS_STUB);
CHECK_OFFSET(stub_svc_offset, TS_SVC);
CHECK_OFFSET(stub_tail_offset, TS_TAIL);
#undef CHECK_OFFSET
_Static_assert(sizeof(IlemuA32TrampolineState) <= ILEMU_A32_PAGE_SIZE, "state page");
_Static_assert(sizeof(IlemuA32FastTrapSpec) == 8, "wire trap");
_Static_assert(ILEMU_TIMEOFDAY_REGISTERS == 1, "register ABI");

static const IlemuA32TrampolineState *trampoline_ro;
static IlemuA32TrampolineState *trampoline_rw;
static uint32_t trampoline_busy;
_Alignas(ILEMU_A32_PAGE_SIZE) __attribute__((visibility("hidden"))) struct {
    uintptr_t ro;
    unsigned char pad[ILEMU_A32_PAGE_SIZE - sizeof(uintptr_t)];
} trampoline_ro_anchor;

static void prepare_trampolines(void)
{
    const int fd = syscall(__NR_memfd_create, "ilemu_tramp", MFD_CLOEXEC);
    if (fd < 0)
        return;
    const size_t size = ILEMU_A32_PAGE_SIZE;
    if (ftruncate(fd, size)) {
        close(fd);
        return;
    }
    void *ro = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
    void *rw = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    trampoline_ro_anchor.ro = (uintptr_t)ro;
    if (ro == MAP_FAILED || rw == MAP_FAILED || mprotect(&trampoline_ro_anchor, size, PROT_READ)) {
        if (ro != MAP_FAILED)
            munmap(ro, size);
        if (rw != MAP_FAILED)
            munmap(rw, size);
        trampoline_ro_anchor.ro = 0;
        return;
    }
    trampoline_ro = ro;
    trampoline_rw = rw;
    trampoline_rw->allow_copyout_tod = 1;
    trampoline_rw->frequency = runner_frequency;
    trampoline_rw->scale_whole = runner_tick_scale.whole;
    trampoline_rw->scale_high = runner_tick_scale.high;
    trampoline_rw->scale_low = runner_tick_scale.low;
}

static void trampoline_lock(void)
{
    while (__atomic_exchange_n(&trampoline_busy, 1, __ATOMIC_ACQUIRE))
        __asm__ volatile("yield");
}

static void trampoline_unlock(void)
{
    __atomic_store_n(&trampoline_busy, 0, __ATOMIC_RELEASE);
}

static void trampoline_write_begin(void)
{
    trampoline_lock();
    ++trampoline_rw->seq;
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

static void trampoline_write_end(void)
{
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ++trampoline_rw->seq;
    trampoline_unlock();
}

// The watchdog keeps its raw kernel clock. Guest readers share one origin,
// including the slow SVC that renews an expired counter sample.
static uint64_t extrapolated_ns(uint64_t ticks)
{
    const uint64_t elapsed = ticks - trampoline_rw->anchor_ticks;
    const uint32_t lo = (uint32_t)elapsed, hi = (uint32_t)(elapsed >> 32);
    const struct TickScale s = runner_tick_scale;
    // High half of elapsed * fraction, also for gaps longer than 2^32 ticks.
    const uint64_t mid = ((uint64_t)lo * s.low >> 32) + (uint64_t)hi * s.low;
    const uint64_t upper = (uint64_t)lo * s.high + (uint32_t)mid;
    return trampoline_rw->anchor_ns + elapsed * s.whole + (uint64_t)hi * s.high +
        (mid >> 32) + (upper >> 32);
}

static void publish_trampoline_clock(uint64_t ticks, uint64_t ns)
{
    trampoline_write_begin();
    if (ticks > trampoline_rw->anchor_ticks) {
        if (trampoline_rw->anchor_ticks) {
            uint64_t old = extrapolated_ns(ticks);
            // A reader can still use the previous origin after the sample
            // midpoint. Round an overlapping projection up to keep its carry.
            const uint64_t delta = ticks - trampoline_rw->anchor_ticks;
            if (delta < runner_frequency &&
                (old - trampoline_rw->anchor_ns) * runner_frequency != delta * 1000000000U)
                ++old;
            if (ns < old)
                ns = old;
        }
        if (ns < shared_guest_monotonic_ns)
            ns = shared_guest_monotonic_ns;
        shared_guest_monotonic_ns = ns;
        trampoline_rw->anchor_ticks = ticks;
        trampoline_rw->anchor_ns = ns;
    }
    trampoline_write_end();
}

static bool trampoline_clock(uint64_t *now, bool sampled)
{
    trampoline_lock();
    __asm__ volatile("isb" ::: "memory");
    const uint64_t ticks = runner_cntvct();
    const uint64_t anchor = trampoline_rw->anchor_ticks;
    const bool fresh = anchor && ticks - anchor < runner_frequency;
    if (fresh || sampled) {
        uint64_t value = fresh ? trampoline_rw->anchor_ns +
            tick_nanoseconds((uint32_t)(ticks - anchor), runner_tick_scale) : *now;
        if (!fresh && anchor && ticks >= anchor) {
            const uint64_t old = extrapolated_ns(ticks);
            if (value < old)
                value = old;
        }
        if (value > shared_guest_monotonic_ns)
            shared_guest_monotonic_ns = value;
        *now = shared_guest_monotonic_ns;
    }
    trampoline_unlock();
    return fresh || sampled;
}

// Return whether the first guest clock sample still needs seeding.
static bool trampoline_view(const IlemuKernelView *view)
{
    IlemuA32TrampolineState *state = trampoline_rw;
    trampoline_write_begin();
    state->pid = view->pid;
    state->uid = view->uid;
    state->euid = view->euid;
    state->gid = view->gid;
    state->egid = view->egid;
    state->kdebug_disabled = view->kdebug_disabled;
    state->register_timeofday = view->register_timeofday;
    state->boot_host_ns = view->boot_host_ns;
    state->wall_offset_ns = view->wall_offset_ns;
    state->enabled = 1;
    const bool seed = !state->anchor_ticks;
    trampoline_write_end();
    return seed;
}

// Text order also identifies the interrupted function between entry points.
#define TRAMPOLINES(X) \
    X(MACH_ABSOLUTE_TIME, mach_absolute_time, 0) \
    X(GETTIMEOFDAY_REG, gettimeofday_reg, 1) \
    X(KDEBUG_TRACE, kdebug_trace, 2) \
    X(KDEBUG_TRACE_10, kdebug_trace_10, 3) \
    X(GETTID, gettid, 4) \
    X(GETUID, getuid, 5) \
    X(GETEUID, geteuid, 6) \
    X(GETGID, getgid, 7) \
    X(GETEGID, getegid, 8) \
    X(ISSETUGID, issetugid, 9) \
    X(MACH_ABSOLUTE_TIME_ALT, mach_absolute_time_alt, 10)
#define DECLARE(kind, name, index) \
    _Static_assert(ILEMU_A32_TRAMP_##kind == index, "assembly index"); \
    extern const unsigned char runner_tramp_##name[], runner_tramp_return_##name[];
TRAMPOLINES(DECLARE)
#undef DECLARE
#define ENTRY(kind, name, index) [index] = (uintptr_t)runner_tramp_##name,
static const IlemuA32TrampolineTable trampoline_table = { { TRAMPOLINES(ENTRY) } };
#undef ENTRY
#define RETURN_PC(kind, name, index) [index] = (uintptr_t)runner_tramp_return_##name,
static const uintptr_t trampoline_returns[] = { TRAMPOLINES(RETURN_PC) };
#undef RETURN_PC
#undef TRAMPOLINES

static void set_fast_traps(const IlemuA32FastTrapSpec *sites, size_t count)
{
    trampoline_write_begin();
    for (unsigned i = 0; i < ILEMU_A32_TRAMP_COUNT; ++i)
        trampoline_rw->stub_pc[i] = 0;
    if (!sites)
        trampoline_rw->enabled = 0;
    for (size_t i = 0; i < count; ++i) {
        const unsigned kind = sites[i].kind;
        if (kind >= ILEMU_A32_TRAMP_COUNT)
            finish(1);
        trampoline_rw->stub_pc[kind] = sites[i].stub_pc;
        trampoline_rw->stub_svc_offset[kind] = sites[i].svc_offset;
        trampoline_rw->stub_tail_offset[kind] = sites[i].tail_offset;
    }
    trampoline_write_end();
}

extern const unsigned char runner_trampoline_start[], runner_trampoline_end[];
extern const unsigned char runner_mach_push_after[], runner_mach_pop_after[];
extern const unsigned char runner_mach_alt_push_after[], runner_mach_alt_pop_after[];
extern const unsigned char runner_tod_push_after[], runner_tod_skip_after[], runner_tod_pop_after[];
extern const unsigned char runner_tod_restore[], runner_tod_restore_after[];
extern const unsigned char runner_kdebug_push_after[], runner_kdebug_10_push_after[];

static void unwind_r4_r7(mcontext_t *context)
{
    __builtin_memcpy_inline(&context->arm_r4, (const void *)(uintptr_t)context->arm_sp, 16);
    context->arm_sp += 16;
}

static bool translate_trampoline(mcontext_t *context, bool svc)
{
    const uintptr_t pc = context->arm_pc;
    if (pc < (uintptr_t)runner_trampoline_start || pc >= (uintptr_t)runner_trampoline_end)
        return false;
    unsigned kind = ILEMU_A32_TRAMP_COUNT - 1;
    while (kind && pc < trampoline_table.entry_pc[kind])
        --kind;
    if (!trampoline_rw || !trampoline_rw->stub_pc[kind])
        finish(1);
    context->arm_cpsr &= ~THUMB;
    context->arm_pc = trampoline_rw->stub_pc[kind];
    if (svc && pc == trampoline_returns[kind]) {
        context->arm_pc += trampoline_rw->stub_svc_offset[kind] + 4U;
        return true;
    }
    if ((pc >= (uintptr_t)runner_mach_push_after && pc < (uintptr_t)runner_mach_pop_after) ||
        (pc >= (uintptr_t)runner_mach_alt_push_after && pc < (uintptr_t)runner_mach_alt_pop_after)) {
        unwind_r4_r7(context);
    } else if ((pc >= (uintptr_t)runner_tod_push_after && pc < (uintptr_t)runner_tod_skip_after) ||
               (pc >= (uintptr_t)runner_tod_restore && pc < (uintptr_t)runner_tod_restore_after)) {
        __builtin_memcpy_inline(&context->arm_r0, (const void *)(uintptr_t)context->arm_sp, 32);
        context->arm_sp += 32;
    } else if (pc >= (uintptr_t)runner_tod_skip_after && pc < (uintptr_t)runner_tod_restore) {
        context->arm_r0 = context->arm_r3;
        context->arm_r1 = context->arm_r2;
        if (pc < (uintptr_t)runner_tod_pop_after)
            unwind_r4_r7(context);
    } else if ((kind == ILEMU_A32_TRAMP_KDEBUG_TRACE && pc >= (uintptr_t)runner_kdebug_push_after) ||
               (kind == ILEMU_A32_TRAMP_KDEBUG_TRACE_10 && pc >= (uintptr_t)runner_kdebug_10_push_after)) {
        __builtin_memcpy_inline(&context->arm_r4, (const void *)(uintptr_t)context->arm_sp, 8);
        context->arm_sp += 8;
    }
    return false;
}
#endif
