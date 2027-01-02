/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "run_exchange.h"
#include "exclusive_guard.h"
#include "thread_traps.h"
#include "watchdog.h"
#include "read_shadow.h"
#include "arm/condition.h"

#include <asm/unistd.h>
#include <dirent.h>
#include <errno.h>
#include <elf.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/ucontext.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#if !defined(__arm__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error The native runner requires little-endian ARM32.
#endif

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

enum {
    ENTER_SIGNAL = SIGUSR1,
    TIMEOUT_SIGNAL = SIGUSR2,
    THUMB = 1 << 5,
    USER_MODE = 0x10,
    FAULT_WRITE = 1 << 11,
    VFP_MAGIC = 0x56465001,
    GUEST_MAPPED = 32,
    GUEST_DATA_ALIAS = 64,
    GUEST_CANONICAL_PAGE = 128,
    CANONICAL_RW = GUEST_MAPPED | GUEST_CANONICAL_PAGE | ILEMU_A32_READ | ILEMU_A32_WRITE,
    PRIVATE_RO_PAGE = GUEST_MAPPED | ILEMU_A32_READ | ILEMU_A32_WRITE_GUARD,
    PRIVATE_RW_PAGE = GUEST_MAPPED | ILEMU_A32_READ | ILEMU_A32_WRITE | ILEMU_A32_PRIVATE_WRITE_GRANTED,
    TRACKED_RO_PAGE = GUEST_MAPPED | ILEMU_A32_READ | ILEMU_A32_TRACKED_WRITE_GUARD,
    TRACKED_RW_PAGE = TRACKED_RO_PAGE | ILEMU_A32_WRITE,
    SECCOMP_GUEST_SVC = 0x494c,
};

static const uint32_t user_psr_mask = UINT32_C(0xfe0ffe20); // NZCVQ, IT, GE, E and T

enum ExecutionPhase { IDLE, PROBE, ENTERING, GUEST, REPLIED };
// The guest owns both ARM TLS registers while it runs. Identify the host
// thread by its private alternate signal stack, never by libc TLS.
#include "async_state.h"
static struct AsyncState async_states[ILEMU_A32_MAX_ASYNC_CHANNELS];
static int parent_pid;
static uintptr_t staging_base;
static bool async_open;
enum { carrier_count = ILEMU_A32_MAX_THREAD_SLOTS + ILEMU_A32_MAX_ASYNC_CHANNELS };

struct Carrier {
    struct AsyncState *async;
    volatile sig_atomic_t phase;
    volatile sig_atomic_t run_error;
    int tid;
    int timer_id;
    uint64_t watchdog_deadline_ns;
    uint32_t watchdog_slot;
    uint32_t index; // Physical mailbox, independent of the leased Mach slot.
    int policy;
    uint32_t running;
    // Only this carrier samples its clock. The seccomp filter pins the
    // ARM timespec destination, which also holds the last returned time.
    struct ClockParts monotonic_stamp, clock_anchor;
    uint64_t anchor_ticks;
    uintptr_t host_tls_read_only;
    uint32_t host_tls_user_rw;
    mcontext_t host_context;
    uint64_t host_signal_mask;
    unsigned char host_regspace[sizeof(((ucontext_t *)0)->uc_regspace)];
    const IlemuA32RunRequest *request;
    IlemuA32RunResult *result;
    siginfo_t stop_info;
    mcontext_t stop_context;
};
// Alternate stacks are part of the owning pthread's allocation. Linux
// records ss_sp in the signal frame even while both TLS registers are guest
// values. The tag lives below the usable part of the alternate stack.
struct SignalStack {
    uint32_t slot;
    _Alignas(16) unsigned char bytes[32 * 1024];
};
static struct SignalStack leader_stack;
static struct Carrier carriers[carrier_count];
static struct Carrier *const async_carriers = carriers + ILEMU_A32_MAX_THREAD_SLOTS;
static volatile sig_atomic_t parallel_run;
static IlemuKernelView kernel_views[2];
static uint32_t kernel_view_idx;
static uint32_t guard_busy;
static uint32_t group_stopping;
static uint32_t active_slots;
static size_t group_count;
static struct Carrier *group_members[ILEMU_A32_MAX_THREAD_SLOTS];
enum { hot_pair_reuses = 2, hot_pair_probes = 32768 };
static struct Carrier *last_pair_peer;
static unsigned pair_reuses;
// Any slot can own the command stream. The last mailbox belongs to the
// pthread creator, which never executes guest instructions.
enum { QUIESCE_MUTEX, QUIESCE_REQUESTED, ACTIVE_VM_USERS, ADMITTED_VM_USERS, VM_OP_LOCK, LOCK_COUNT };
static uint64_t shared_guest_monotonic_ns;
static uint32_t worker_states[carrier_count + 1 + LOCK_COUNT];
static uint32_t *const runner_locks = worker_states + carrier_count + 1;
static uint32_t *const creator_state = &worker_states[carrier_count];
static uint32_t create_slot;
static const struct sched_param normal_priority = { .sched_priority = 0 };
static bool threads_available;
static struct Carrier *const leader = &carriers[0];
static volatile sig_atomic_t guarded_run;
static volatile sig_atomic_t dirty_count;
static int process_id;
static int reply_fd = ILEMU_A32_SOCKET_FD;

static struct {
    IlemuA32RunRequest run;
    union {
        struct {
            uint32_t policy;
            uint32_t previous_page;
        } single;
        uint32_t previous_pages[ILEMU_A32_MAX_INLINE_PAGES_V2];
        uint32_t entries[2 * ILEMU_A32_MAX_REGISTER_CALLS];
        uint32_t copyout_value;
        struct {
            uint32_t fixed[ILEMU_A32_MAX_SVC_RESULTS][2];
            uint32_t sampled_number;
            IlemuA32ClockOrigin origin;
        } results;
    } inline_data;
} run_request;
_Static_assert(sizeof(run_request) == sizeof(IlemuA32RunRequest) + sizeof(run_request.inline_data.entries), "register request layout");
struct RunOutput {
    IlemuA32RunResult result;
    // Optional call records and count follow the promoted addresses.
    uint32_t dirty_pages[ILEMU_A32_MAX_DIRTY_PAGES + ILEMU_A32_RECORD_WORDS * ILEMU_A32_MAX_REGISTER_CALLS + 1];
};
static struct RunOutput run_output;
_Static_assert(offsetof(struct RunOutput, dirty_pages) == sizeof(IlemuA32RunResult),
               "RUN_GUARDED trailer layout");
static volatile sig_atomic_t short_run_opcode;
static volatile sig_atomic_t short_previous_count;
static volatile sig_atomic_t svc_count;
static volatile sig_atomic_t register_calls_enabled;
static volatile sig_atomic_t register_count;
static volatile sig_atomic_t record_words;
static uint32_t register_calls[ILEMU_A32_MAX_REGISTER_CALLS][ILEMU_A32_RECORD_WORDS];
static volatile sig_atomic_t svc_batch_opcode;
static uint8_t pages[UINT32_MAX / ILEMU_A32_PAGE_SIZE + 1];
#include "page_occupancy.h"
static uint8_t immutable_bits[sizeof(pages) / 8];

static bool immutable_page(uint32_t index)
{
    return (__atomic_load_n(&immutable_bits[index / 8], __ATOMIC_ACQUIRE) & (1U << (index % 8))) != 0;
}

// VM operations serialize bitmap writers. Preserve both boundary bytes'
// neighbors and avoid a release RMW per page (usually clearing zero).
static void set_immutable_pages(size_t first, size_t count, bool immutable)
{
    const size_t end = first + count;
    while (first < end) {
        const size_t next = (first | 7U) + 1;
        const unsigned stop = next > end ? end % 8 : 8;
        const uint8_t mask = (uint8_t)((1U << stop) - (1U << (first % 8)));
        uint8_t *byte = &immutable_bits[first / 8];
        const uint8_t old = __atomic_load_n(byte, __ATOMIC_RELAXED);
        const uint8_t value = immutable ? old | mask : old & ~mask;
        if (old != value)
            __atomic_store_n(byte, value, __ATOMIC_RELEASE);
        first = next;
    }
}

static _Alignas(ILEMU_A32_PAGE_SIZE) uint8_t transfer[ILEMU_A32_MAX_RANGE];
_Static_assert(sizeof(transfer) % ILEMU_A32_PAGE_SIZE == 0, "transfer size");
static bool transfer_dirty;

// The guest low VMA is never mapped. Each helper-private slot begins and
// ends protected, and only its command loop temporarily enables writes.
enum { SHADOW_PAGES = READ_SHADOW_LOW_LIMIT / ILEMU_A32_PAGE_SIZE };
static _Alignas(ILEMU_A32_PAGE_SIZE) unsigned char read_shadows[SHADOW_PAGES][ILEMU_A32_PAGE_SIZE];
static volatile sig_atomic_t read_shadow_ready;
static bool read_shadow_available;
_Static_assert(READ_SHADOW_PAGE_SIZE == ILEMU_A32_PAGE_SIZE, "read shadow page size");

/* Linux places this record inside the ARM32 ucontext coprocessor area. */
struct VfpContext {
    uint32_t magic;
    uint32_t size;
    uint64_t d[32];
    uint32_t fpscr;
};
_Static_assert(offsetof(struct VfpContext, d) == 2 * sizeof(uint32_t), "VFP register record prefix");

/* The ARM kernel sigaction ABI differs from Android libc's public struct. */
struct KernelSigaction {
    void (*handler)(int, siginfo_t *, void *);
    unsigned long flags;
    void (*restorer)(void);
    uint32_t mask[2];
};

extern long runner_syscall(long number, uintptr_t a, uintptr_t b, uintptr_t c,
                           uintptr_t d, uintptr_t e, uintptr_t f);
extern void runner_sigreturn(void);
extern const unsigned char runner_syscall_return[];
extern long runner_canonical_syscall(long number, uintptr_t a, uintptr_t b, uintptr_t c,
                                    uintptr_t d, uintptr_t e, uintptr_t f);
extern const unsigned char runner_canonical_syscall_return[];
extern long runner_worker_syscall(long number, uintptr_t a, uintptr_t b, uintptr_t c);
extern const unsigned char runner_worker_syscall_return[];
static struct stat64 canonical_stat;
extern const unsigned char runner_sigreturn_return[];

#define CALL(number, a, b, c) \
    runner_syscall((number), (uintptr_t)(a), (uintptr_t)(b), (uintptr_t)(c), 0, 0, 0)

// transfer.h also clears its scratch buffer if MADV_DONTNEED fails.
// Keep that cold fallback and reset-time clears independent of guest TLS.
static void *runner_fill_bytes(void *destination, int value, size_t size)
{
    volatile uint8_t *bytes = destination;
    for (size_t i = 0; i < size; ++i)
        bytes[i] = (uint8_t)value;
    return destination;
}

#define memset runner_fill_bytes
#include "transfer.h"
#undef memset

static int syscall_error(long value)
{
    return (unsigned long)value >= (unsigned long)-4095 ? (int)-value : 0;
}

static _Noreturn void finish(int status)
{
    CALL(__NR_exit_group, status, 0, 0);
    __builtin_trap();
}

static void write_stream(struct iovec *parts, size_t count);
#include "run_exchange_io.h"
#include "trampoline.h"

static uint8_t *take_request_bytes(size_t size)
{
    if (size > request_end - request_offset)
        finish(1);
    uint8_t *bytes = request_payload(exchange, request_end) + request_offset;
    request_offset += size;
    return bytes;
}

static __attribute__((noinline)) bool read_stream(uint8_t *bytes, size_t size)
{
    while (size) {
        const long count = CALL(__NR_read, ILEMU_A32_SOCKET_FD, bytes, size);
        if (count == -EINTR)
            continue;
        if (count <= 0)
            return false;
        bytes += count;
        size -= count;
    }
    return true;
}

// Keep fixed-size header and command loads inline on shared batches.
static inline bool read_all(void *buffer, size_t size)
{
    if (!shared_request)
        return read_stream(buffer, size);
    copy_wire_bytes(buffer, take_request_bytes(size), size);
    return true;
}

// The sender cannot reuse its request until the reply. Borrow page bytes
// only for the synchronous mapping/copy, never across publication or RUN.
static uint8_t *read_page_data(size_t size)
{
    if (shared_request)
        return take_request_bytes(size);
    transfer_dirty = true;
    if (size > sizeof(transfer) || !read_stream(transfer, size))
        finish(1);
    return transfer;
}

static void reply(uint32_t opcode, int error, const void *payload, uint32_t size)
{
    IlemuA32Header header = {
        ILEMU_A32_MAGIC, ILEMU_A32_VERSION, opcode, error ? 0 : size, (uint32_t)error,
    };
    if (exchange_reply(&header, payload))
        return;
    struct iovec parts[] = {
        { .iov_base = &header, .iov_len = sizeof(header) },
        { .iov_base = (void *)payload, .iov_len = header.payload_size },
    };
    write_stream(parts, header.payload_size ? 2 : 1);
}

static void write_stream(struct iovec *parts, size_t count)
{
    for (size_t first = 0; first < count;) {
        const long bytes = CALL(__NR_writev, reply_fd, parts + first, count - first);
        if (bytes == -EINTR)
            continue;
        if (bytes <= 0)
            finish(1);

        size_t written = (size_t)bytes;
        while (first < count && written >= parts[first].iov_len) {
            written -= parts[first].iov_len;
            ++first;
        }
        if (first < count) {
            parts[first].iov_base = (uint8_t *)parts[first].iov_base + written;
            parts[first].iov_len -= written;
        }
    }
}

static uintptr_t read_tls_read_only(void)
{
    uintptr_t value;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(value));
    return value;
}

static uint32_t read_tls_user_rw(void)
{
    uint32_t value;
    __asm__ volatile("mrc p15, 0, %0, c13, c0, 2" : "=r"(value));
    return value;
}

static int set_tls(uintptr_t read_only, uint32_t user_rw, uint32_t previous_rw)
{
    const int error = read_tls_read_only() == read_only ? 0 :
        syscall_error(CALL(__ARM_NR_set_tls, read_only, 0, 0));
    if (!error && previous_rw != user_rw)
        __asm__ volatile("mcr p15, 0, %0, c13, c0, 2" : : "r"(user_rw) : "memory");
    return error;
}

static struct VfpContext *vfp_context(ucontext_t *context)
{
    unsigned char *record = (unsigned char *)context->uc_regspace;
    size_t remaining = sizeof(context->uc_regspace);
    while (remaining >= 8) {
        uint32_t tag[2];
        __builtin_memcpy_inline(tag, record, sizeof(tag));
        if (!tag[0] || tag[1] < 8 || tag[1] > remaining || (tag[1] & 7))
            break;
        if (tag[0] == VFP_MAGIC && tag[1] >= sizeof(struct VfpContext))
            return (struct VfpContext *)record;
        record += tag[1];
        remaining -= tag[1];
    }
    return NULL;
}

static void get_registers(IlemuA32State *state, const mcontext_t *context)
{
    _Static_assert(offsetof(mcontext_t, arm_pc) - offsetof(mcontext_t, arm_r0) == 60,
                   "ARM GPR layout");
    __builtin_memcpy_inline(state->regs, &context->arm_r0, sizeof(state->regs));
    state->cpsr = context->arm_cpsr;
}

static void set_registers(mcontext_t *context, const IlemuA32State *state)
{
    __builtin_memcpy_inline(&context->arm_r0, state->regs, sizeof(state->regs));
    context->arm_cpsr = (state->cpsr & user_psr_mask) | USER_MODE;
}

static uint8_t page_flags(uint32_t address)
{
    return __atomic_load_n(&pages[address / ILEMU_A32_PAGE_SIZE], __ATOMIC_ACQUIRE);
}

static int native_protection(uint32_t protection)
{
    _Static_assert(ILEMU_A32_READ == PROT_READ && ILEMU_A32_WRITE == PROT_WRITE &&
                   ILEMU_A32_EXEC == PROT_EXEC, "Linux protection bits");
    return protection & (PROT_READ | PROT_WRITE | PROT_EXEC);
}

static bool read_monotonic(struct Carrier *carrier, uint64_t *now);

// A peer can shorten a running carrier's timer while it is stopping. The
// VM gate (or group rendezvous) excludes the next entry until that update
// completes. Only the carrier can publish a nonzero reusable deadline.
static void invalidate_watchdog(struct Carrier *carrier)
{
    _Static_assert(__atomic_always_lock_free(sizeof(uint64_t), 0), "signal-safe watchdog cache");
    __atomic_store_n(&carrier->watchdog_deadline_ns, 0, __ATOMIC_RELAXED);
}

static void invalidate_async_watchdogs(void)
{
    for (unsigned i = 0; i < ILEMU_A32_MAX_ASYNC_CHANNELS; ++i)
        if (async_carriers[i].async)
            invalidate_watchdog(&async_carriers[i]);
}

static int arm_deadline(const struct Carrier *carrier, uint64_t deadline)
{
    // Use the same absolute CLOCK_MONOTONIC value for the kernel and cache.
    // Preemption between reading the clock and arming cannot extend the RUN.
    const struct ClockParts parts = split_nanoseconds(deadline);
    const struct itimerspec timer = { .it_value = {
        .tv_sec = (time_t)parts.seconds, .tv_nsec = (long)parts.nanoseconds } };
    return syscall_error(CALL(__NR_timer_settime, carrier->timer_id, TIMER_ABSTIME, &timer));
}

static int set_timer(struct Carrier *carrier, uint32_t timeout_ms)
{
    uint64_t now;
    // Group peers always arm fresh one-shots. Direct handoffs keep the
    // timer armed across the masked reply and request wait.
    if (timeout_ms && !parallel_run && (carrier->async || short_run_opcode) &&
        read_monotonic(carrier, &now) && carrier->monotonic_stamp.seconds < INT32_MAX) {
        const uint64_t deadline = now + (uint64_t)timeout_ms * 1000000U;
        const uint64_t armed = __atomic_load_n(&carrier->watchdog_deadline_ns, __ATOMIC_RELAXED);
        const uint32_t slot = ilemu_a32_run_slot(carrier->request->reserved);
        const bool reuse = carrier->watchdog_slot == slot && reuse_watchdog(armed, now, deadline) &&
            armed >= deadline - 490000U && armed <= deadline + 490000U;
        carrier->watchdog_slot = slot;
        if (carrier->async)
            carrier->async->run_deadline_ns = reuse ? armed : deadline;
        if (reuse)
            return 0;
        const int error = arm_deadline(carrier, deadline);
        __atomic_store_n(&carrier->watchdog_deadline_ns, error ? 0 : deadline, __ATOMIC_RELAXED);
        return error;
    }
    invalidate_watchdog(carrier);
    if (carrier->async)
        carrier->async->run_deadline_ns = 0;
    _Static_assert(ILEMU_A32_MAX_TIMEOUT_MS <= 1000U, "watchdog fits in one second");
    const struct itimerspec time = {
        .it_value = {
            .tv_sec = timeout_ms == 1000U,
            .tv_nsec = timeout_ms == 1000U ? 0 : (long)timeout_ms * 1000000L,
        },
    };
    _Static_assert(sizeof(time) == 16, "legacy ARM timer ABI");
    return syscall_error(CALL(__NR_timer_settime, carrier->timer_id, 0, &time));
}

static void shorten_timer(struct Carrier *carrier)
{
    invalidate_watchdog(carrier);
    // Expire even a 1 ms watchdog promptly. Zero would disarm the timer.
    // Keep SI_TIMER delivery and the stale-notification check in the handler.
    const struct itimerspec soon = { .it_value = { .tv_nsec = 1 } };
    if (CALL(__NR_timer_settime, carrier->timer_id, 0, &soon) < 0)
        finish(1);
}

#include "async_barrier.h"

// Return promptly to the VM owner. A timer update cannot cross into the
// next command because every carrier parks before the group replies.
static void interrupt_peers(const struct Carrier *carrier)
{
    if (__atomic_exchange_n(&group_stopping, 1, __ATOMIC_SEQ_CST))
        return;
    for (size_t i = 0; i < group_count; ++i) {
        struct Carrier *peer = group_members[i];
        if (peer != carrier && __atomic_load_n(&peer->running, __ATOMIC_SEQ_CST))
            shorten_timer(peer);
    }
}

static bool timer_armed(const struct Carrier *carrier)
{
    struct itimerspec remaining;
    if (CALL(__NR_timer_gettime, carrier->timer_id, &remaining, 0) < 0)
        finish(1);
    return remaining.it_value.tv_sec || remaining.it_value.tv_nsec;
}

static void save_host(struct Carrier *carrier, const ucontext_t *context)
{
    __builtin_memcpy_inline(&carrier->host_context, &context->uc_mcontext, sizeof(carrier->host_context));
    __builtin_memcpy_inline(&carrier->host_signal_mask, &context->uc_sigmask64, sizeof(carrier->host_signal_mask));
    __builtin_memcpy_inline(carrier->host_regspace, context->uc_regspace, sizeof(carrier->host_regspace));
}

static void restore_host(const struct Carrier *carrier, ucontext_t *context)
{
    __builtin_memcpy_inline(&context->uc_mcontext, &carrier->host_context, sizeof(carrier->host_context));
    __builtin_memcpy_inline(&context->uc_sigmask64, &carrier->host_signal_mask, sizeof(carrier->host_signal_mask));
    __builtin_memcpy_inline(context->uc_regspace, carrier->host_regspace, sizeof(carrier->host_regspace));
}

static struct VfpContext *restore_run_regspace(const struct Carrier *carrier, ucontext_t *context)
{
    // save_host captured a validated chain. When VFP comes first, restore
    // just its header and everything after FPSCR. enter_guest immediately
    // supplies all 32 D registers and FPSCR from the new request.
    uint32_t tag[2];
    __builtin_memcpy_inline(tag, carrier->host_regspace, sizeof(tag));
    if (tag[0] == VFP_MAGIC && tag[1] >= sizeof(struct VfpContext)) {
        enum { tail = offsetof(struct VfpContext, fpscr) + sizeof(uint32_t) };
        uint8_t *out = (uint8_t *)context->uc_regspace;
        __builtin_memcpy_inline(out, tag, sizeof(tag));
        // The usual ARM VFP record ends at 288 (including exception
        // registers and padding). Stop at the zero magic of a lone record.
        enum { vfp_end = 288 };
        uint32_t next;
        __builtin_memcpy_inline(&next, carrier->host_regspace + vfp_end, sizeof(next));
        if (tag[1] == vfp_end && !next)
            __builtin_memcpy_inline(out + tail, carrier->host_regspace + tail, vfp_end + sizeof(next) - tail);
        else
            __builtin_memcpy_inline(out + tail, carrier->host_regspace + tail, sizeof(carrier->host_regspace) - tail);
        return (struct VfpContext *)out;
    }
    __builtin_memcpy_inline(context->uc_regspace, carrier->host_regspace, sizeof(carrier->host_regspace));
    return vfp_context(context);
}

static bool enter_guest(struct Carrier *carrier, ucontext_t *context, struct VfpContext *vfp,
                        const void *d, uint32_t previous_rw)
{
    const IlemuA32State *state = &carrier->request->state;
    set_registers(&context->uc_mcontext, state);
    __builtin_memcpy_inline(vfp->d, d, sizeof(vfp->d));
    vfp->fpscr = state->fpscr;
    const uint64_t guest_signals = carrier->host_signal_mask & ~(UINT64_C(1) << (TIMEOUT_SIGNAL - 1));
    __builtin_memcpy_inline(&context->uc_sigmask64, &guest_signals, sizeof(guest_signals));

    int error = set_timer(carrier, carrier->request->timeout_ms);
    if (!error)
        error = set_tls(state->thread_pointer_read_only, state->thread_pointer_user_rw, previous_rw);
    if (error) {
        carrier->run_error = error;
        invalidate_watchdog(carrier);
        carrier->phase = IDLE;
        return false;
    }
    if (carrier->async) {
        __atomic_store_n(&carrier->running, 1, __ATOMIC_SEQ_CST);
        if (quiescing() || interrupted(carrier))
            shorten_timer(carrier);
    } else if (parallel_run) {
        // Either the first stop sees this armed timer or the late entrant
        // sees the stop. Keep both publications in one total order.
        __atomic_store_n(&carrier->running, 1, __ATOMIC_SEQ_CST);
        const uint32_t active = __atomic_add_fetch(&active_slots, 1, __ATOMIC_RELAXED);
        if (__atomic_load_n(&group_stopping, __ATOMIC_SEQ_CST))
            shorten_timer(carrier);
        else if (carrier->request->reserved & ILEMU_A32_KERNEL_ENTRY)
            carrier->result->concurrent_slots = (uint16_t)active;
    }
    carrier->phase = GUEST;
    return true;
}

#include "instruction_fetch.h"

static uint32_t fault_access(const IlemuA32RunResult *result, const mcontext_t *context,
                             int signal_number, uint32_t address)
{
    if (signal_number != SIGSEGV && signal_number != SIGBUS)
        return ILEMU_A32_ACCESS_UNKNOWN;
    if (context->error_code & FAULT_WRITE)
        return ILEMU_A32_ACCESS_WRITE;

    const uint32_t pc = result->exception_pc;
    // A Thumb-2 instruction can fault while fetching its second halfword.
    if ((result->state.cpsr & THUMB) != 0 &&
        (pc & (ILEMU_A32_PAGE_SIZE - 1)) == ILEMU_A32_PAGE_SIZE - 2 &&
        address == pc + 2 && !(page_flags(address) & ILEMU_A32_EXEC)) {
        uint16_t prefix;
        if (read_instruction(pc, &prefix, true) && prefix >= 0xe800u)
            return ILEMU_A32_ACCESS_EXEC;
    }
    return ILEMU_A32_ACCESS_READ;
}

static void classify_stop(IlemuA32RunResult *result, int signal_number,
                          const siginfo_t *info, const mcontext_t *context)
{
    result->signal_number = (uint16_t)signal_number;
    result->exception_pc = result->state.regs[15];
    if (signal_number == SIGSYS && info->si_errno == SECCOMP_GUEST_SVC && capture_svc(result))
        return;
    if (!(page_flags(result->exception_pc) & ILEMU_A32_EXEC)) {
        result->reason = ILEMU_A32_FAULT;
        result->fault_address = result->exception_pc;
        result->fault_access = ILEMU_A32_ACCESS_EXEC;
        result->signal_number = SIGSEGV;
        return;
    }
    if (signal_number == TIMEOUT_SIGNAL) {
        result->reason = ILEMU_A32_TIMEOUT;
        return;
    }

    result->reason = ILEMU_A32_FAULT;
    result->fault_address = signal_number == SIGSYS ? result->exception_pc
                                                  : (uint32_t)(uintptr_t)info->si_addr;
    result->fault_access = fault_access(result, context, signal_number, result->fault_address);
}

static void stop_guest(struct Carrier *carrier, int signal_number, const siginfo_t *info,
                       ucontext_t *context, struct VfpContext *vfp, uint32_t guest_rw,
                       bool verified_darwin_svc)
{
    IlemuA32RunResult *result = carrier->result;
    get_registers(&result->state, &context->uc_mcontext);
    result->state.thread_pointer_read_only = carrier->request->state.thread_pointer_read_only;
    result->state.thread_pointer_user_rw = guest_rw;
    // Both chained paths can publish the D registers straight from this
    // signal frame. Groups and the ordinary command loop need a private copy.
    if (!carrier->async && (parallel_run || !short_run_opcode))
        __builtin_memcpy_inline(result->state.d, vfp->d, sizeof(vfp->d));
    result->state.fpscr = vfp->fpscr;
    if (parallel_run) {
        __atomic_sub_fetch(&active_slots, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&carrier->running, 0, __ATOMIC_SEQ_CST);
        if (signal_number != TIMEOUT_SIGNAL)
            interrupt_peers(carrier);
        // Decoding an SVC on execute-only code may temporarily change its
        // permissions. Do this on the owner after every guest has stopped.
        __builtin_memcpy_inline(&carrier->stop_info, info, sizeof(*info));
        __builtin_memcpy_inline(&carrier->stop_context, &context->uc_mcontext,
                                sizeof(carrier->stop_context));
        result->signal_number = (uint16_t)signal_number;
    }
    if (!parallel_run && !carrier->async && register_calls_enabled &&
        register_count == ILEMU_A32_MAX_REGISTER_CALLS &&
        (run_request.inline_data.entries[0] & ILEMU_A32_STOP_WHEN_FULL)) {
        result->reason = ILEMU_A32_JOURNAL_FULL;
        result->exception_pc = result->state.regs[15];
    } else if (verified_darwin_svc) {
        // The mirror literal may cover the original SVC, even at group stop.
        result->reason = ILEMU_A32_SVC;
        result->signal_number = SIGSYS;
        result->exception_pc = result->state.regs[15] - ((result->state.cpsr & THUMB) ? 2U : 4U);
        result->svc_immediate = 0x80U;
    } else if (!parallel_run) {
        classify_stop(result, signal_number, info, &context->uc_mcontext);
    }
    carrier->phase = IDLE;
}

// Both wire images start with the architectural state. A chained RUN
// consumes D0-D31 once, directly at sigreturn, before the sender may reuse
// the frame. Keep all control fields and general registers in private storage.
enum {
    d_offset = offsetof(IlemuA32State, d),
    d_end = d_offset + sizeof(((IlemuA32State *)0)->d),
};

static const void *load_chained_request(IlemuA32RunRequest *request, const uint8_t *wire)
{
    __builtin_memcpy_inline(request, wire, d_offset);
    __builtin_memcpy_inline((uint8_t *)request + d_end, wire + d_end, sizeof(*request) - d_end);
    return wire + d_offset;
}

static bool valid_run_state(const IlemuA32RunRequest *request)
{
    const uint32_t alignment = (request->state.cpsr & THUMB) ? 1 : 3;
    return request->timeout_ms && request->timeout_ms <= ILEMU_A32_MAX_TIMEOUT_MS &&
        !(request->state.regs[15] & alignment);
}

static size_t inline_limit(uint32_t opcode)
{
    return opcode == ILEMU_A32_RUN_INLINE_BATCH_V2 ? ILEMU_A32_MAX_INLINE_PAGES_V2
        : opcode == ILEMU_A32_RUN_INLINE_BATCH ? ILEMU_A32_MAX_INLINE_PAGES : 0;
}

static size_t svc_results_size(uint32_t opcode)
{
    return opcode == ILEMU_A32_RUN_SVC_CLOCK ? sizeof(run_request.inline_data.results)
        : opcode == ILEMU_A32_RUN_SVC_SAMPLE ?
            sizeof(run_request.inline_data.results.fixed) + sizeof(uint32_t)
        : opcode == ILEMU_A32_RUN_SVC_RESULTS ? sizeof(run_request.inline_data.results.fixed) : 0;
}

static bool is_svc_copyout(uint32_t opcode)
{
    return opcode == ILEMU_A32_RUN_SVC_COPYOUT || opcode == ILEMU_A32_RUN_SVC_COPYOUT_EXTENDED;
}

static bool is_svc_batch(uint32_t opcode)
{
    return is_svc_copyout(opcode) || svc_results_size(opcode);
}

// Only the response changes for a call batch. Its request union holds
// arguments, never previous grants. Both reply paths use the same limit.
static size_t reply_inline_limit(uint32_t opcode)
{
    if ((run_request.run.reserved & ILEMU_A32_INLINE_PROMOTIONS) &&
        (opcode == ILEMU_A32_RUN_REGISTER_CALLS || is_svc_batch(opcode)))
        return ILEMU_A32_MAX_READ_AHEAD;
    return inline_limit(opcode);
}

static void begin_run(uint32_t opcode)
{
    guarded_run = opcode != ILEMU_A32_RUN;
    dirty_count = 0;
    svc_batch_opcode = is_svc_batch(opcode) ? (sig_atomic_t)opcode : 0;
    if (svc_batch_opcode)
        svc_count = 0;
    register_count = 0;
    const bool recording = opcode == ILEMU_A32_RUN_REGISTER_CALLS;
    if (recording)
        record_words = 0;
    // The trampoline page is shared by every carrier. Keep its read-mostly
    // line clean across a chain of ordinary RUNs.
    if (recording != register_calls_enabled) {
        register_calls_enabled = recording;
        if (trampoline_rw)
            trampoline_rw->allow_copyout_tod = !recording;
    }
}

static void reset_run_result(IlemuA32RunResult *result)
{
    // stop_guest or the pre-entry fetch fault writes the entire state.
    enum { offset = offsetof(IlemuA32RunResult, reason) };
    __builtin_memset_inline((uint8_t *)result + offset, 0, sizeof(*result) - offset);
}

// Append per-RUN records after the promoted addresses. No variable-length
// libc copies here: the direct reply still has the interrupted thread's TLS.
static uint32_t append_run_records(uint8_t *tail, uint32_t opcode)
{
    uint32_t count, bytes = 0;
    if (opcode == ILEMU_A32_RUN_REGISTER_CALLS) {
        count = (uint32_t)register_count;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t *record = register_calls[i];
            const unsigned code = ilemu_a32_stack_words(run_request.inline_data.entries[2 * record[0] + 1]);
            __builtin_memcpy_inline(tail + bytes, record, 20);
            bytes += 20;
            const bool prefix = run_request.inline_data.entries[2 * record[0]] & ILEMU_A32_REGISTER_REQUIRE_R0;
            const unsigned payload = ilemu_a32_payload_words(code, record[prefix ? 3 : 2]);
            for (unsigned j = 0; j < payload; ++j) {
                __builtin_memcpy_inline(tail + bytes, record + 5 + j, 4);
                bytes += 4;
            }
        }
        count |= (bytes / 4) << 16;
    } else if (is_svc_batch(opcode)) {
        count = (uint32_t)svc_count;
    } else {
        return 0;
    }
    __builtin_memcpy_inline(tail + bytes, &count, sizeof(count));
    return bytes + sizeof(count);
}

static int repair_run_page(const IlemuA32RunRepair *repair, const uint8_t *data, uint32_t data_size, bool concurrent);
static bool valid_inline_batch_request(size_t previous_count, const IlemuA32RunRepair *repair);
static bool terminal_guest_stop(void);
static void capture_inline_pages(uint8_t *records, const uint32_t *bases, size_t count);

// Snapshot and rearm a bounded dirty batch while the guest is stopped.
// Larger replies keep the command loop's stream and full journal path.
static const void *next_shared_run(struct Carrier *carrier, const void *stopped_d)
{
    if (!short_run_opcode || reply_bytes || streaming_reply || request_offer != NO_OFFER ||
        (shared_request && request_offset != request_end))
        return NULL;
    const uint32_t opcode = (uint32_t)short_run_opcode;
    const uint32_t count = (uint32_t)dirty_count;
    uint32_t inline_count = count + (uint32_t)short_previous_count;
    if (inline_count) {
        const size_t limit = reply_inline_limit(opcode);
        if (!limit || !terminal_guest_stop())
            inline_count = 0;
        else if (inline_count > ILEMU_A32_MAX_READ_AHEAD || inline_count > limit)
            return NULL;
    }
    // Only register calls have a variable trailer beyond the fixed bound
    // in run_exchange_io.h. Include exactly the inline pages being sent.
    if (opcode == ILEMU_A32_RUN_REGISTER_CALLS &&
        sizeof(IlemuA32Header) + sizeof(IlemuA32RunResult) +
            (count + (unsigned)record_words + 1U) * sizeof(uint32_t) +
            inline_count * sizeof(IlemuA32InlineDirtyPage) > sizeof(exchange->reply_bytes))
        return NULL;
    if (!reply_offered(&exchange->reply))
        return NULL;
    uint8_t *records = exchange->reply_bytes + sizeof(IlemuA32Header) + sizeof(run_output.result);
    // Previously granted pages are already known to the parent. Only
    // newly promoted addresses appear in the journal, even on a retry.
    for (uint32_t i = 0; i < count; ++i)
        __builtin_memcpy_inline(records + i * sizeof(uint32_t), &run_output.dirty_pages[i],
                                sizeof(uint32_t));
    uint32_t extra = count * sizeof(uint32_t);
    if (register_calls_enabled || svc_batch_opcode)
        extra += append_run_records(records + extra, opcode);
    if (inline_count) {
        // A prior grant and a new promotion can be adjacent. Rearm them
        // together, keeping previous grants first in the wire journal.
        const uint32_t prior = inline_count - count;
        const uint32_t *bases = prior ? run_request.inline_data.previous_pages : run_output.dirty_pages;
        uint32_t combined[ILEMU_A32_MAX_READ_AHEAD];
        if (prior && count) {
            for (uint32_t i = 0; i < inline_count; ++i)
                combined[i] = i < prior ? bases[i] : run_output.dirty_pages[i - prior];
            bases = combined;
        }
        capture_inline_pages(records + extra, bases, inline_count);
        extra += inline_count * sizeof(IlemuA32InlineDirtyPage);
    }
    const IlemuA32Header response = {
        ILEMU_A32_MAGIC, ILEMU_A32_VERSION, opcode, sizeof(run_output.result) + extra, 0,
    };
    offer_next_request();
    __builtin_memcpy_inline(exchange->reply_bytes, &response, sizeof(response));
    uint8_t *out = exchange->reply_bytes + sizeof(response);
    __builtin_memcpy_inline(out, &run_output.result, d_offset);
    __builtin_memcpy_inline(out + d_offset, stopped_d, d_end - d_offset);
    __builtin_memcpy_inline(out + d_end, (const uint8_t *)&run_output.result + d_end,
                            sizeof(run_output.result) - d_end);
    if (!publish_reply(sizeof(response) + response.payload_size)) {
        // The client withdrew its offer during the copy. Send the already
        // committed result exactly once, without rearming the guard again.
        struct iovec part = { exchange->reply_bytes, sizeof(response) + response.payload_size };
        write_stream(&part, 1);
        carrier->phase = REPLIED;
        return NULL;
    }

    carrier->phase = REPLIED;
    receive_next_frame();
    IlemuA32Header header;
    if (!shared_request || request_end < sizeof(header) + sizeof(run_request.run))
        return NULL;
    const uint8_t *bytes = request_payload(exchange, request_end);
    __builtin_memcpy_inline(&header, bytes, sizeof(header));
    if (header.magic != ILEMU_A32_MAGIC || header.version != ILEMU_A32_VERSION ||
        header.status || header.payload_size != request_end - sizeof(header))
        return NULL;

    const uint8_t *request = bytes + sizeof(header);
    size_t extra_bytes = header.payload_size - sizeof(run_request.run);
    uint32_t data_size = 0;
    IlemuA32RunRepair repair;
    const bool repairing = header.opcode == ILEMU_A32_RUN_AFTER_REPAIR;
    if (repairing) {
        // Leave the frame unconsumed until both the RUN and its repair
        // have succeeded. The normal parser handles a rejected range.
        if (extra_bytes < sizeof(repair))
            return NULL;
        __builtin_memcpy_inline(&repair, request, sizeof(repair));
        request += sizeof(repair);
        extra_bytes -= sizeof(repair);
        if (repair.operation == ILEMU_A32_REPAIR_MAP_RANGE) {
            uint32_t page_count;
            if (extra_bytes < sizeof(page_count))
                return NULL;
            __builtin_memcpy_inline(&page_count, request, sizeof(page_count));
            if (page_count < 2 || page_count > ILEMU_A32_MAX_READ_AHEAD)
                return NULL;
            request += sizeof(page_count);
            extra_bytes -= sizeof(page_count);
            data_size = page_count * ILEMU_A32_PAGE_SIZE;
        } else if (repair.operation == ILEMU_A32_REPAIR_MAP_DATA) {
            data_size = ILEMU_A32_PAGE_SIZE;
        } else if (repair.operation != ILEMU_A32_REPAIR_MAP_ZERO &&
                   repair.operation != ILEMU_A32_REPAIR_PROTECT) {
            return NULL;
        }
        if (extra_bytes < data_size ||
            (repair.run_opcode != ILEMU_A32_RUN_GUARDED && !inline_limit(repair.run_opcode)))
            return NULL;
        header.opcode = repair.run_opcode;
        extra_bytes -= data_size;
    }
    const uint8_t *tail = request + sizeof(run_request.run);
    const size_t limit = inline_limit(header.opcode);
    const size_t previous_count = limit ? extra_bytes / sizeof(uint32_t) : 0;
    if (limit) {
        if (extra_bytes % sizeof(uint32_t) || previous_count > limit)
            return NULL;
        for (size_t i = 0; i < previous_count; ++i)
            __builtin_memcpy_inline(&run_request.inline_data.previous_pages[i],
                                    tail + i * sizeof(uint32_t), sizeof(uint32_t));
        if (previous_count && !valid_inline_batch_request(previous_count, repairing ? &repair : NULL))
            return NULL;
    } else if (header.opcode == ILEMU_A32_RUN_REGISTER_CALLS) {
        if (extra_bytes != sizeof(run_request.inline_data.entries))
            return NULL;
        __builtin_memcpy_inline(run_request.inline_data.entries, tail, sizeof(run_request.inline_data.entries));
    } else if (svc_results_size(header.opcode)) {
        if (extra_bytes != svc_results_size(header.opcode))
            return NULL;
        __builtin_memcpy_inline(run_request.inline_data.results.fixed, tail,
                                sizeof(run_request.inline_data.results.fixed));
        if (header.opcode == ILEMU_A32_RUN_SVC_SAMPLE || header.opcode == ILEMU_A32_RUN_SVC_CLOCK)
            __builtin_memcpy_inline(&run_request.inline_data.results.sampled_number,
                tail + sizeof(run_request.inline_data.results.fixed), sizeof(uint32_t));
        if (header.opcode == ILEMU_A32_RUN_SVC_CLOCK)
            __builtin_memcpy_inline(&run_request.inline_data.results.origin,
                tail + sizeof(run_request.inline_data.results.fixed) + sizeof(uint32_t),
                sizeof(IlemuA32ClockOrigin));
    } else if (is_svc_copyout(header.opcode)) {
        if (extra_bytes != sizeof(uint32_t))
            return NULL;
        __builtin_memcpy_inline(&run_request.inline_data.copyout_value, tail, sizeof(uint32_t));
    } else if (extra_bytes || (header.opcode != ILEMU_A32_RUN &&
                   header.opcode != ILEMU_A32_RUN_GUARDED)) {
        return NULL;
    }
    const uint32_t previous = run_request.run.reserved;
    const void *d = load_chained_request(&run_request.run, request);
    // Changing slot or scheduling policy requires a handoff through the
    // normal parser, even for an otherwise chainable clean RUN.
    if (((run_request.run.reserved ^ previous) & ~(ILEMU_A32_INLINE_PROMOTIONS | ILEMU_A32_RUN_NO_SPIN)) ||
        ilemu_a32_run_slot(previous) != carrier->index ||
        !valid_run_state(&run_request.run))
        return NULL;
    const uint32_t pc = run_request.run.state.regs[15];
    if (!(page_flags(pc) & ILEMU_A32_EXEC) &&
        !(repairing && (repair.protection & ILEMU_A32_EXEC) &&
          repair.base == (pc & ~(ILEMU_A32_PAGE_SIZE - 1U))))
        return NULL;
    if (repairing && repair_run_page(&repair, tail + extra_bytes, data_size, false))
        return NULL;

    request_offset = request_end;
    runner_no_spin_next = (run_request.run.reserved & ILEMU_A32_RUN_NO_SPIN) != 0;
    short_previous_count = (sig_atomic_t)previous_count;
    short_run_opcode = (sig_atomic_t)header.opcode;
    begin_run(header.opcode);
    reset_run_result(&run_output.result);
    return d;
}

static bool guarded_swap_operand(const mcontext_t *context, uint32_t instruction,
                                 uint32_t *operand)
{
    // Match the host SWP decoder, including the forbidden PC and base aliases.
    if ((instruction & 0x0fb00ff0U) != 0x01000090U ||
        !ilemu_arm_condition_passed(instruction >> 28, context->arm_cpsr))
        return false;
    const unsigned rn = (instruction >> 16) & 15;
    const unsigned rd = (instruction >> 12) & 15;
    const unsigned rm = instruction & 15;
    if (rn == 15 || rd == 15 || rm == 15 || rn == rd || rn == rm)
        return false;
    uint32_t address;
    const unsigned char *registers = (const unsigned char *)context + offsetof(mcontext_t, arm_r0);
    __builtin_memcpy_inline(&address, registers + rn * sizeof(address), sizeof(address));
    const bool byte = (instruction & (1U << 22)) != 0;
    // Keep the same low-address boundary as the host's PrivateSwap retry.
    if (address < 0x10000U || (!byte && (address & 3U)))
        return false;
    *operand = address;
    return true;
}

static bool promote_guarded_page(struct AsyncState *async, const siginfo_t *info, const mcontext_t *context)
{
    const bool normal_write = (context->error_code & FAULT_WRITE) != 0;
    // Some ARM64 compat kernels report MAPERR on a store after mprotect
    // rearmed a resident page. Still require a guest executable PC and
    // an explicitly authorized guard below. SWP needs the original ACCERR.
    if ((!async && !guarded_run) || (info->si_code != SEGV_ACCERR &&
            !(normal_write && info->si_code == SEGV_MAPERR)) ||
        (async ? async->count : (uint32_t)dirty_count) >= ILEMU_A32_MAX_DIRTY_PAGES)
        return false;
    const uint32_t pc = context->arm_pc;
    uint32_t operand = (uint32_t)(uintptr_t)info->si_addr;
    if (!normal_write && (operand != pc || (context->arm_cpsr & THUMB) || (pc & 3U)))
        return false;
    const uint8_t code = page_flags(pc);
    if (!(code & ILEMU_A32_EXEC))
        return false;
    if (!normal_write) {
        // Older ARM64 compat SWP reports the instruction address for an
        // operand permission fault. An RX mirror can be read as-is here.
        if (code != (GUEST_MAPPED | ILEMU_A32_READ | ILEMU_A32_EXEC))
            return false;
        const uint32_t instruction = *(const uint32_t *)(uintptr_t)pc;
        if (!guarded_swap_operand(context, instruction, &operand))
            return false;
    }
    const uint32_t index = operand / ILEMU_A32_PAGE_SIZE;
    const uint8_t flags = page_flags(operand);
    const bool tracked = flags == TRACKED_RO_PAGE;
    const bool granted = (async || parallel_run) && normal_write &&
        (flags == PRIVATE_RW_PAGE || flags == TRACKED_RW_PAGE);
    if (!granted && flags != PRIVATE_RO_PAGE && !(tracked && normal_write))
        return false;

    // Report exclusive stores to the owner before granting write access.
    // A signal loses the reservation. Only a fresh guest LDREX can retry it.
    // A wide Thumb instruction can straddle two independently mapped pages.
    const unsigned rx = ILEMU_A32_READ | ILEMU_A32_EXEC;
    if ((code & rx) != rx)
        return false;
    if (context->arm_cpsr & THUMB) {
        if ((pc & 1U) || pc > UINT32_MAX - 3U)
            return false;
        const uint16_t first = *(const volatile uint16_t *)(uintptr_t)pc;
        if ((first & 0xff00U) == 0xe800U &&
            ((page_flags(pc + 2U) & rx) != rx ||
             ilemu_a32_thumb_store_exclusive(first,
                 *(const volatile uint16_t *)(uintptr_t)(pc + 2U))))
            return false;
    } else if ((pc & 3U) ||
        ilemu_a32_arm_store_exclusive(*(const volatile uint32_t *)(uintptr_t)pc)) {
        return false;
    }

    if (granted)
        return true; // A peer has already granted and journaled this page.

    const uint32_t base = index * ILEMU_A32_PAGE_SIZE;
    if (CALL(__NR_mprotect, base, ILEMU_A32_PAGE_SIZE, PROT_READ | PROT_WRITE) < 0)
        return false;

    // Signals are masked by the handler. The guest cannot continue until its
    // now-writable page is recorded in the reply, including before a timeout.
    if (async)
        async->dirty[async->count++] = base;
    else {
        const sig_atomic_t slot = dirty_count;
        run_output.dirty_pages[slot] = base;
        dirty_count = slot + 1;
    }
    __atomic_store_n(&pages[index], tracked ? TRACKED_RW_PAGE : PRIVATE_RW_PAGE, __ATOMIC_RELEASE);
    return true;
}

static bool serve_read_shadow(const siginfo_t *info, mcontext_t *context)
{
    const uint32_t address = (uint32_t)(uintptr_t)info->si_addr;
    if (address >= READ_SHADOW_LOW_LIMIT || (context->error_code & FAULT_WRITE) ||
        (info->si_code != SEGV_MAPERR && info->si_code != SEGV_ACCERR))
        return false;
    const unsigned index = address / ILEMU_A32_PAGE_SIZE;
    if (!(read_shadow_ready & (1 << index)) || page_flags(address) != 0)
        return false;
    const uint32_t pc = context->arm_pc;
    const bool thumb = (context->arm_cpsr & THUMB) != 0;
    if (pc < READ_SHADOW_LOW_LIMIT || (pc & (thumb ? 1U : 3U)) != 0 ||
        (page_flags(pc) & (ILEMU_A32_READ | ILEMU_A32_EXEC)) !=
            (ILEMU_A32_READ | ILEMU_A32_EXEC))
        return false;
    uint32_t instruction = 0;
    copy_instruction(pc, &instruction, thumb);
    if (thumb && shadow_wide_load((uint16_t)instruction)) {
        if ((pc & (ILEMU_A32_PAGE_SIZE - 1U)) > ILEMU_A32_PAGE_SIZE - 4U)
            return false;
        uint16_t second;
        copy_instruction(pc + 2U, &second, true);
        instruction |= (uint32_t)second << 16U;
    }
    uint32_t regs[16];
    __builtin_memcpy_inline(regs, &context->arm_r0, sizeof(regs));
    struct ReadShadowLoad load;
    if (!shadow_decode(instruction, regs, context->arm_cpsr, address, &load))
        return false;
    shadow_complete(regs, &load, read_shadows[index]);
    __builtin_memcpy_inline(&context->arm_r0, regs, sizeof(regs));
    return true;
}

// RUN pins the page map until the trap returns. Validate both pages and reject shadow or
// unaligned reads before touching guest memory in signal context. Write
// guards leave reads enabled. Canonical arenas have immutable size seals.
static bool page_readable_snapshot(uint32_t address)
{
    const uint8_t flags = page_flags(address);
    return flags == PRIVATE_RO_PAGE || flags == PRIVATE_RW_PAGE ||
           flags == TRACKED_RO_PAGE || flags == TRACKED_RW_PAGE ||
           flags == CANONICAL_RW ||
           flags == (GUEST_MAPPED | ILEMU_A32_READ) ||
           flags == (GUEST_MAPPED | ILEMU_A32_READ | ILEMU_A32_WRITE);
}

static bool snapshot_words(uint32_t *out, uint32_t address, unsigned count)
{
    if (!address || (address & 3U) || !count || count > 16U)
        return false;
    const uint32_t bytes = count * 4U;
    if (address > UINT32_MAX - bytes + 1U)
        return false;
    const uint32_t end = address + bytes - 4U;
    if (!page_readable_snapshot(address))
        return false;
    if ((end ^ address) >= ILEMU_A32_PAGE_SIZE && !page_readable_snapshot(end))
        return false;
    for (unsigned i = 0; i < count; ++i)
        __builtin_memcpy_inline(out + i, (const void *)(address + 4U * i), 4);
    return true;
}

static bool record_register_call(mcontext_t *context)
{
    const unsigned n = (unsigned)register_count;
    const uint32_t pc = context->arm_pc - 4U;
    const uint32_t lr = context->arm_lr;
    if (n >= ILEMU_A32_MAX_REGISTER_CALLS || (context->arm_cpsr & (THUMB | 0x200U)) ||
        !pc || (pc & 3U) || (!(lr & 1U) && (lr & 3U)) ||
        page_flags(pc) != (GUEST_MAPPED | ILEMU_A32_READ | ILEMU_A32_EXEC))
        return false;
    uint32_t instruction;
    copy_instruction(pc, &instruction, false);
    if ((instruction >> 24U) != 0xefU)
        return false;
    for (unsigned k = 0; k < ILEMU_A32_MAX_REGISTER_CALLS; ++k) {
        if (!ilemu_a32_register_match(run_request.inline_data.entries, k,
                pc, instruction, context->arm_r0))
            continue;
        const unsigned words = ilemu_a32_stack_words(run_request.inline_data.entries[2 * k + 1]);
        uint32_t *stack = &register_calls[n][5];
        unsigned payload = words;
        if (words == 15) {
            const bool prefix = run_request.inline_data.entries[2 * k] & ILEMU_A32_REGISTER_REQUIRE_R0;
            payload = 16;
            if (!snapshot_words(stack, prefix ? context->arm_r1 : context->arm_r0, payload))
                return false;
        } else if (words >= 4) {
            const bool prefix = run_request.inline_data.entries[2 * k] & ILEMU_A32_REGISTER_REQUIRE_R0;
            const bool matrix = words == 8 || words == 13 || words == 14;
            const uint32_t count = prefix ? context->arm_r2 : context->arm_r1;
            payload = ilemu_a32_payload_words(words, count);
            if (!payload || (words <= 8 && count != 1) ||
                (matrix && (prefix ? context->arm_r3 : context->arm_r2)))
                return false;
            uint32_t address = prefix || matrix ? context->arm_r3 : context->arm_r2;
            if (prefix && matrix && !snapshot_words(&address, context->arm_sp, 1))
                return false;
            if (!snapshot_words(stack, address, payload))
                return false;
        } else if (words && !snapshot_words(stack, context->arm_sp, words)) {
            return false;
        }
        record_words += 5 + payload;
        register_calls[n][0] = k;
        __builtin_memcpy_inline(&register_calls[n][1], &context->arm_r0, 16);
        context->arm_pc = lr & ~1U;
        if (lr & 1U)
            context->arm_cpsr |= THUMB;
        ++register_count;
        // A full journal returns the post-call state. No subsequent guest
        // instruction executes before the owner replays the records.
        return register_count != ILEMU_A32_MAX_REGISTER_CALLS ||
               !(run_request.inline_data.entries[0] & ILEMU_A32_STOP_WHEN_FULL);
    }
    return false;
}

static bool sample_svc(mcontext_t *context)
{
    _Static_assert(__atomic_always_lock_free(1, 0), "sample flag");
    _Static_assert(ILEMU_A32_SLOT_EXTENSION + 12 + sizeof(IlemuA32Header) +
        sizeof(run_request) <= sizeof(exchange->request_bytes), "sample outside command");
    if (!exchange_active || parallel_run || runner_no_spin_next)
        return false;
    bool accepted = false;
    if (frame_state(&exchange->reply) == ILEMU_A32_LISTENING) {
        uint8_t *slot = sample_slot(exchange);
        __atomic_store_n(slot, 1, __ATOMIC_RELEASE);
        for (unsigned i = 0; i < 2048; ++i) {
            if (!__atomic_load_n(slot, __ATOMIC_RELAXED)) {
                // Acquire the two words once, only after the client has
                // published them. Polling an outstanding sample needs no DMB.
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                __builtin_memcpy_inline(&context->arm_r0, slot + 4, 2 * sizeof(uint32_t));
                accepted = true;
                break;
            }
            __asm__ volatile("yield");
        }
    }
    return accepted;
}

static bool read_monotonic(struct Carrier *carrier, uint64_t *now)
{
    const struct ClockParts previous = carrier->monotonic_stamp;
    uint64_t ticks = runner_frequency ? runner_cntvct() : 0;
    const uint64_t delta = ticks - carrier->anchor_ticks;
    struct ClockParts stamp;
    if (carrier->anchor_ticks && ticks >= carrier->anchor_ticks && delta < runner_frequency) {
        stamp = carrier->clock_anchor;
        stamp.nanoseconds += tick_nanoseconds((uint32_t)delta, runner_tick_scale);
        if (stamp.nanoseconds >= 1000000000U) {
            stamp.nanoseconds -= 1000000000U;
            ++stamp.seconds;
        }
    } else {
        const uint32_t limit = runner_frequency >> 15;
        uint64_t span;
        for (unsigned attempt = 0; ; ++attempt) {
            const long status = CALL(__NR_clock_gettime, CLOCK_MONOTONIC, &carrier->monotonic_stamp, 0);
            span = (runner_frequency ? runner_cntvct() : 0) - ticks;
            stamp = carrier->monotonic_stamp;
            if (status || stamp.seconds > INT32_MAX || stamp.nanoseconds >= 1000000000U) {
                carrier->monotonic_stamp = previous;
                carrier->anchor_ticks = 0;
                return false;
            }
            // Retry a cold sample once before leaving the guest clock unanchored.
            if (span <= limit || !trampoline_rw || attempt)
                break;
            ticks = runner_cntvct();
        }
        carrier->anchor_ticks = span <= limit ? ticks + (span >> 1) : 0;
        carrier->clock_anchor = stamp;
        if (trampoline_rw && carrier->anchor_ticks)
            publish_trampoline_clock(carrier->anchor_ticks,
                (uint64_t)stamp.seconds * 1000000000U + stamp.nanoseconds);
    }
    // CLOCK_MONOTONIC can slew behind the counter. Keep the raw anchor
    // so a correction never accumulates across successive seconds.
    if (stamp.seconds < previous.seconds ||
        (stamp.seconds == previous.seconds && stamp.nanoseconds < previous.nanoseconds))
        stamp = previous;
    carrier->monotonic_stamp = stamp;
    *now = (uint64_t)stamp.seconds * 1000000000U + stamp.nanoseconds;
    return true;
}

static bool read_guest_monotonic(struct Carrier *carrier, uint64_t *now)
{
    if (trampoline_rw) {
        if (trampoline_clock(now, false))
            return true;
        carrier->anchor_ticks = 0;
        return read_monotonic(carrier, now) && trampoline_clock(now, true);
    }
    uint64_t value;
    if (!read_monotonic(carrier, &value))
        return false;
    uint64_t floor = __atomic_load_n(&shared_guest_monotonic_ns, __ATOMIC_RELAXED);
    while (value > floor) {
        if (__atomic_compare_exchange_n(&shared_guest_monotonic_ns, &floor, value, true,
                __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            break;
    }
    *now = value < floor ? floor : value;
    return true;
}

static void return_clock(mcontext_t *context, uint64_t value)
{
    if (context->arm_ip == 116U) {
        const struct ClockParts parts = split_nanoseconds(value);
        context->arm_r0 = parts.seconds;
        context->arm_r1 = divide_u32_constant(parts.nanoseconds, 1000U);
    } else {
        context->arm_r0 = (uint32_t)value;
        context->arm_r1 = (uint32_t)(value >> 32);
    }
}

static bool sample_clock(struct Carrier *carrier, mcontext_t *context)
{
    const uint32_t number = context->arm_ip;
    uint64_t now;
    if ((number != 0U - 3U && number != 116U) || !read_guest_monotonic(carrier, &now))
        return false;
    const IlemuA32ClockOrigin *origin = &run_request.inline_data.results.origin;
    uint64_t host, value;
    __builtin_memcpy_inline(&host, origin->host, sizeof(host));
    __builtin_memcpy_inline(&value, origin->value, sizeof(value));
    const uint64_t elapsed = now > host ? now - host : 0;
    value = elapsed > UINT64_MAX - value ? UINT64_MAX : value + elapsed;
    return_clock(context, value);
    return true;
}

static bool darwin_svc(const mcontext_t *context)
{
    if (context->arm_cpsr & 0x200U)
        return false;
    const bool thumb = (context->arm_cpsr & THUMB) != 0;
    const uint32_t pc = context->arm_pc - (thumb ? 2U : 4U);
    if ((pc & (thumb ? 1U : 3U)) ||
        page_flags(pc) != (GUEST_MAPPED | ILEMU_A32_READ | ILEMU_A32_EXEC))
        return false;
    uint32_t instruction = 0;
    copy_instruction(pc, &instruction, thumb);
    return instruction == (thumb ? 0xdf80U : 0xef000080U);
}

// The run pins the map. Accept only sealed canonical storage or a
// private page already granted and journaled for this run. Never promote a
// page here. Validate all destinations before the first store so a fallback
// preserves the kernel's partial-copyout and EFAULT behavior.
static bool writable_clock_pair(uint32_t address)
{
    if (!address)
        return true;
    if ((address & 3U) || address > UINT32_MAX - 8U ||
        address % ILEMU_A32_PAGE_SIZE > ILEMU_A32_PAGE_SIZE - 8U)
        return false;
    const uint8_t flags = page_flags(address);
    return flags == CANONICAL_RW || flags == PRIVATE_RW_PAGE || flags == TRACKED_RW_PAGE;
}

// Entry is on the faulting pthread with guest TLS installed. No libc,
// owner rendezvous or peer interrupt on success.
static bool enter_thread_kernel(struct Carrier *carrier, mcontext_t *context)
{
    IlemuA32RunResult *result = carrier->result;
    // The armed timer bounds this read-only view. The smaller sample
    // mailbox limit applies only to calls that rendezvous with the owner.
    if (result->unix_calls == UINT8_MAX || result->fast_traps == UINT8_MAX)
        return false;
    const uint32_t number = context->arm_ip;
    // Only absolute time needs the task view among the negative traps.
    if (number > INT32_MAX && number != 0U - 3U) {
        if (number != 0x80000000U || context->arm_r3 != 3U)
            return false;
        context->arm_r0 = carrier->request->state.thread_pointer_read_only;
        ++result->fast_traps;
        return true;
    }
    const IlemuKernelView *view = carrier->async ? &carrier->async->view :
        &kernel_views[__atomic_load_n(&kernel_view_idx, __ATOMIC_ACQUIRE)];
    uint32_t value;
    if (number == 0U - 3U || number == 116U) {
        if (number == 116U && (!view->register_timeofday ||
            !ilemu_thread_entry_ordered(view, number, carrier->async ? 0 : (unsigned)register_count)))
            return false;
        uint64_t now;
        if (view->boot_host_ns == UINT64_MAX || !read_guest_monotonic(carrier, &now) ||
            now < view->boot_host_ns)
            return false;
        now -= view->boot_host_ns;
        if (number == 116U) {
            const uint64_t offset = view->wall_offset_ns;
            const uint64_t wall = offset > UINT64_MAX - now ? UINT64_MAX : now + offset;
            if (view->register_timeofday == ILEMU_TIMEOFDAY_COPYOUT) {
                if (!ilemu_timeofday_copyout(context->arm_r0, context->arm_r1,
                        context->arm_r2, wall, now, writable_clock_pair))
                    return false;
                context->arm_r0 = context->arm_r1 = 0;
            } else {
                return_clock(context, wall);
            }
        } else {
            return_clock(context, now);
            ++result->fast_traps;
            return true;
        }
    } else if (ilemu_thread_zero_result(&carrier->request->thread, number, context->arm_r0)) {
        context->arm_r0 = context->arm_r1 = 0;
    } else if (ilemu_thread_trap(view, &carrier->request->thread, number, context->arm_r1,
                   context->arm_r2, writable_clock_pair, &value)) {
        context->arm_r0 = value;
        if (number == 180U || number == 286U) {
            context->arm_cpsr |= 1U << 29;
            ++result->unix_calls;
            return true;
        }
        if (number == 372U)
            context->arm_r1 = 0;
    } else if (ilemu_kernel_identity(view, number, &value)) {
        context->arm_r0 = value;
        context->arm_r1 = 0;
    } else {
        return false;
    }
    context->arm_cpsr &= ~(1U << 29);
    ++result->unix_calls;
    return true;
}

static bool serve_svc_batch(struct Carrier *carrier, mcontext_t *context)
{
    const uint32_t opcode = (uint32_t)svc_batch_opcode;
    const uint32_t limit = opcode == ILEMU_A32_RUN_SVC_COPYOUT_EXTENDED
        ? ILEMU_A32_MAX_COPYOUT_COMPLETIONS : ILEMU_A32_MAX_SVC_COMPLETIONS;
    if ((uint32_t)svc_count >= limit)
        return false;

    const bool local_clock = opcode == ILEMU_A32_RUN_SVC_CLOCK;
    const bool sampled = (local_clock || opcode == ILEMU_A32_RUN_SVC_SAMPLE) && context->arm_ip &&
        context->arm_ip == run_request.inline_data.results.sampled_number;
    if (sampled) {
        if (!(local_clock ? sample_clock(carrier, context) : sample_svc(context)))
            return false;
    } else if (svc_results_size(opcode)) {
        unsigned i = 0;
        while (i < ILEMU_A32_MAX_SVC_RESULTS &&
               context->arm_ip != run_request.inline_data.results.fixed[i][0])
            ++i;
        if (!context->arm_ip || i == ILEMU_A32_MAX_SVC_RESULTS)
            return false;
        context->arm_r0 = run_request.inline_data.results.fixed[i][1];
        context->arm_r1 = 0;
    } else {
        const IlemuA32State *entry = &run_request.run.state;
        const uint32_t destination = entry->regs[2];
        if (context->arm_pc != entry->regs[15] || ((context->arm_cpsr ^ entry->cpsr) & THUMB) ||
            context->arm_ip != entry->regs[12] || context->arm_r1 || entry->regs[1] ||
            context->arm_r2 != destination || !destination || (destination & 3U))
            return false;
        // Only copy to an aligned word on a pinned private RW/NX page.
        if (page_flags(destination) != CANONICAL_RW)
            return false;
        *(volatile uint32_t *)(uintptr_t)destination = run_request.inline_data.copyout_value;
        context->arm_r0 = 0;
        context->arm_r1 = 0;
    }
    if (!sampled || context->arm_ip <= INT32_MAX)
        context->arm_cpsr &= ~(1U << 29);
    ++svc_count;
    return true;
}

static bool next_group_run(struct Carrier *carrier);
static const void *next_async_run(struct Carrier *carrier, const void *stopped_d);

static void handle_signal(int signal_number, siginfo_t *info, void *raw_context)
{
    ucontext_t *context = raw_context;
    const uintptr_t stack = (uintptr_t)context->uc_stack.ss_sp;
    if (!stack || (uintptr_t)context - stack >= sizeof(leader_stack.bytes))
        finish(1);
    const struct SignalStack *alternate =
        (const struct SignalStack *)(stack - offsetof(struct SignalStack, bytes));
    if (alternate->slot >= carrier_count)
        finish(1);
    struct Carrier *carrier = &carriers[alternate->slot];
    bool verified_darwin_svc = false;
    if (carrier->phase == GUEST && signal_number != ENTER_SIGNAL)
        verified_darwin_svc = translate_trampoline(&context->uc_mcontext,
            signal_number == SIGSYS && info->si_errno == SECCOMP_GUEST_SVC);
    if (signal_number == TIMEOUT_SIGNAL) {
        // Even a stale notification retires the cache. A pending timer
        // and a parent cancellation can coalesce into the same SIGUSR2.
        invalidate_watchdog(carrier);
        const bool parent = carrier->async && info->si_code == SI_TKILL && info->si_pid == parent_pid;
        if (carrier->phase != GUEST || (!parent && info->si_code != SI_TIMER))
            return;
        if (!carrier->async || !interrupted(carrier)) {
            // A stale parent signal can also mask a real timer expiry.
            if (timer_armed(carrier))
                return;
            if (carrier->async && quiescing() && park_guest(carrier, context->uc_mcontext.arm_pc))
                return;
        }
    }
    if (signal_number == ENTER_SIGNAL) {
        if (info->si_code != SI_TKILL || info->si_pid != process_id ||
            (carrier->phase != PROBE && carrier->phase != ENTERING))
            return;
        struct VfpContext *vfp = vfp_context(context);
        if (!vfp) {
            carrier->run_error = ENOTSUP;
            carrier->phase = IDLE;
        } else if (carrier->phase == PROBE) {
            carrier->phase = IDLE;
        } else {
            save_host(carrier, context);
            if (!enter_guest(carrier, context, vfp, carrier->request->state.d, read_tls_user_rw()))
                restore_host(carrier, context);
        }
        return;
    }
    if (carrier->phase != GUEST)
        finish(1);

    if (signal_number == SIGSEGV) {
        if (carrier->async) {
            vm_op_lock();
            const bool promoted = promote_guarded_page(carrier->async, info, &context->uc_mcontext) ||
                serve_read_shadow(info, &context->uc_mcontext);
            vm_op_unlock();
            if (promoted) {
                if (!quiescing() || park_guest(carrier, context->uc_mcontext.arm_pc))
                    return;
                signal_number = TIMEOUT_SIGNAL;
            }
        } else if (parallel_run) {
            // The permission table and the journal describe one shared
            // VM. Serialize first-write promotions, including two faults
            // queued by the kernel for the very same read-only page.
            while (__atomic_exchange_n(&guard_busy, 1, __ATOMIC_ACQUIRE))
                __asm__ volatile("yield");
            const bool promoted = promote_guarded_page(NULL, info, &context->uc_mcontext);
            __atomic_store_n(&guard_busy, 0, __ATOMIC_RELEASE);
            if (promoted)
                return;
        } else if (!register_count && (promote_guarded_page(NULL, info, &context->uc_mcontext) ||
                   serve_read_shadow(info, &context->uc_mcontext))) {
            return;
        }
    }
    if (signal_number == SIGSYS && info->si_errno == SECCOMP_GUEST_SVC) {
        // Kernel entries and SVC batches require the same exact #0x80
        // instruction. Decode once, keeping kernel dispatch priority.
        const bool kernel = carrier->request->reserved & ILEMU_A32_KERNEL_ENTRY;
        const bool batch = !carrier->async && svc_batch_opcode;
        if (!verified_darwin_svc && (kernel || batch))
            verified_darwin_svc = darwin_svc(&context->uc_mcontext);
        if (verified_darwin_svc &&
            ((kernel && enter_thread_kernel(carrier, &context->uc_mcontext)) ||
             (batch && serve_svc_batch(carrier, &context->uc_mcontext))))
            return;
        if (!carrier->async && register_calls_enabled && record_register_call(&context->uc_mcontext))
            return;
    }
    const uint32_t guest_rw = read_tls_user_rw();
    struct VfpContext *vfp = vfp_context(context);
    if (!vfp)
        finish(1);
    // Signals are masked here. Keep the interrupted TLS across a direct
    // RUN handoff. Only raw runner syscalls, lock-free atomics and inline
    // copies are safe until we restore host TLS on exit to the command loop.
    _Static_assert(__atomic_always_lock_free(sizeof(uint32_t), 0), "shared slot atomics");
    // An execute-only decode must not wait for its own VM reference.
    bool exclusive_decode = false;
    if (carrier->async) {
        // An exact Darwin SVC already established RX under this VM admission.
        if (!verified_darwin_svc) {
            const uint32_t pc = context->uc_mcontext.arm_pc;
            const uint32_t fetch = signal_number == SIGSYS ?
                pc - ((context->uc_mcontext.arm_cpsr & THUMB) ? 2 : 4) : pc;
            // A file-backed RX map can become accessible just before its flag
            // store. Synchronize only this miss, never the ordinary RX path.
            uint8_t flags = page_flags(fetch);
            if (signal_number == SIGSYS && !(flags & ILEMU_A32_EXEC)) {
                vm_op_lock();
                flags = page_flags(fetch);
                vm_op_unlock();
            }
            exclusive_decode = (flags & (ILEMU_A32_READ | ILEMU_A32_EXEC)) == ILEMU_A32_EXEC;
        }
        __atomic_store_n(&carrier->running, 0, __ATOMIC_SEQ_CST);
        if (interrupted(carrier))
            invalidate_watchdog(carrier);
        if (exclusive_decode) {
            leave_vm();
            begin_quiesce();
        }
    }
    stop_guest(carrier, signal_number, info, context, vfp, guest_rw, verified_darwin_svc);
    if (carrier->async) {
        if (signal_number == TIMEOUT_SIGNAL)
            carrier->result->reason = ILEMU_A32_TIMEOUT;
        if (exclusive_decode)
            end_quiesce();
        else
            leave_vm();
    }
    // A parked peer can outlive this group. After it publishes PARKED the
    // owner may change parallel_run, reset the image or hand us the stream.
    const bool parallel = parallel_run;
    const void *d = carrier->async ? next_async_run(carrier, vfp->d)
        : !parallel ? next_shared_run(carrier, vfp->d)
        : next_group_run(carrier) ? carrier->request->state.d : NULL;
    // A large inline journal or a withdrawn offer can leave the result
    // with resume_run. Preserve its D registers before restoring host VFP.
    if (!d && !parallel && !carrier->async && short_run_opcode && carrier->phase != REPLIED)
        __builtin_memcpy_inline(carrier->result->state.d, vfp->d, sizeof(vfp->d));
    if (d) {
        // Return through this kernel frame directly. Restore the original
        // coprocessor records before installing another thread's VFP state.
        vfp = restore_run_regspace(carrier, context);
        if (!vfp)
            finish(1);
        if (enter_guest(carrier, context, vfp, d, guest_rw))
            return;
        if (parallel || carrier->async)
            finish(1); // Other members may already have executed.
    }
    invalidate_watchdog(carrier);
    if (set_tls(carrier->host_tls_read_only, carrier->host_tls_user_rw, guest_rw))
        finish(1);
    restore_host(carrier, context);
}

static int prepare_signals(void)
{
    static const int signals[] = {
        ENTER_SIGNAL, TIMEOUT_SIGNAL, SIGSYS, SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE,
    };
    // SIGUSR2 is unblocked only in the guest frame. Each run arms or
    // verifies its timer before unblocking, including after an idle wait.
    const uint64_t timeout_mask = UINT64_C(1) << (TIMEOUT_SIGNAL - 1);
    const int error = syscall_error(runner_syscall(__NR_rt_sigprocmask, SIG_SETMASK,
                                                   (uintptr_t)&timeout_mask, 0,
                                                   sizeof(timeout_mask), 0, 0));
    if (error)
        return error;

    const struct KernelSigaction action = {
        .handler = handle_signal,
        .flags = SA_SIGINFO | SA_ONSTACK | 0x04000000u, /* SA_RESTORER */
        .restorer = runner_sigreturn,
        .mask = { UINT32_MAX, UINT32_MAX },
    };
    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i) {
        const long status = runner_syscall(__NR_rt_sigaction, signals[i],
                                           (uintptr_t)&action, 0, sizeof(action.mask), 0, 0);
        if (status < 0)
            return syscall_error(status);
    }
    return 0;
}

static int prepare_carrier(struct Carrier *carrier, struct SignalStack *stack)
{
    stack->slot = carrier->index;
    carrier->tid = gettid();
    carrier->host_tls_read_only = read_tls_read_only();
    carrier->host_tls_user_rw = read_tls_user_rw();
    const stack_t alternate = {
        .ss_sp = stack->bytes, .ss_size = sizeof(stack->bytes),
    };
    if (sigaltstack(&alternate, NULL) < 0)
        return errno;
    const struct sigevent event = {
        .sigev_notify = SIGEV_THREAD_ID, .sigev_signo = TIMEOUT_SIGNAL,
        .sigev_notify_thread_id = carrier->tid,
    };
    return syscall_error(CALL(__NR_timer_create, CLOCK_MONOTONIC, &event, &carrier->timer_id));
}

#define LOAD_WORD(field) \
    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, field))
#define MATCH(value, yes, no) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (value), (yes), (no))
#define ACCEPT BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
#define TRAP BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | SECCOMP_GUEST_SVC)
#define ALLOW_NUMBER(number) MATCH(number, 0, 1), ACCEPT
#define ALLOW_CHANNEL(number, fd) \
    MATCH(number, 0, 4), LOAD_WORD(args[0]), MATCH(fd, 0, 1), ACCEPT, TRAP

static bool alias_channel_available;
static const unsigned alias_receive_flags = MSG_DONTWAIT | MSG_CMSG_CLOEXEC;

static int install_svc_filter(const struct Carrier *carrier)
{
    /* Do not extend the old shared-alias or generic syscall site. This site
     * accepts only metadata queries for FD 0 and bounded canonical RW or
     * private immutable R/RX mmap2 calls. Close FD 0 before guest RUN. */
#define REQUIRE_WORD(field, value) LOAD_WORD(field), MATCH(value, 1, 0), TRAP
#define IMMUTABLE_FILTER \
    REQUIRE_WORD(args[4], ILEMU_A32_ALIAS_MAP_FD), \
    LOAD_WORD(args[1]), \
    BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, ILEMU_A32_MAX_RANGE, 0, 1), TRAP, \
    LOAD_WORD(args[2]), MATCH(PROT_READ, 1, 0), MATCH(PROT_READ | PROT_EXEC, 0, 1), \
    ACCEPT, TRAP
#define CANONICAL_FILTER \
    LOAD_WORD(nr), \
    MATCH(__NR_fstat64, 0, 7), \
    REQUIRE_WORD(args[0], ILEMU_A32_ALIAS_MAP_FD), \
    REQUIRE_WORD(args[1], (uintptr_t)&canonical_stat), \
    ACCEPT, \
    MATCH(__NR_fcntl64, 0, 11), \
    REQUIRE_WORD(args[0], ILEMU_A32_ALIAS_MAP_FD), \
    REQUIRE_WORD(args[2], 0), \
    LOAD_WORD(args[1]), MATCH(F_GETFL, 1, 0), MATCH(F_GET_SEALS, 0, 1), \
    ACCEPT, TRAP, \
    MATCH(__NR_mmap2, 1, 0), TRAP, \
    LOAD_WORD(args[0]), \
    BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, ILEMU_A32_ALIAS_MIN_ADDRESS, 1, 0), TRAP, \
    BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, ILEMU_A32_PAGE_SIZE - 1U, 0, 1), TRAP, \
    BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, UINT32_MAX - ILEMU_A32_PAGE_SIZE + 1U, 0, 1), TRAP, \
    LOAD_WORD(args[1]), \
    BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, ILEMU_A32_PAGE_SIZE - 1U, 0, 1), TRAP, \
    LOAD_WORD(args[3]), MATCH(MAP_PRIVATE | MAP_FIXED_NOREPLACE, 0, immutable_rules), \
    IMMUTABLE_FILTER, \
    LOAD_WORD(args[1]), \
    BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, ILEMU_A32_MAX_CANONICAL_RANGE * ILEMU_A32_PAGE_SIZE, 0, 1), TRAP, \
    REQUIRE_WORD(args[2], PROT_READ | PROT_WRITE), \
    REQUIRE_WORD(args[3], MAP_SHARED | MAP_FIXED_NOREPLACE), \
    REQUIRE_WORD(args[4], ILEMU_A32_ALIAS_MAP_FD), \
    LOAD_WORD(args[5]), BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, ILEMU_A32_CANONICAL_SLOTS, 0, 1), TRAP, \
    ACCEPT
    IlemuA32AsyncChannel *channel = carrier->async ? carrier->async->frames : NULL;
    // The cross-process wait is limited to the request word, the parked
    // state and a fixed timeout. Only the client can issue the matching wake.
#define REQUEST_WAIT_FILTER(address, enabled) \
    REQUIRE_WORD(args[0], address), \
    REQUIRE_WORD(args[1], FUTEX_WAIT), \
    REQUIRE_WORD(args[2], ILEMU_A32_WAITING), \
    REQUIRE_WORD(args[3], (uintptr_t)&request_timeout), \
    BPF_STMT(BPF_RET | BPF_K, (enabled) ? SECCOMP_RET_ALLOW : \
        (SECCOMP_RET_TRAP | SECCOMP_GUEST_SVC))
    // Dispatch by operation, then require the exact slot and arguments.
#define EXCHANGE_FILTER(frames, enabled, channel) \
    LOAD_WORD(args[1]), MATCH(FUTEX_WAKE, 0, reply_wake_rules), \
    REPLY_WAKE_FILTER(frames, channel), \
    REQUEST_WAIT_FILTER(channel ? (uintptr_t)&(channel)->request.state : (frames) ? (uintptr_t)&(frames)->request.state : 0, enabled)
#define REPLY_WAKE_FILTER(frames, channel) \
    REQUIRE_WORD(args[0], channel ? (uintptr_t)&(channel)->reply.state : (frames) ? (uintptr_t)&(frames)->reply.state : 0), \
    REQUIRE_WORD(args[2], 1), REQUIRE_WORD(args[3], 0), \
    BPF_STMT(BPF_RET | BPF_K, (frames) ? SECCOMP_RET_ALLOW : \
        (SECCOMP_RET_TRAP | SECCOMP_GUEST_SVC))
    // Restrict private futex operations to the fixed mailbox array.
#define WORKER_FILTER \
    LOAD_WORD(nr), \
    MATCH(__NR_futex, 0, 13), \
    LOAD_WORD(args[0]), \
    BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uintptr_t)worker_states, 1, 0), TRAP, \
    BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uintptr_t)(worker_states + carrier_count + 1 + LOCK_COUNT), 0, 1), TRAP, \
    REQUIRE_WORD(args[3], 0), \
    LOAD_WORD(args[1]), MATCH(FUTEX_WAIT_PRIVATE, 1, 0), MATCH(FUTEX_WAKE_PRIVATE, 0, 1), \
    ACCEPT, TRAP, \
    MATCH(__NR_sched_setscheduler, 1, 0), TRAP, \
    REQUIRE_WORD(args[0], 0), \
    REQUIRE_WORD(args[2], (uintptr_t)&normal_priority), \
    LOAD_WORD(args[1]), MATCH(SCHED_OTHER, 1, 0), MATCH(SCHED_BATCH, 0, 1), \
    ACCEPT, TRAP
    enum {
        immutable_rules = sizeof((struct sock_filter[]){ IMMUTABLE_FILTER }) / sizeof(struct sock_filter),
        canonical_rules = sizeof((struct sock_filter[]){ CANONICAL_FILTER }) / sizeof(struct sock_filter),
        reply_wake_rules = sizeof((struct sock_filter[]){ REPLY_WAKE_FILTER((IlemuA32RunExchange *)0, (IlemuA32AsyncChannel *)0) }) / sizeof(struct sock_filter),
        exchange_rules = sizeof((struct sock_filter[]){ EXCHANGE_FILTER((IlemuA32RunExchange *)0, false, (IlemuA32AsyncChannel *)0) }) / sizeof(struct sock_filter),
        worker_rules = sizeof((struct sock_filter[]){ WORKER_FILTER }) / sizeof(struct sock_filter),
    };
    const uintptr_t syscall_pc = (uintptr_t)runner_syscall_return;
    const uintptr_t sigreturn_pc = (uintptr_t)runner_sigreturn_return;
    // The ARM32 seccomp PC points after SVC. Syscalls are restricted even if
    // execution reaches the runner's own syscall instructions.
    struct sock_filter filter[] = {
        LOAD_WORD(arch),
        MATCH(AUDIT_ARCH_ARM, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_THREAD),
        LOAD_WORD(instruction_pointer),
        MATCH((uintptr_t)runner_canonical_syscall_return, 0, canonical_rules),
        CANONICAL_FILTER,
        MATCH((uintptr_t)runner_worker_syscall_return, 0, worker_rules),
        WORKER_FILTER,
        MATCH(sigreturn_pc, 0, 4),
        LOAD_WORD(nr), MATCH(__NR_rt_sigreturn, 0, 1), ACCEPT, TRAP,
        MATCH(syscall_pc, 1, 0), TRAP,
        LOAD_WORD(nr),
        ALLOW_CHANNEL(__NR_read, ILEMU_A32_SOCKET_FD),
        ALLOW_CHANNEL(__NR_writev, reply_fd),
        MATCH(__NR_futex, 0, exchange_rules),
        EXCHANGE_FILTER(exchange, request_wait_enabled, channel),
        MATCH(__NR_mremap, 0, 21),
        REQUIRE_WORD(args[0], staging_base),
        REQUIRE_WORD(args[3], MREMAP_FIXED | MREMAP_MAYMOVE),
        LOAD_WORD(args[1]),
        MATCH(0, 0, 1), TRAP,
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, ILEMU_A32_PAGE_SIZE - 1U, 0, 1), TRAP,
        BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, ILEMU_A32_SLOT_EXTENSION, 0, 1), TRAP,
        BPF_STMT(BPF_MISC | BPF_TAX, 0),
        LOAD_WORD(args[2]), BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_X, 0, 1, 0), TRAP,
        LOAD_WORD(args[4]), BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, ILEMU_A32_ALIAS_MIN_ADDRESS, 1, 0), TRAP,
        BPF_STMT(BPF_RET | BPF_K, staging_base ? SECCOMP_RET_ALLOW : SECCOMP_RET_TRAP | SECCOMP_GUEST_SVC),
        ALLOW_NUMBER(__NR_exit_group),
        ALLOW_NUMBER(__NR_munmap),
        ALLOW_NUMBER(__NR_mprotect),
        ALLOW_NUMBER(__NR_mincore),
        ALLOW_NUMBER(__NR_timer_settime),
        ALLOW_NUMBER(__NR_timer_gettime),
        ALLOW_NUMBER(__ARM_NR_set_tls),
        ALLOW_NUMBER(__ARM_NR_cacheflush),

        TRANSFER_DISCARD_FILTER,

        MATCH(__NR_clock_gettime, 0, 7),
        REQUIRE_WORD(args[0], CLOCK_MONOTONIC),
        REQUIRE_WORD(args[1], (uintptr_t)&carrier->monotonic_stamp),
        ACCEPT,

        MATCH(__NR_tgkill, 0, 8),
        LOAD_WORD(args[0]), MATCH(process_id, 0, 5),
        LOAD_WORD(args[1]), MATCH(carrier->tid, 0, 3),
        LOAD_WORD(args[2]), MATCH(ENTER_SIGNAL, 0, 1),
        ACCEPT, TRAP,

        MATCH(__NR_recvmsg, 0, 6),
        LOAD_WORD(args[0]), MATCH(ILEMU_A32_ALIAS_CHANNEL_FD, 0, 3),
        LOAD_WORD(args[2]), MATCH(alias_receive_flags, 0, 1),
        ACCEPT, TRAP,
        MATCH(__NR_close, 0, 4),
        LOAD_WORD(args[0]), MATCH(ILEMU_A32_ALIAS_MAP_FD, 0, 1),
        ACCEPT, TRAP,

        MATCH(__NR_mmap2, 1, 0), TRAP,
        LOAD_WORD(args[3]), MATCH(MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, 0, 6),
        LOAD_WORD(args[4]), MATCH(UINT32_MAX, 0, 3),
        LOAD_WORD(args[5]), MATCH(0, 0, 1),
        ACCEPT, TRAP,
        MATCH(MAP_SHARED | MAP_FIXED_NOREPLACE, 0, 11),
        LOAD_WORD(args[0]), BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, ILEMU_A32_ALIAS_MIN_ADDRESS, 0, 9),
        LOAD_WORD(args[1]), MATCH(ILEMU_A32_PAGE_SIZE, 0, 7),
        LOAD_WORD(args[2]), MATCH(PROT_READ, 0, 5),
        LOAD_WORD(args[4]), MATCH(ILEMU_A32_ALIAS_MAP_FD, 0, 3),
        LOAD_WORD(args[5]), MATCH(0, 0, 1),
        ACCEPT, TRAP,
    };
#undef WORKER_FILTER
#undef EXCHANGE_FILTER
#undef REPLY_WAKE_FILTER
#undef REQUEST_WAIT_FILTER
#undef IMMUTABLE_FILTER
#undef CANONICAL_FILTER
#undef REQUIRE_WORD
    const struct sock_fprog program = { .len = sizeof(filter) / sizeof(filter[0]), .filter = filter };
    if (prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) < 0 ||
        prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program, 0L, 0L) < 0)
        return errno;
    return 0;
}

static bool valid_sized_range(const IlemuA32Range *range, uint32_t limit)
{
    return range->size && range->size <= limit &&
        ((range->address | range->size) & (ILEMU_A32_PAGE_SIZE - 1)) == 0 &&
        (uint64_t)range->address + range->size <= UINT32_MAX;
}

static bool valid_range(const IlemuA32Range *range)
{
    return valid_sized_range(range, ILEMU_A32_MAX_RANGE);
}

// Range repairs can run with guest TLS, including their rollback. Prevent
// the compiler from turning a variable-length flag fill into a libc call.
static void fill_page_flags(volatile uint8_t *flags, size_t count, uint8_t value)
{
    // One release fence publishes the entire mapping to acquire readers
    // of any individual flag. Each byte is still independently atomic.
    __atomic_thread_fence(__ATOMIC_RELEASE);
    for (size_t i = 0; i < count; ++i)
        __atomic_store_n(&flags[i], value, __ATOMIC_RELAXED);
}

static int map_anonymous(const IlemuA32Range *range, int protection)
{
    const long mapped = runner_syscall(__NR_mmap2, range->address, range->size, protection,
                                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                                       (uintptr_t)-1, 0);
    const int error = syscall_error(mapped);
    if (error)
        return error;
    if ((uint32_t)mapped != range->address) {
        if (CALL(__NR_munmap, mapped, range->size, 0) < 0)
            finish(1);
        // Old kernels can ignore MAP_FIXED_NOREPLACE. Check ownership of
        // the requested range before classifying an exact-address refusal.
        for (uint32_t offset = 0; offset < range->size; offset += ILEMU_A32_PAGE_SIZE) {
            unsigned char resident;
            if (CALL(__NR_mincore, range->address + offset, ILEMU_A32_PAGE_SIZE, &resident) == 0)
                return EEXIST;
        }
        return EADDRNOTAVAIL;
    }
    return 0;
}

static void record_mapping(const IlemuA32Range *range)
{
    const size_t first = range->address / ILEMU_A32_PAGE_SIZE, count = range->size / ILEMU_A32_PAGE_SIZE;
    fill_page_flags(pages + first, count, GUEST_MAPPED | range->protection);
    update_occupancy(first, count, true);
}

static int map_range(const IlemuA32Range *range)
{
    const int error = map_anonymous(range, native_protection(range->protection));
    if (!error)
        record_mapping(range);
    return error;
}

static void handle_anywhere_probe(const IlemuA32Header *header)
{
    IlemuA32Range range;
    if (header->payload_size != sizeof(range) || !read_all(&range, sizeof(range)))
        finish(1);
    int error = EINVAL;
    if (range.address >= ILEMU_A32_ALIAS_MIN_ADDRESS && range.size &&
        !range.protection && !((range.address | range.size) & (ILEMU_A32_PAGE_SIZE - 1U)) &&
        (uint64_t)range.address + range.size <= UINT32_MAX) {
        error = 0;
        for (uint32_t offset = 0; offset < range.size; offset += ILEMU_A32_PAGE_SIZE) {
            if (page_flags(range.address + offset) != 0) {
                error = EALREADY;
                break;
            }
        }
        if (!error) {
            // The stopped helper only creates exact guest mappings after
            // startup. Test the whole range without modifying its page table.
            const long mapped = runner_syscall(__NR_mmap2, range.address, range.size,
                PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                (uintptr_t)-1, 0);
            error = syscall_error(mapped);
            if (!error) {
                if (CALL(__NR_munmap, mapped, range.size, 0) < 0)
                    finish(1);
                if ((uint32_t)mapped != range.address)
                    error = EADDRNOTAVAIL;
            }
        }
    }
    reply(header->opcode, error, NULL, 0);
}

static bool mapped_prefix(uint32_t base, uint32_t page_count)
{
    // mincore returns ENOMEM across a hole. Residency bits are irrelevant.
    // One byte per 4 KiB page fits in transfer for the whole ARM32 range.
    transfer_dirty = true;
    const long status = CALL(__NR_mincore, base, page_count * ILEMU_A32_PAGE_SIZE, transfer);
    if (page_count > ILEMU_A32_PAGE_SIZE)
        discard_transfer();
    return status == 0;
}

static uint32_t blocking_run_end(uint32_t base, uint32_t limit)
{
    const uint32_t max_pages = (limit - base) / ILEMU_A32_PAGE_SIZE;
    uint32_t mapped = 1; // The first blocking page is already known.
    uint32_t candidate = 2;
    while (candidate <= max_pages && mapped_prefix(base, candidate)) {
        mapped = candidate;
        candidate *= 2;
    }
    uint32_t upper = candidate <= max_pages ? candidate - 1U : max_pages;
    while (mapped < upper) {
        const uint32_t middle = mapped + (upper - mapped + 1U) / 2U;
        if (mapped_prefix(base, middle))
            mapped = middle;
        else
            upper = middle - 1U;
    }
    return base + mapped * ILEMU_A32_PAGE_SIZE;
}

static int probe_exact_range(uint32_t base, uint32_t size)
{
    const long mapped = runner_syscall(__NR_mmap2, base, size,
        PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, (uintptr_t)-1, 0);
    const int error = syscall_error(mapped);
    if (error)
        return error;
    if (CALL(__NR_munmap, mapped, size, 0) < 0)
        finish(1);
    return (uint32_t)mapped == base ? 0 : EADDRNOTAVAIL;
}

static uint32_t find_host_blocker(uint32_t base, uint32_t size, int error)
{
    // Bisect the failed interval. An exact refusal of either half retains
    // a known obstruction; a successful lower half leaves only the upper.
    while (size > ILEMU_A32_PAGE_SIZE) {
        const uint32_t lower = (size / ILEMU_A32_PAGE_SIZE / 2U) * ILEMU_A32_PAGE_SIZE;
        error = probe_exact_range(base, lower);
        if (error == EEXIST || error == EADDRNOTAVAIL) {
            size = lower;
        } else if (!error) {
            base += lower;
            size -= lower;
            error = EADDRNOTAVAIL; // No exact status for the upper half yet.
        } else {
            return 0;
        }
    }
    if (error == EEXIST || mapped_prefix(base, 1))
        return base;
    // Exceptional VMAs without a mincore result can still report EEXIST.
    return probe_exact_range(base, ILEMU_A32_PAGE_SIZE) == EEXIST ? base : 0;
}

static uint32_t find_anywhere_range(const IlemuA32FindRange *range)
{
    uint32_t base = range->address;
    while ((uint64_t)base + range->size <= range->limit) {
        const uint32_t end = base + range->size;
        uint32_t blocked = base;
        while (blocked != end && !page_flags(blocked))
            blocked += ILEMU_A32_PAGE_SIZE;
        if (blocked == end) {
            const int error = probe_exact_range(base, range->size);
            if (!error)
                return base;
            if (error != EEXIST && error != EADDRNOTAVAIL)
                return 0;
            blocked = find_host_blocker(base, range->size, error);
            if (!blocked)
                return 0;
        }
        base = blocking_run_end(blocked, range->limit);
    }
    return 0;
}

static void handle_anywhere_search(const IlemuA32Header *header)
{
    IlemuA32FindRange range;
    if (header->payload_size != sizeof(range) || !read_all(&range, sizeof(range)))
        finish(1);
    if (range.address < ILEMU_A32_ALIAS_MIN_ADDRESS || !range.size ||
        ((range.address | range.size | range.limit) & (ILEMU_A32_PAGE_SIZE - 1U)) ||
        (uint64_t)range.address + range.size > range.limit) {
        reply(header->opcode, EINVAL, NULL, 0);
        return;
    }
    const uint32_t found = find_anywhere_range(&range);
    reply(header->opcode, 0, &found, sizeof(found));
}

static int receive_alias_fd(uint32_t expected_token)
{
    uint32_t token = 0;
    struct iovec payload = { &token, sizeof(token) };
    union {
        struct cmsghdr align;
        uint8_t bytes[CMSG_SPACE(sizeof(int))];
    } control = { 0 };
    struct msghdr message = {
        .msg_iov = &payload,
        .msg_iovlen = 1,
        .msg_control = control.bytes,
        .msg_controllen = sizeof(control.bytes),
    };
    // Do not resume guest execution if a queued descriptor cannot be matched.
    if (CALL(__NR_recvmsg, ILEMU_A32_ALIAS_CHANNEL_FD, &message, alias_receive_flags) != sizeof(token) ||
        !token || token != expected_token || (message.msg_flags & (MSG_CTRUNC | MSG_TRUNC)))
        finish(1);
    struct cmsghdr *rights = CMSG_FIRSTHDR(&message);
    if (!rights || rights->cmsg_level != SOL_SOCKET || rights->cmsg_type != SCM_RIGHTS ||
        rights->cmsg_len != CMSG_LEN(sizeof(int)) || CMSG_NXTHDR(&message, rights))
        finish(1);
    int fd;
    __builtin_memcpy_inline(&fd, CMSG_DATA(rights), sizeof(fd));
    if (fd != ILEMU_A32_ALIAS_MAP_FD)
        finish(1);
    return fd;
}

static void handle_data_alias(const IlemuA32Header *header)
{
    IlemuA32DataAlias request;
    if (!alias_channel_available || header->payload_size != sizeof(request) ||
        !read_all(&request, sizeof(request)))
        finish(1);
    const int fd = receive_alias_fd(request.token);
    int error = EINVAL;
    const uint32_t base = request.base;
    if (base >= ILEMU_A32_ALIAS_MIN_ADDRESS &&
        !(base & (ILEMU_A32_PAGE_SIZE - 1)) && base <= UINT32_MAX - ILEMU_A32_PAGE_SIZE) {
        if (page_flags(base) != 0) {
            error = EALREADY;
        } else {
            const long mapped = runner_syscall(__NR_mmap2, base, ILEMU_A32_PAGE_SIZE,
                PROT_READ, MAP_SHARED | MAP_FIXED_NOREPLACE, fd, 0);
            error = syscall_error(mapped);
            if (!error && (uint32_t)mapped != base) {
                if (CALL(__NR_munmap, mapped, ILEMU_A32_PAGE_SIZE, 0) < 0)
                    finish(1);
                error = EADDRNOTAVAIL;
            } else if (!error) {
                update_occupancy(base / ILEMU_A32_PAGE_SIZE, 1, true);
                __atomic_store_n(&pages[base / ILEMU_A32_PAGE_SIZE], GUEST_MAPPED | GUEST_DATA_ALIAS | ILEMU_A32_READ, __ATOMIC_RELEASE);
            }
        }
    }
    if (CALL(__NR_close, fd, 0, 0) < 0)
        finish(1);
    reply(header->opcode, error, NULL, 0);
}

static int map_immutable(const IlemuA32Immutable *request, int fd)
{
    const IlemuA32Range *range = &request->range;
    const uint32_t base = range->address;
    const uint32_t first = base / ILEMU_A32_PAGE_SIZE;
    const uint32_t count = range->size / ILEMU_A32_PAGE_SIZE;
    if (!valid_sized_range(range, ILEMU_A32_MAX_IMMUTABLE_RUN) ||
        request->offset_pages > UINT32_MAX - (count - 1U) || base < ILEMU_A32_ALIAS_MIN_ADDRESS ||
        (range->protection != ILEMU_A32_READ &&
         range->protection != (ILEMU_A32_READ | ILEMU_A32_EXEC)))
        return EINVAL;
    for (uint32_t i = first; i < first + count; ++i)
        if (pages[i])
            return EEXIST;
    const long flags = runner_canonical_syscall(__NR_fcntl64, fd, F_GETFL, 0, 0, 0, 0);
    if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY ||
        runner_canonical_syscall(__NR_fstat64, fd, (uintptr_t)&canonical_stat, 0, 0, 0, 0) < 0 ||
        !S_ISREG(canonical_stat.st_mode) || (canonical_stat.st_mode & 0222) ||
        canonical_stat.st_size < 0 || (uint64_t)canonical_stat.st_size <
            (uint64_t)request->offset_pages * ILEMU_A32_PAGE_SIZE + range->size)
        return EACCES;
    // One validated FD and receipt for adjacent windows. Keep every mmap2
    // within the existing seccomp bound. Publish only after the last window,
    // rolling back exactly our prefix on an old-kernel relocation or failure.
    for (uint32_t done = 0; done < range->size;) {
        uint32_t size = range->size - done;
        if (size > ILEMU_A32_MAX_RANGE)
            size = ILEMU_A32_MAX_RANGE;
        const long mapped = runner_canonical_syscall(__NR_mmap2, base + done, size,
            native_protection(range->protection), MAP_PRIVATE | MAP_FIXED_NOREPLACE,
            fd, request->offset_pages + done / ILEMU_A32_PAGE_SIZE);
        int error = syscall_error(mapped);
        if (!error && (uint32_t)mapped != base + done) {
            if (CALL(__NR_munmap, mapped, size, 0) < 0)
                finish(1);
            error = EADDRNOTAVAIL;
        }
        if (error) {
            if (done && CALL(__NR_munmap, base, done, 0) < 0)
                finish(1);
            return error;
        }
        done += size;
    }
    set_immutable_pages(first, count, true);
    record_mapping(range);
    return 0;
}

static void handle_immutable(const struct Carrier *owner, const IlemuA32Header *header)
{
    IlemuA32Immutable request;
    if (owner->phase != IDLE || !alias_channel_available ||
        header->payload_size != sizeof(request) || !read_all(&request, sizeof(request)))
        finish(1);
    const int fd = receive_alias_fd(request.token);
    const int error = map_immutable(&request, fd);
    if (CALL(__NR_close, fd, 0, 0) < 0)
        finish(1);
    reply(header->opcode, error, NULL, 0);
}

static int map_canonical_page(const IlemuA32CanonicalPage *request, int fd)
{
    const uint32_t base = request->base;
    const uint32_t count = request->page_count;
    if (!count || count > ILEMU_A32_MAX_CANONICAL_RANGE)
        return EINVAL;
    const uint32_t size = count * ILEMU_A32_PAGE_SIZE;
    if (base < ILEMU_A32_ALIAS_MIN_ADDRESS ||
        (base & (ILEMU_A32_PAGE_SIZE - 1U)) || base > UINT32_MAX - size ||
        (request->byte_offset & (ILEMU_A32_PAGE_SIZE - 1U)) ||
        request->byte_offset > ILEMU_A32_CANONICAL_BYTES - size)
        return EINVAL;
    for (uint32_t i = 0; i < count; ++i)
        if (page_flags(base + i * ILEMU_A32_PAGE_SIZE))
            return EEXIST;

    const long flags = runner_canonical_syscall(__NR_fcntl64, fd, F_GETFL, 0, 0, 0, 0);
    if (flags < 0)
        return syscall_error(flags);
    if ((flags & O_ACCMODE) != O_RDWR)
        return EACCES;
    const long seals = runner_canonical_syscall(__NR_fcntl64, fd, F_GET_SEALS, 0, 0, 0, 0);
    if (seals < 0)
        return syscall_error(seals);
    if ((seals & (F_SEAL_GROW | F_SEAL_SHRINK)) != (F_SEAL_GROW | F_SEAL_SHRINK))
        return EPERM;
    // Check size after reading irreversible seals so another holder cannot
    // truncate the arena after validation or induce an out-of-bounds SIGBUS.
    const long stat_result = runner_canonical_syscall(__NR_fstat64, fd,
        (uintptr_t)&canonical_stat, 0, 0, 0, 0);
    if (stat_result < 0)
        return syscall_error(stat_result);
    if (!S_ISREG(canonical_stat.st_mode) ||
        canonical_stat.st_size != ILEMU_A32_CANONICAL_BYTES)
        return EINVAL;

    const long mapped = runner_canonical_syscall(__NR_mmap2, base, size,
        PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED_NOREPLACE, fd,
        request->byte_offset / ILEMU_A32_PAGE_SIZE);
    const int error = syscall_error(mapped);
    if (error)
        return error;
    if ((uint32_t)mapped != base) {
        if (CALL(__NR_munmap, mapped, size, 0) < 0)
            finish(1);
        return EADDRNOTAVAIL;
    }
    fill_page_flags(&pages[base / ILEMU_A32_PAGE_SIZE], count, CANONICAL_RW);
    update_occupancy(base / ILEMU_A32_PAGE_SIZE, count, true);
    return 0;
}

static int install_canonical_page(const IlemuA32CanonicalPage *request)
{
    const int fd = receive_alias_fd(request->token);
    const int error = map_canonical_page(request, fd);
    if (CALL(__NR_close, fd, 0, 0) < 0)
        finish(1);
    return error;
}

static void handle_canonical_page(const struct Carrier *owner, const IlemuA32Header *header)
{
    IlemuA32CanonicalPage request;
    if (owner->phase != IDLE || !alias_channel_available || header->payload_size != sizeof(request) ||
        !read_all(&request, sizeof(request)))
        finish(1);
    if (header->opcode == ILEMU_A32_MAP_CANONICAL_PAGE)
        request.page_count = request.page_count ? 0 : 1;
    const int error = install_canonical_page(&request);
    reply(header->opcode, error, NULL, 0);
}

static int change_range(const IlemuA32Range *range, uint32_t opcode)
{
    const uint32_t first = range->address / ILEMU_A32_PAGE_SIZE;
    uint8_t *flags = &pages[first];
    const size_t count = range->size / ILEMU_A32_PAGE_SIZE;
    if (opcode == ILEMU_A32_UNMAP) {
        // UNMAP always runs quiesced. Check all ownership bits before
        // touching the VMA, without an acquire barrier for every page.
        const uint32_t mask = UINT32_C(0x01010101) * GUEST_MAPPED;
        size_t i = 0;
        for (; i + 4 <= count; i += 4) {
            uint32_t word;
            __builtin_memcpy_inline(&word, flags + i, sizeof(word));
            if ((word & mask) != mask)
                return ENOENT;
        }
        for (; i < count; ++i)
            if (!(flags[i] & GUEST_MAPPED))
                return ENOENT;
        const long status = CALL(__NR_munmap, range->address, range->size, 0);
        if (status < 0)
            return syscall_error(status);
        // No concurrent readers until end_quiesce. Fixed inline stores
        // keep this path independent of libc and the guest TLS registers.
        for (i = 0; i + 32 <= count; i += 32) {
            __builtin_memset_inline(flags + i, 0, 32);
            // Prevent loop idiom recognition from recreating __aeabi_memclr.
            __asm__ volatile("" ::: "memory");
        }
        if (i < count)
            fill_page_flags(flags + i, count - i, 0);
        update_occupancy(first, count, false);
        set_immutable_pages(first, count, false);
        return 0;
    }
    // A failed multi-VMA mprotect can leave a changed prefix. From then
    // on always ask the kernel, even when the recorded protections match.
    static bool uncertain;
    const int protection = native_protection(range->protection);
    const uint8_t target = GUEST_MAPPED | range->protection;
    bool change = uncertain, update = false, aliases = false;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t before = flags[i];
        if ((before & GUEST_CANONICAL_PAGE) || immutable_page(first + i))
            return EPERM;
        if (before & GUEST_DATA_ALIAS) {
            if (range->protection & ~(ILEMU_A32_READ | ILEMU_A32_WRITE))
                return EINVAL;
            aliases = true;
        }
        update |= (before & ~GUEST_DATA_ALIAS) != target;
        change |= native_protection(before) != protection;
    }
    if (change) {
        const long status = CALL(__NR_mprotect, range->address, range->size, protection);
        if (status < 0) {
            uncertain = true;
            return syscall_error(status);
        }
    }
    // One publication for an ordinary range, preserving alias tags only
    // where present. A guard-only transition still changes journal policy.
    if (update) {
        if (!aliases) {
            fill_page_flags(flags, count, target);
        } else {
            __atomic_thread_fence(__ATOMIC_RELEASE);
            for (size_t i = 0; i < count; ++i)
                __atomic_store_n(&flags[i], (flags[i] & GUEST_DATA_ALIAS) | target, __ATOMIC_RELAXED);
        }
    }
    if (range->protection & ILEMU_A32_EXEC) {
        return syscall_error(CALL(__ARM_NR_cacheflush, range->address,
                                  range->address + range->size, 0));
    }
    return 0;
}

static int transfer_page(uint32_t address, uint8_t *buffer, bool push)
{
    const uint8_t flags = page_flags(address);
    if ((flags & GUEST_CANONICAL_PAGE) || immutable_page(address / ILEMU_A32_PAGE_SIZE))
        return EPERM;
    const int before = native_protection(flags);
    const int required = push ? PROT_READ | PROT_WRITE : PROT_READ;
    const bool change = (before & required) != required;
    if (change) {
        const long status = CALL(__NR_mprotect, address, ILEMU_A32_PAGE_SIZE, required);
        if (status < 0)
            return syscall_error(status);
    }

    void *memory = (void *)(uintptr_t)address;
    if (push)
        copy_page_bytes(memory, buffer, ILEMU_A32_PAGE_SIZE);
    else
        copy_page_bytes(buffer, memory, ILEMU_A32_PAGE_SIZE);

    if (change && CALL(__NR_mprotect, address, ILEMU_A32_PAGE_SIZE, before) < 0)
        finish(1);
    if (push && (flags & ILEMU_A32_EXEC))
        return syscall_error(CALL(__ARM_NR_cacheflush, address, address + ILEMU_A32_PAGE_SIZE, 0));
    return 0;
}

// PUSH runs with the guests stopped. All qualifying anonymous mirrors
// have the same native RO protection. Preserve each page's guard tag.
static int push_readonly_range(const IlemuA32Range *range, const uint8_t *data)
{
    const uint32_t base = range->address, size = range->size;
    const int error = syscall_error(CALL(__NR_mprotect, base, size, PROT_READ | PROT_WRITE));
    if (!error)
        copy_page_bytes((void *)(uintptr_t)base, data, size);
    // Even a failed mprotect may have changed a prefix. Restore the entire
    // range and never retry page by page against unchanged host certificates.
    if (CALL(__NR_mprotect, base, size, PROT_READ) < 0)
        finish(1);
    return error;
}

// Only for fresh private mirrors. Never expose the temporary RW/NX mapping
// to a guest or acknowledge a failed final protection with a partial range.
#include "staged_mapping.h"

static int map_data(const IlemuA32Range *range, const uint8_t *data, bool concurrent)
{
    // Pair with try_enter_vm: after observing zero under vm_op_lock,
    // no new carrier can reach the temporary RW mapping.
    if (concurrent && __atomic_load_n(&runner_locks[ACTIVE_VM_USERS], __ATOMIC_SEQ_CST))
        return stage_mapping(range, data);
    // A fresh, stopped mapping cannot contain aliases or immutable pages.
    // Publish its flags and occupancy once, after final protection succeeds.
    int error = map_anonymous(range, PROT_READ | PROT_WRITE);
    if (error)
        return error;
    copy_page_bytes((void *)(uintptr_t)range->address, data, range->size);
    const int prot = native_protection(range->protection);
    if (prot != (PROT_READ | PROT_WRITE))
        error = syscall_error(CALL(__NR_mprotect, range->address, range->size, prot));
    if (!error && (prot & PROT_EXEC))
        error = syscall_error(CALL(__ARM_NR_cacheflush, range->address, range->address + range->size, 0));
    if (!error)
        record_mapping(range);
    else if (CALL(__NR_munmap, range->address, range->size, 0) < 0)
        finish(1);
    return error;
}

static void handle_range(const IlemuA32Header *header, bool stopped)
{
    if (header->payload_size < sizeof(IlemuA32Range))
        finish(1);
    IlemuA32Range range;
    if (!read_all(&range, sizeof(range)))
        finish(1);

    const uint32_t opcode = header->opcode;
    const bool initialize = opcode == ILEMU_A32_MAP_DATA;
    const bool map = opcode == ILEMU_A32_MAP || initialize;
    const bool push = opcode == ILEMU_A32_PUSH || initialize;
    const uint32_t transfer_size = header->payload_size - sizeof(range);
    if (transfer_size != (push ? range.size : 0))
        finish(1);
    uint8_t *data = push ? read_page_data(transfer_size) : transfer;

    if (opcode == ILEMU_A32_UNMAP) {
        const int error = valid_sized_range(&range, ILEMU_A32_MAX_IMMUTABLE_RUN)
            ? change_range(&range, opcode) : EINVAL;
        reply(opcode, error, NULL, 0);
        return;
    }
    const bool valid = valid_range(&range);
    bool downgrade = false;
    if (async_open && !stopped && opcode == ILEMU_A32_PROTECT && valid &&
        __atomic_load_n(&runner_locks[ACTIVE_VM_USERS], __ATOMIC_SEQ_CST)) {
        for (uint32_t i = 0; i < range.size; i += ILEMU_A32_PAGE_SIZE) {
            if (native_protection(page_flags(range.address + i) & ~range.protection)) {
                downgrade = true;
                break;
            }
        }
        if (downgrade) {
            vm_op_unlock();
            begin_quiesce();
        }
    }
    const bool changes_permissions = map || opcode == ILEMU_A32_PROTECT;
    const bool valid_permissions = range.protection <= (ILEMU_A32_READ | ILEMU_A32_WRITE | ILEMU_A32_EXEC) ||
        range.protection == (PRIVATE_RO_PAGE & ~GUEST_MAPPED) ||
        range.protection == (PRIVATE_RW_PAGE & ~GUEST_MAPPED) ||
        range.protection == (TRACKED_RO_PAGE & ~GUEST_MAPPED) ||
        range.protection == (TRACKED_RW_PAGE & ~GUEST_MAPPED);
    int error = EINVAL;
    if (valid && (!initialize || range.address >= READ_SHADOW_LOW_LIMIT) &&
        (!changes_permissions || valid_permissions)) {
        error = 0;
        bool direct_pull = opcode == ILEMU_A32_PULL;
        bool readonly_push = opcode == ILEMU_A32_PUSH && range.size > ILEMU_A32_PAGE_SIZE;
        for (uint32_t offset = 0; offset < range.size; offset += ILEMU_A32_PAGE_SIZE) {
            const uint8_t flags = page_flags(range.address + offset);
            if (direct_pull && (!(flags & ILEMU_A32_READ) ||
                    immutable_page((range.address + offset) / ILEMU_A32_PAGE_SIZE)))
                direct_pull = false;
            if (readonly_push && ((flags != PRIVATE_RO_PAGE && flags != TRACKED_RO_PAGE &&
                    flags != (GUEST_MAPPED | ILEMU_A32_READ)) ||
                    immutable_page((range.address + offset) / ILEMU_A32_PAGE_SIZE)))
                readonly_push = false;
            if ((opcode == ILEMU_A32_PUSH || opcode == ILEMU_A32_PULL) &&
                (flags & GUEST_CANONICAL_PAGE)) {
                error = EPERM;
                break;
            }
            const bool mapped = (flags & GUEST_MAPPED) != 0;
            if (mapped == map) {
                error = mapped ? EALREADY : ENOENT;
                break;
            }
        }
        if (!error) {
            if (map)
                error = initialize ? map_data(&range, data, async_open && !stopped) : map_range(&range);
            else if (opcode == ILEMU_A32_PROTECT)
                error = change_range(&range, opcode);
            else if (direct_pull) {
                // PULL holds quiescence through reply publication. Copy
                // readable mirrors directly to the slot or stream.
                reply(opcode, 0, (const void *)(uintptr_t)range.address, range.size);
                return;
            } else if (readonly_push)
                error = push_readonly_range(&range, data);
            else {
                if (!push)
                    transfer_dirty = true;
                for (uint32_t offset = 0; offset < range.size && !error; offset += ILEMU_A32_PAGE_SIZE)
                    error = transfer_page(range.address + offset, data + offset, push);
            }
        }
    }
    if (downgrade) {
        end_quiesce();
        vm_op_lock();
    }
    reply(opcode, error, transfer, opcode == ILEMU_A32_PULL ? range.size : 0);
    if (data == transfer && range.size > ILEMU_A32_PAGE_SIZE)
        discard_transfer();
}

static int request_entry(const struct Carrier *carrier)
{
    return syscall_error(CALL(__NR_tgkill, process_id, carrier->tid, ENTER_SIGNAL));
}

enum WorkerState { STARTING, PARKED, RUNNING, DISPATCH, UNAVAILABLE };

// Each private mailbox has one receiver for a given state. A group
// member can finish before the owner starts collecting, and a hot pair
// can catch its next RUNNING while still probing. Neither needs a wake.
enum { WORKER_WAITING = 1U << 8 };

static uint32_t worker_state(const uint32_t *state)
{
    return __atomic_load_n(state, __ATOMIC_ACQUIRE) & ~WORKER_WAITING;
}

static uint32_t wait_for_change(uint32_t *state, uint32_t previous)
{
    const uint32_t waiting = previous | WORKER_WAITING;
    for (;;) {
        // Register before sleeping. If publication wins, acquire it here.
        // If it follows registration, the kernel checks the marked value
        // even when the matching wake happens before FUTEX_WAIT_PRIVATE.
        uint32_t value = previous;
        if (!__atomic_compare_exchange_n(state, &value, waiting, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && value != waiting)
            return value & ~WORKER_WAITING;
        const long status = runner_worker_syscall(__NR_futex, (uintptr_t)state,
                                                  FUTEX_WAIT_PRIVATE, waiting);
        if (status < 0 && status != -EAGAIN && status != -EINTR)
            finish(1);
    }
}

static void publish_state(uint32_t *state, uint32_t next)
{
    const uint32_t previous = __atomic_exchange_n(state, next, __ATOMIC_RELEASE);
    if ((previous & WORKER_WAITING) &&
        runner_worker_syscall(__NR_futex, (uintptr_t)state, FUTEX_WAKE_PRIVATE, 1) < 0)
        finish(1);
}

static void apply_policy(struct Carrier *carrier, bool background)
{
    // The client sets the initial thread's policy by PID, including
    // when talking to legacy helpers. Each other pthread controls its own.
    const int requested = background ? SCHED_BATCH : SCHED_OTHER;
    if (carrier != leader && requested != carrier->policy &&
        runner_worker_syscall(__NR_sched_setscheduler, 0, requested,
                              (uintptr_t)&normal_priority) == 0)
        carrier->policy = requested;
}

static void execute_thread(struct Carrier *carrier)
{
    carrier->phase = ENTERING;
    if (request_entry(carrier) || carrier->run_error || carrier->phase != IDLE)
        finish(1); // A peer may already have modified guest memory.
}

// A group borrows parked threads for one entry. A singleton instead
// transfers the command stream, so page repairs and subsequent RUNs on
// the same Mach thread need no extra wakeup or return to slot zero.
static bool await_group(struct Carrier *carrier)
{
    uint32_t *state = &worker_states[carrier->index];
    const uint32_t action = wait_for_change(state, PARKED);
    if (action == DISPATCH)
        return false;
    if (action != RUNNING)
        finish(1);
    apply_policy(carrier, carrier->request->reserved & 1U);
    return true;
}

// The command owner must collect all results before replying. Only borrowed
// peers park in their signal frame. RUNNING supplies a complete new context
// under the same mailbox acquire as the initial entry. DISPATCH unwinds the
// original request_entry so that the peer can take over the command loop.
static bool next_group_run(struct Carrier *carrier)
{
    uint32_t *state = &worker_states[carrier->index];
    if (__atomic_load_n(state, __ATOMIC_RELAXED) == DISPATCH)
        return false;
    // Capture the hint before PARKED releases all per-group state. A short
    // SVC loop can then catch the next admission without a sleep/wake pair.
    // await_group still acquires the actual command and blocks if necessary.
    const bool probe = pair_reuses == hot_pair_reuses && carrier->result->signal_number == SIGSYS;
    publish_state(state, PARKED);
    if (probe) {
        for (unsigned i = 0; i < hot_pair_probes; ++i) {
            if (__atomic_load_n(state, __ATOMIC_RELAXED) != PARKED)
                break;
            __asm__ volatile("yield");
        }
    }
    return await_group(carrier);
}

static void await_dispatch(struct Carrier *carrier)
{
    if (await_group(carrier))
        execute_thread(carrier);
}

static void resume_run(struct Carrier *carrier);
static _Noreturn void command_loop(struct Carrier *owner);

#include "async_worker.h"

static void *worker_loop(void *argument)
{
    struct Carrier *carrier = argument;
    uint32_t *state = &worker_states[carrier->index];
    char name[16];
    snprintf(name, sizeof(name), "ilemu-a32-%u", carrier->index);
    pthread_setname_np(pthread_self(), name);
    // Synchronous slots inherit the manager's process placement. The client
    // places each async TID after OPEN and before publishing its first RUN.
    struct SignalStack stack;
    if (prepare_carrier(carrier, &stack)) {
        publish_state(state, UNAVAILABLE);
        return NULL;
    }
    carrier->phase = PROBE;
    if (request_entry(carrier) || carrier->phase != IDLE || carrier->run_error ||
        install_svc_filter(carrier)) {
        CALL(__NR_timer_delete, carrier->timer_id, 0, 0);
        publish_state(state, UNAVAILABLE);
        return NULL;
    }

    if (carrier->async)
        async_worker_loop(carrier, state);
    publish_state(state, PARKED);
    await_dispatch(carrier);
    resume_run(carrier);
    command_loop(carrier);
}

// Only the manager calls pthread_create. The owner serializes creation
// requests, including lazy async creation while siblings execute.
static void *create_workers(void *unused)
{
    (void)unused;
    pthread_setname_np(pthread_self(), "ilemu-a32-mgr");
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) || pthread_attr_setstacksize(&attributes, 96 * 1024)) {
        publish_state(creator_state, UNAVAILABLE);
        return NULL;
    }
    for (;;) {
        publish_state(creator_state, PARKED);
        if (wait_for_change(creator_state, PARKED) != RUNNING)
            finish(1);
        const uint32_t slot = create_slot;
        if (!slot || slot >= carrier_count)
            finish(1);
        uint32_t *state = &worker_states[slot];
        pthread_t thread;
        carriers[slot].index = slot;
        if (pthread_create(&thread, &attributes, worker_loop, &carriers[slot]))
            publish_state(state, UNAVAILABLE);
        else if (wait_for_change(state, STARTING) != PARKED)
            pthread_join(thread, NULL);
    }
}

static bool prepare_workers(void)
{
    pthread_t creator;
    if (pthread_create(&creator, NULL, create_workers, NULL))
        return false;
    if (wait_for_change(creator_state, STARTING) == PARKED)
        return true;
    pthread_join(creator, NULL);
    return false;
}

// Each slot retains its Linux thread, timer, scheduling history and
// alternate stack across waits.
// A reused Mach slot always imports a complete new architectural state.
static bool ensure_worker(uint32_t slot)
{
    if (!slot)
        return true;
    if (!threads_available || slot >= carrier_count)
        return false;
    uint32_t *state = &worker_states[slot];
    const uint32_t status = worker_state(state);
    if (status == PARKED || status == DISPATCH)
        return true;
    __atomic_store_n(state, STARTING, __ATOMIC_RELAXED);
    create_slot = slot;
    publish_state(creator_state, RUNNING);
    if (wait_for_change(creator_state, RUNNING) != PARKED)
        finish(1);
    return worker_state(state) == PARKED;
}

static void wait_worker(const struct Carrier *carrier)
{
    if (wait_for_change(&worker_states[carrier->index], RUNNING) != PARKED)
        finish(1);
}

static void handle_threads(struct Carrier *owner, const IlemuA32Header *header)
{
    // Only the command owner stages a group. Keep the worst case off
    // the ARM stack and touch only the prefix actually used by this VM.
    static IlemuA32RunRequest requests[ILEMU_A32_MAX_THREAD_SLOTS];
    static IlemuA32RunResult results[ILEMU_A32_MAX_THREAD_SLOTS];
    const bool slots = header->opcode == ILEMU_A32_RUN_SLOTS;
    const size_t count = divide_u32_constant(header->payload_size, sizeof(*requests));
    if (count < 2 || count > (slots ? ILEMU_A32_MAX_THREAD_SLOTS : ILEMU_A32_MAX_THREADS) ||
        count * sizeof(*requests) != header->payload_size ||
        !read_all(requests, header->payload_size))
        finish(1);
    runner_no_spin_next = (requests[0].reserved & ILEMU_A32_RUN_NO_SPIN) != 0;
    uint32_t occupied[(ILEMU_A32_MAX_THREAD_SLOTS + 31) / 32] = { 0 };
    for (size_t i = 0; i < count; ++i) {
        const uint32_t slot = slots ? ilemu_a32_run_slot(requests[i].reserved) : i;
        const uint32_t bit = 1U << (slot % 32U);
        if (!valid_run_state(&requests[i]) ||
            (!slots && (requests[i].reserved & ~ILEMU_A32_RUN_NO_SPIN) > 1U) ||
            slot >= ILEMU_A32_MAX_THREAD_SLOTS || (occupied[slot / 32U] & bit)) {
            reply(header->opcode, EINVAL, NULL, 0);
            return;
        }
        if (!threads_available || !(page_flags(requests[i].state.regs[15]) & ILEMU_A32_EXEC)) {
            reply(header->opcode, ENOTSUP, NULL, 0);
            return;
        }
        occupied[slot / 32U] |= bit;
        group_members[i] = &carriers[slot];
    }

    // Complete all fallible preparation before granting any context entry.
    // Once a worker has started, retrying the whole request is never safe.
    for (size_t i = 0; i < count; ++i) {
        if (!ensure_worker(slots ? ilemu_a32_run_slot(requests[i].reserved) : i)) {
            reply(header->opcode, slots ? EAGAIN : ENOTSUP, NULL, 0);
            return;
        }
    }
    begin_run(header->opcode);
    group_count = count;
    // Only probe for a repeated foreground pair including the command
    // owner. Several polling peers compete with the owner and each other.
    struct Carrier *peer = NULL;
    if (!runner_no_spin_next && count == 2 && !((requests[0].reserved | requests[1].reserved) & 1U)) {
        if (group_members[0] == owner)
            peer = group_members[1];
        else if (group_members[1] == owner)
            peer = group_members[0];
    }
    if (!peer || peer != last_pair_peer)
        pair_reuses = 0;
    else if (pair_reuses < hot_pair_reuses)
        ++pair_reuses;
    last_pair_peer = peer;
    __atomic_store_n(&group_stopping, 0, __ATOMIC_RELAXED);
    parallel_run = true;
    if (async_open)
        invalidate_async_watchdogs();
    for (size_t i = 0; i < count; ++i) {
        struct Carrier *carrier = group_members[i];
        invalidate_watchdog(carrier);
        reset_run_result(&results[i]);
        carrier->request = &requests[i];
        carrier->result = &results[i];
        carrier->run_error = 0;
    }
    for (size_t i = 0; i < count; ++i) {
        if (group_members[i] != owner)
            publish_state(&worker_states[group_members[i]->index], RUNNING);
    }
    const size_t slot = owner->index;
    if (occupied[slot / 32U] & (1U << (slot % 32U))) {
        apply_policy(owner, owner->request->reserved & 1U);
        execute_thread(owner);
    } else {
        apply_policy(owner, false);
    }
    for (size_t i = 0; i < count; ++i) {
        if (group_members[i] != owner)
            wait_worker(group_members[i]);
    }
    parallel_run = false;
    for (size_t i = 0; i < count; ++i) {
        struct Carrier *carrier = group_members[i];
        invalidate_watchdog(carrier);
        if (!results[i].signal_number)
            finish(1);
        if (results[i].reason != ILEMU_A32_SVC)
            classify_stop(&results[i], (int)results[i].signal_number,
                          &carrier->stop_info, &carrier->stop_context);
        carrier->request = NULL;
        carrier->result = NULL;
    }

    const size_t result_bytes = count * sizeof(*results);
    const size_t journal_bytes = (size_t)dirty_count * sizeof(uint32_t);
    const size_t bytes = result_bytes + journal_bytes;
    uint8_t *out = offered_run_payload(bytes);
    if (!out) {
        if (!journal_bytes) {
            reply(header->opcode, 0, results, result_bytes);
            return;
        }
        transfer_dirty = true;
        out = transfer;
    }
    for (size_t i = 0; i < count; ++i)
        __builtin_memcpy_inline(out + i * sizeof(*results), &results[i], sizeof(*results));
    copy_wire_bytes(out + result_bytes, run_output.dirty_pages, journal_bytes);
    reply(header->opcode, 0, out, bytes);
    if (out == transfer && bytes > ILEMU_A32_PAGE_SIZE)
        discard_transfer();
}

static bool valid_inline_request(uint32_t policy, uint32_t previous_page)
{
    if (policy == ILEMU_A32_INLINE_NEW_DIRTY_PAGE)
        return previous_page == 0;
    const uint8_t flags = page_flags(previous_page);
    return policy == ILEMU_A32_INLINE_PREVIOUS_DIRTY_PAGE &&
        (previous_page & (ILEMU_A32_PAGE_SIZE - 1)) == 0 &&
        (flags == PRIVATE_RW_PAGE || flags == (GUEST_MAPPED | ILEMU_A32_READ | ILEMU_A32_WRITE));
}

static bool valid_inline_batch_request(size_t previous_count, const IlemuA32RunRepair *repair)
{
    const uint32_t *pages = run_request.inline_data.previous_pages;
    uint32_t seen = 0;
    for (size_t i = 0; i < previous_count; ++i) {
        // A first store can include its own pending grant. Validate against
        // the proposed flags, then require repair_run_page to install them.
        const uint32_t flags = repair && pages[i] == repair->base
            ? GUEST_MAPPED | repair->protection : page_flags(pages[i]);
        if ((pages[i] & (ILEMU_A32_PAGE_SIZE - 1)) != 0 ||
            (flags != PRIVATE_RW_PAGE && flags != TRACKED_RW_PAGE))
            return false;
        // Only collisions need an exact scan. Never reject distinct pages
        // that happen to share the same low page-number bits.
        const uint32_t bit = 1U << ((pages[i] / ILEMU_A32_PAGE_SIZE) & 31U);
        if (seen & bit) {
            for (size_t j = 0; j < i; ++j)
                if (pages[j] == pages[i])
                    return false;
        }
        seen |= bit;
    }
    return true;
}

static bool terminal_guest_stop(void)
{
    return run_output.result.reason == ILEMU_A32_SVC || run_output.result.reason == ILEMU_A32_TIMEOUT;
}

static bool inline_page_to_publish(uint32_t policy, uint32_t previous_page, uint32_t *base)
{
    if (!terminal_guest_stop())
        return false;
    if (policy == ILEMU_A32_INLINE_NEW_DIRTY_PAGE && dirty_count == 1)
        *base = run_output.dirty_pages[0];
    else if (policy == ILEMU_A32_INLINE_PREVIOUS_DIRTY_PAGE && dirty_count == 0)
        *base = previous_page;
    else
        return false;
    return true;
}

static void record_inline_rearm(uint8_t *dirty_page, uint32_t base, int error)
{
    if (!error) {
        uint8_t *flags = &pages[base / ILEMU_A32_PAGE_SIZE];
        *flags = *flags == TRACKED_RW_PAGE ? TRACKED_RO_PAGE : PRIVATE_RO_PAGE;
    }
    const uint32_t fields[] = { base, (uint32_t)error };
    __builtin_memcpy_inline(dirty_page, fields, sizeof(fields));
}

// Also called with guest TLS installed. Use only inline copies and raw syscalls.
static void capture_inline_pages(uint8_t *records, const uint32_t *bases, size_t count)
{
    const size_t stride = sizeof(IlemuA32InlineDirtyPage);
    uint32_t low = bases[0], high = low;
    // Snapshot all bytes before any rearm. A validated journal has unique,
    // page-aligned addresses, so its span alone identifies a single run,
    // including descending stack writes and out-of-order promotions.
    for (size_t i = 0; i < count; ++i) {
        const uint32_t base = bases[i];
        copy_page_bytes(records + i * stride + offsetof(IlemuA32InlineDirtyPage, bytes),
                        (const void *)(uintptr_t)base, ILEMU_A32_PAGE_SIZE);
        if (base < low)
            low = base;
        if (base > high)
            high = base;
    }
    if (high - low == (count - 1) * ILEMU_A32_PAGE_SIZE) {
        const int error = syscall_error(CALL(__NR_mprotect, low, count * ILEMU_A32_PAGE_SIZE, PROT_READ));
        for (size_t i = 0; i < count; ++i) {
            const int status = error && count > 1
                ? syscall_error(CALL(__NR_mprotect, bases[i], ILEMU_A32_PAGE_SIZE, PROT_READ)) : error;
            record_inline_rearm(records + i * stride, bases[i], status);
        }
        return;
    }
    uint8_t order[ILEMU_A32_MAX_INLINE_PAGES_V2];
    for (size_t i = 0; i < count; ++i) {
        // Sort only the small index, never the journal or page images.
        // Stack stores frequently touch adjacent pages in descending order.
        size_t pos = i;
        while (pos && bases[order[pos - 1]] > bases[i]) {
            order[pos] = order[pos - 1];
            --pos;
        }
        order[pos] = (uint8_t)i;
    }
    for (size_t first = 0; first < count;) {
        size_t end = first + 1;
        while (end < count && bases[order[end]] - bases[order[end - 1]] == ILEMU_A32_PAGE_SIZE)
            ++end;
        const bool protected_range = end - first > 1 &&
            CALL(__NR_mprotect, bases[order[first]], (end - first) * ILEMU_A32_PAGE_SIZE, PROT_READ) == 0;
        // A failed multi-page mprotect may have partially succeeded. Rearm
        // each page explicitly to establish its final state and status.
        for (size_t j = first; j < end; ++j) {
            const size_t i = order[j];
            const int error = protected_range ? 0 :
                syscall_error(CALL(__NR_mprotect, bases[i], ILEMU_A32_PAGE_SIZE, PROT_READ));
            record_inline_rearm(records + i * stride, bases[i], error);
        }
        first = end;
    }
}

static void reply_inline_pages(uint32_t opcode, uint32_t result_size, const uint32_t *bases, size_t count)
{
    const uint32_t bytes = result_size + (uint32_t)(count * sizeof(IlemuA32InlineDirtyPage));
    // Capture once into an offered reply. If the receiver withdraws,
    // reply() streams the same snapshot without rearming pages again.
    uint8_t *out = offered_run_payload(bytes);
    if (!out) {
        transfer_dirty = true;
        out = transfer;
    }
    copy_run_result(out, &run_output, result_size);
    capture_inline_pages(out + result_size, bases, count);
    reply(opcode, 0, out, bytes);
    if (out == transfer)
        discard_transfer();
}

static size_t inline_batch_to_publish(uint32_t *bases, size_t previous_count, size_t limit)
{
    const size_t count = previous_count + (size_t)dirty_count;
    if (!terminal_guest_stop() || count == 0 || count > limit)
        return 0;
    for (size_t i = 0; i < count; ++i)
        bases[i] = i < previous_count ? run_request.inline_data.previous_pages[i]
                                      : run_output.dirty_pages[i - previous_count];
    return count;
}

static int repair_run_page(const IlemuA32RunRepair *repair, const uint8_t *data, uint32_t data_size, bool concurrent)
{
    const IlemuA32Range range = { repair->base, data_size ? data_size : ILEMU_A32_PAGE_SIZE,
                                  repair->protection };
    if (!valid_range(&range) || range.address < READ_SHADOW_LOW_LIMIT)
        return EINVAL;

    if (repair->operation == ILEMU_A32_REPAIR_PROTECT) {
        const uint8_t flags = page_flags(range.address);
        if ((flags == PRIVATE_RW_PAGE || flags == TRACKED_RW_PAGE) &&
            range.protection == (flags & ~GUEST_MAPPED))
            return 0;
        const bool grant_private = flags == PRIVATE_RO_PAGE &&
            range.protection == (PRIVATE_RW_PAGE & ~GUEST_MAPPED);
        const bool grant_tracked = flags == TRACKED_RO_PAGE &&
            range.protection == (TRACKED_RW_PAGE & ~GUEST_MAPPED);
        if (!grant_private && !grant_tracked)
            return EINVAL;
        return change_range(&range, ILEMU_A32_PROTECT);
    }

    for (uint32_t offset = 0; offset < range.size; offset += ILEMU_A32_PAGE_SIZE) {
        if (page_flags(range.address + offset) & GUEST_MAPPED)
            return EALREADY;
    }
    const bool private_write = range.size == ILEMU_A32_PAGE_SIZE &&
        range.protection == (PRIVATE_RW_PAGE & ~GUEST_MAPPED);
    if (!private_write && range.protection != ILEMU_A32_READ && range.protection != ILEMU_A32_EXEC &&
        range.protection != (ILEMU_A32_READ | ILEMU_A32_EXEC) &&
        range.protection != (TRACKED_RO_PAGE & ~GUEST_MAPPED) &&
        range.protection != (ILEMU_A32_READ | ILEMU_A32_WRITE_GUARD))
        return EINVAL;

    return data_size ? map_data(&range, data, concurrent) : map_range(&range);
}

static uint32_t pending_opcode;
static size_t pending_previous_count;

static void handle_run(struct Carrier *owner, const IlemuA32Header *header,
                       const IlemuA32RunRepair *repair, const IlemuA32CanonicalPage *canonical,
                       uint32_t data_size)
{
    last_pair_peer = NULL;
    const bool single_inline = header->opcode == ILEMU_A32_RUN_INLINE;
    const bool svc_batch = is_svc_batch(header->opcode);
    const bool journal = header->opcode == ILEMU_A32_RUN_REGISTER_CALLS;
    const size_t count_bytes = (svc_batch || journal) ? sizeof(uint32_t) : 0;
    const size_t results_size = svc_results_size(header->opcode);
    const size_t request_extra = journal ? sizeof(run_request.inline_data.entries)
        : results_size ? results_size : count_bytes;
    const size_t batch_limit = inline_limit(header->opcode);
    const size_t request_size = header->payload_size;
    const size_t previous_bytes = request_size - sizeof(run_request.run);
    if (batch_limit) {
        if (request_size < sizeof(run_request.run) ||
            previous_bytes / sizeof(uint32_t) > batch_limit ||
            previous_bytes % sizeof(uint32_t) != 0)
            finish(1);
    } else if (request_size != (single_inline ? sizeof(IlemuA32InlineRunRequest)
                                                : sizeof(run_request.run) + request_extra)) {
        finish(1);
    }
    if ((header->opcode == ILEMU_A32_RUN_SVC_SAMPLE || header->opcode == ILEMU_A32_RUN_SVC_CLOCK) &&
        (!exchange_active || repair))
        finish(1);
    if (shared_request) {
        const uint8_t *wire = take_request_bytes(request_size);
        __builtin_memcpy_inline(&run_request.run, wire, sizeof(run_request.run));
        if (previous_bytes)
            copy_wire_bytes(&run_request.inline_data, wire + sizeof(run_request.run), previous_bytes);
    } else if (!read_stream((uint8_t *)&run_request, request_size)) {
        finish(1);
    }
    runner_no_spin_next = (run_request.run.reserved & ILEMU_A32_RUN_NO_SPIN) != 0;

    if (canonical) {
        const int error = install_canonical_page(canonical);
        if (error) {
            reply(ILEMU_A32_RUN_AFTER_CANONICAL, error, NULL, 0);
            return;
        }
    } else if (repair) {
        const uint8_t *data = data_size ? read_page_data(data_size) : NULL;
        const int error = repair_run_page(repair, data, data_size, false);
        if (data == transfer && data_size > ILEMU_A32_PAGE_SIZE)
            discard_transfer();
        if (error) {
            reply(ILEMU_A32_RUN_AFTER_REPAIR, error, NULL, 0);
            return;
        }
    }

    const size_t previous_count = batch_limit ? previous_bytes / sizeof(uint32_t) : 0;
    const uint32_t policy = single_inline ? run_request.inline_data.single.policy : 0;
    const uint32_t previous_page = single_inline ? run_request.inline_data.single.previous_page : 0;
    if ((single_inline && !valid_inline_request(policy, previous_page)) ||
        (previous_count && !valid_inline_batch_request(previous_count, NULL))) {
        reply(header->opcode, EINVAL, NULL, 0);
        return;
    }

    const uint32_t pc = run_request.run.state.regs[15];
    const uint32_t slot = ilemu_a32_run_slot(run_request.run.reserved);
    if (slot >= ILEMU_A32_MAX_THREAD_SLOTS || !valid_run_state(&run_request.run)) {
        reply(header->opcode, EINVAL, NULL, 0);
        return;
    }

    reset_run_result(&run_output.result);
    if (!(page_flags(pc) & ILEMU_A32_EXEC)) {
        __builtin_memcpy_inline(&run_output.result.state, &run_request.run.state,
                                sizeof(run_output.result.state));
        run_output.result.reason = ILEMU_A32_FAULT;
        run_output.result.exception_pc = pc;
        run_output.result.fault_address = pc;
        run_output.result.signal_number = SIGSEGV;
        run_output.result.fault_access = ILEMU_A32_ACCESS_EXEC;
        if (svc_batch || journal)
            run_output.dirty_pages[0] = 0;
        reply(header->opcode, 0, &run_output, sizeof(run_output.result) + count_bytes);
        return;
    }

    pending_opcode = header->opcode;
    pending_previous_count = previous_count;
    if (&carriers[slot] != owner && ensure_worker(slot)) {
        // Publish our availability before transferring sole ownership.
        // The next owner can immediately borrow us for a group. Do not
        // touch parser state again until a later DISPATCH hands it back.
        __atomic_store_n(&worker_states[owner->index], PARKED, __ATOMIC_RELEASE);
        publish_state(&worker_states[slot], DISPATCH);
        await_dispatch(owner);
    }
    // If pthread creation failed, the current owner can still execute
    // a singleton with the complete architectural state from the request.
    resume_run(owner);
}

static void resume_run(struct Carrier *carrier)
{
    const bool single_inline = pending_opcode == ILEMU_A32_RUN_INLINE;
    const size_t previous_count = pending_previous_count;
    const uint32_t policy = single_inline ? run_request.inline_data.single.policy : 0;
    const uint32_t previous_page = single_inline ? run_request.inline_data.single.previous_page : 0;
    carrier->request = &run_request.run;
    carrier->result = &run_output.result;
    begin_run(pending_opcode);
    carrier->run_error = 0;
    short_previous_count = (sig_atomic_t)previous_count;
    short_run_opcode = exchange_active && !single_inline ? (sig_atomic_t)pending_opcode : 0;
    apply_policy(carrier, run_request.run.reserved & 1U);
    carrier->phase = ENTERING;
    int error = request_entry(carrier);
    if (!error)
        error = carrier->run_error;
    svc_batch_opcode = 0;
    if (register_calls_enabled) {
        register_calls_enabled = false;
        if (trampoline_rw)
            trampoline_rw->allow_copyout_tod = 1;
    }
    if (carrier->phase == REPLIED) {
        carrier->phase = IDLE;
        return;
    }
    if (!error && (carrier->phase != IDLE || !run_output.result.reason))
        error = EIO;
    carrier->phase = IDLE;

    // Direct re-entry can change both the response format and the list
    // of granted pages. The explicit single-page policy never chains.
    const uint32_t opcode = short_run_opcode ? (uint32_t)short_run_opcode : pending_opcode;
    const size_t limit = reply_inline_limit(opcode);
    uint32_t size = sizeof(run_output.result) + (uint32_t)dirty_count * sizeof(uint32_t);
    size += append_run_records((uint8_t *)&run_output + size, opcode);
    if (!error && limit) {
        uint32_t bases[ILEMU_A32_MAX_INLINE_PAGES_V2];
        const size_t count = inline_batch_to_publish(bases, (size_t)short_previous_count, limit);
        if (count != 0) {
            reply_inline_pages(opcode, size, bases, count);
            return;
        }
    } else if (!error && single_inline) {
        uint32_t base;
        if (inline_page_to_publish(policy, previous_page, &base)) {
            reply_inline_pages(opcode, size, &base, 1);
            return;
        }
    }
    reply(opcode, error, &run_output, size);
}

static void handle_run_after_repair(struct Carrier *owner, const IlemuA32Header *header)
{
    IlemuA32Header run = *header;
    IlemuA32RunRepair repair;
    IlemuA32CanonicalRun range;
    uint32_t data_size = 0;
    const bool canonical = header->opcode == ILEMU_A32_RUN_AFTER_CANONICAL;
    if (canonical) {
        if (owner->phase != IDLE || !alias_channel_available ||
            run.payload_size < sizeof(range) || !read_all(&range, sizeof(range)))
            finish(1);
        run.opcode = range.run_opcode;
        run.payload_size -= sizeof(range);
    } else {
        if (run.payload_size < sizeof(repair) || !read_all(&repair, sizeof(repair)) ||
            repair.operation < ILEMU_A32_REPAIR_MAP_ZERO ||
            repair.operation > ILEMU_A32_REPAIR_MAP_RANGE)
            finish(1);
        size_t prefix = sizeof(repair);
        if (repair.operation == ILEMU_A32_REPAIR_MAP_RANGE) {
            uint32_t count;
            prefix += sizeof(count);
            if (run.payload_size < prefix || !read_all(&count, sizeof(count)) ||
                count < 2 || count > ILEMU_A32_MAX_READ_AHEAD)
                finish(1);
            data_size = count * ILEMU_A32_PAGE_SIZE;
        } else if (repair.operation == ILEMU_A32_REPAIR_MAP_DATA) {
            data_size = ILEMU_A32_PAGE_SIZE;
        }
        prefix += data_size;
        if (run.payload_size < prefix)
            finish(1);
        run.opcode = repair.run_opcode;
        run.payload_size -= prefix;
    }
    if (run.opcode != ILEMU_A32_RUN_GUARDED && run.opcode != ILEMU_A32_RUN_INLINE &&
        run.opcode != ILEMU_A32_RUN_INLINE_BATCH && run.opcode != ILEMU_A32_RUN_INLINE_BATCH_V2)
        finish(1);
    handle_run(owner, &run, canonical ? NULL : &repair, canonical ? &range.mapping : NULL, data_size);
}

static int revoke_read_shadow(unsigned index)
{
    const int error = syscall_error(CALL(__NR_mprotect,
        read_shadows[index], ILEMU_A32_PAGE_SIZE, PROT_NONE));
    if (!error)
        read_shadow_ready &= ~(1 << index);
    return error;
}

static void handle_read_shadow(const IlemuA32Header *header)
{
    const bool install = header->opcode == ILEMU_A32_READ_SHADOW_INSTALL;
    IlemuA32ReadShadow request;
    if (header->payload_size != sizeof(request) + (install ? ILEMU_A32_PAGE_SIZE : 0U) ||
        !read_all(&request, sizeof(request)))
        finish(1);
    const uint8_t *data = install ? read_page_data(ILEMU_A32_PAGE_SIZE) : NULL;
    if (!read_shadow_available || request.base >= READ_SHADOW_LOW_LIMIT ||
        (request.base & (ILEMU_A32_PAGE_SIZE - 1U)) != 0 ||
        (install && page_flags(request.base) != 0)) {
        reply(header->opcode, EINVAL, NULL, 0);
        return;
    }
    const unsigned index = request.base / ILEMU_A32_PAGE_SIZE;
    if (!install) {
        reply(header->opcode, revoke_read_shadow(index), NULL, 0);
        return;
    }
    int error = syscall_error(CALL(__NR_mprotect,
        read_shadows[index], ILEMU_A32_PAGE_SIZE, PROT_READ | PROT_WRITE));
    if (!error) {
        copy_page_bytes(read_shadows[index], data, ILEMU_A32_PAGE_SIZE);
        error = syscall_error(CALL(__NR_mprotect,
            read_shadows[index], ILEMU_A32_PAGE_SIZE, PROT_READ));
    }
    if (error) {
        // Resume only with the slot inaccessible or an approved RO snapshot.
        if (revoke_read_shadow(index))
            finish(1);
    } else {
        read_shadow_ready |= 1 << index;
    }
    reply(header->opcode, error, NULL, 0);
}

static void restore_immutable(uint32_t count)
{
    if (count > sizeof(pages))
        finish(1);
    while (count--) {
        IlemuA32Range range;
        if (!read_all(&range, sizeof(range)) ||
            !valid_sized_range(&range, ILEMU_A32_MAX_IMMUTABLE_RUN) ||
            (range.protection != ILEMU_A32_READ &&
             range.protection != (ILEMU_A32_READ | ILEMU_A32_EXEC)))
            finish(1);
        const uint32_t first = range.address / ILEMU_A32_PAGE_SIZE;
        const uint32_t end = first + range.size / ILEMU_A32_PAGE_SIZE;
        for (uint32_t i = first; i < end; ++i)
            if (!immutable_page(i) || pages[i] != GUEST_MAPPED)
                finish(1);
        if (CALL(__NR_mprotect, range.address, range.size, native_protection(range.protection)))
            finish(1);
        fill_page_flags(pages + first, end - first, GUEST_MAPPED | range.protection);
    }
}

static int reset_image(bool keep_immutable)
{
    if (trampoline_rw)
        set_fast_traps(NULL, 0);
    if (read_shadow_ready) {
        const int error = syscall_error(CALL(__NR_mprotect,
            read_shadows, sizeof(read_shadows), PROT_NONE));
        if (error)
            return error;
        read_shadow_ready = 0;
    }
    for (size_t index = next_mapped_page(0); index < sizeof(pages);
         index = next_mapped_page(index)) {
        const bool keep = keep_immutable && immutable_page(index);
        const size_t first = index++;
        while (index < sizeof(pages) && (pages[index] & GUEST_MAPPED) &&
               (!keep_immutable || immutable_page(index) == keep))
            ++index;
        const size_t count = index - first;
        if (keep) {
            // No old bytes or executable flags are visible during early dyld.
            const int error = syscall_error(CALL(__NR_mprotect, first * ILEMU_A32_PAGE_SIZE,
                count * ILEMU_A32_PAGE_SIZE, PROT_NONE));
            if (error)
                return error;
            fill_page_flags(pages + first, count, GUEST_MAPPED);
            continue;
        }
        const long status = CALL(__NR_munmap, first * ILEMU_A32_PAGE_SIZE,
                                 count * ILEMU_A32_PAGE_SIZE, 0);
        if (status < 0)
            return syscall_error(status);
        fill_page_flags(pages + first, count, 0);
        update_occupancy(first, count, false);
        set_immutable_pages(first, count, false);
    }
    dirty_count = 0;
    guarded_run = false;
    last_pair_peer = NULL;
    runner_no_spin_next = false;
    __builtin_memset_inline(&run_request, 0, sizeof(run_request));
    __builtin_memset_inline(&run_output, 0, sizeof(run_output));
    discard_transfer();
    for (size_t i = 0; i < ILEMU_A32_MAX_THREAD_SLOTS; ++i) {
        const uint32_t state = worker_state(&worker_states[i]);
        if (state != PARKED && state != DISPATCH)
            continue;
        carriers[i].request = NULL;
        carriers[i].result = NULL;
        runner_fill_bytes(&carriers[i].stop_info, 0, sizeof(carriers[i].stop_info));
        runner_fill_bytes(&carriers[i].stop_context, 0, sizeof(carriers[i].stop_context));
        const int error = set_timer(&carriers[i], 0);
        if (error)
            return error;
    }
    return 0;
}

static int close_inherited_files(void)
{
    DIR *files = opendir("/proc/self/fd");
    if (!files)
        return errno;
    const int directory_fd = dirfd(files);
    int error = 0;
    for (;;) {
        errno = 0;
        const struct dirent *entry = readdir(files);
        if (!entry) {
            error = errno;
            break;
        }
        char *end;
        const long fd = strtol(entry->d_name, &end, 10);
        if (end == entry->d_name || *end || fd < 0 || fd > INT_MAX)
            continue;
        if (fd != directory_fd && fd != ILEMU_A32_SOCKET_FD && fd != reply_fd &&
            !(alias_channel_available && fd == ILEMU_A32_ALIAS_CHANNEL_FD))
            close((int)fd);
    }
    closedir(files);
    return error;
}

/* Use the kernel-provided main executable's program-header table. No
 * guest address, file path, or non-loader pointer is used. */
static IlemuA32HostLoadLayout host_load_layout;
static bool have_host_load_layout;

static bool capture_host_load_layout(void)
{
    const uintptr_t address = getauxval(AT_PHDR);
    const unsigned long count = getauxval(AT_PHNUM);
    if (!address || !count || count > 64U ||
        getauxval(AT_PHENT) != sizeof(Elf32_Phdr))
        return false;
    const Elf32_Phdr *headers = (const Elf32_Phdr *)address;
    uint64_t bias = UINT64_MAX;
    unsigned found = 0;
    for (unsigned i = 0; i < count; ++i) {
        const Elf32_Phdr *head = &headers[i];
        if (head->p_type != PT_PHDR)
            continue;
        if (++found != 1 || head->p_filesz < count * sizeof(*head) ||
            head->p_memsz < head->p_filesz || address < head->p_vaddr)
            return false;
        bias = address - head->p_vaddr;
    }
    if (bias == UINT64_MAX || (bias & (ILEMU_A32_PAGE_SIZE - 1U)))
        return false;

    IlemuA32HostLoadLayout layout = {0};
    for (unsigned i = 0; i < count; ++i) {
        const Elf32_Phdr *head = &headers[i];
        if (head->p_type != PT_LOAD || !head->p_memsz)
            continue;
        const uint64_t begin = bias + head->p_vaddr;
        const uint64_t end = begin + head->p_memsz;
        if (end > (UINT64_C(1) << 32) || head->p_filesz > head->p_memsz ||
            layout.count == ILEMU_A32_MAX_HOST_LOADS)
            return false;
        const uint32_t first = (uint32_t)(begin / ILEMU_A32_PAGE_SIZE);
        const uint32_t after = (uint32_t)((end + ILEMU_A32_PAGE_SIZE - 1U) /
            ILEMU_A32_PAGE_SIZE);
        if (layout.count && first < layout.loads[layout.count - 1U].end_page)
            return false;
        layout.loads[layout.count++] = (IlemuA32HostLoad) {
            first, after, head->p_flags & (PF_R | PF_W | PF_X),
        };
    }
    // Keep private VMAs in address order for the host admission check.
    const struct { uintptr_t base; uint32_t pages, flags; } extra[] = {
        { (uintptr_t)exchange, exchange_size / ILEMU_A32_PAGE_SIZE, PF_R | PF_W },
        { staging_base, ILEMU_A32_MAX_READ_AHEAD, PF_R },
        { (uintptr_t)trampoline_ro, 1, PF_R },
        { (uintptr_t)trampoline_rw, 1, PF_R | PF_W },
    };
    for (unsigned n = 0; n < sizeof(extra) / sizeof(extra[0]); ++n) {
        if (!extra[n].base)
            continue;
        if (layout.count == ILEMU_A32_MAX_HOST_LOADS)
            return false;
        const uint32_t first = extra[n].base / ILEMU_A32_PAGE_SIZE;
        unsigned i = layout.count++;
        while (i && first < layout.loads[i - 1].first_page) {
            layout.loads[i] = layout.loads[i - 1];
            --i;
        }
        layout.loads[i] = (IlemuA32HostLoad){ first, first + extra[n].pages, extra[n].flags };
    }
    __builtin_memcpy_inline(&host_load_layout, &layout, sizeof(layout));
    return layout.count != 0;
}

int main(void)
{
    struct sockaddr address;
    socklen_t address_size = sizeof(address);
    int type;
    socklen_t type_size = sizeof(type);
    if (getsockopt(ILEMU_A32_SOCKET_FD, SOL_SOCKET, SO_TYPE, &type, &type_size) < 0 ||
        type != SOCK_STREAM ||
        getsockname(ILEMU_A32_SOCKET_FD, &address, &address_size) < 0 ||
        address.sa_family != AF_UNIX)
        return 1;

    const char *hello_mode = getenv(ILEMU_A32_HELLO_V2_ENV);
    const bool extended_hello = hello_mode && strcmp(hello_mode, "1") == 0;
    const char *reply_pipe_setting = getenv(ILEMU_A32_REPLY_PIPE_ENV);
    if (reply_pipe_setting && strcmp(reply_pipe_setting, "1") == 0) {
        struct stat reply_stat;
        const int flags = fcntl(ILEMU_A32_REPLY_PIPE_FD, F_GETFL);
        if (flags < 0 || (flags & O_ACCMODE) != O_WRONLY || (flags & O_NONBLOCK) ||
            fstat(ILEMU_A32_REPLY_PIPE_FD, &reply_stat) < 0 || !S_ISFIFO(reply_stat.st_mode) ||
            shutdown(ILEMU_A32_SOCKET_FD, SHUT_WR) < 0)
            return 1;
        reply_fd = ILEMU_A32_REPLY_PIPE_FD;
    }

    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR)
        return 1;

    type_size = sizeof(type);
    address_size = sizeof(address);
    alias_channel_available = getenv("ILEMU_DATA_ALIAS_CHANNEL") != NULL &&
        getsockopt(ILEMU_A32_ALIAS_CHANNEL_FD, SOL_SOCKET, SO_TYPE, &type, &type_size) == 0 &&
        type == SOCK_DGRAM &&
        getsockname(ILEMU_A32_ALIAS_CHANNEL_FD, &address, &address_size) == 0 &&
        address.sa_family == AF_UNIX;
    prepare_exchange();
    // Only negotiated futex peers can park without losing the slot. Keep
    // the legacy polling fallback and the separately probed clock scale.
    if (request_wait_enabled && request_ticks) {
        // Terminal worker stops and unconsumed replies use the short
        // window. A consumed reply can still chain the next warm RUN.
        request_ticks = divide_u32_constant(runner_frequency, 31250U);     // 32 us
        unconsumed_ticks = divide_u32_constant(runner_frequency, 100000U); // 10 us
    }
    int error = close_inherited_files();
    if (!error && sysconf(_SC_PAGESIZE) != ILEMU_A32_PAGE_SIZE)
        error = ENOTSUP;
    parent_pid = getppid();
    process_id = getpid();
    leader->request = &run_request.run;
    leader->result = &run_output.result;
    if (!error)
        error = prepare_signals();
    if (!error)
        error = prepare_carrier(leader, &leader_stack);
    if (!error) {
        leader->phase = PROBE;
        error = request_entry(leader);
        if (!error)
            error = leader->phase != IDLE ? EIO : leader->run_error;
    }
    if (exchange_v4) {
        void *staging = mmap(NULL, ILEMU_A32_SLOT_EXTENSION, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (staging != MAP_FAILED)
            staging_base = (uintptr_t)staging;
    }
    if (!error && extended_hello && runner_frequency)
        prepare_trampolines();
    have_host_load_layout = !error && capture_host_load_layout();
    if (!error) {
        read_shadow_available =
            CALL(__NR_mprotect, read_shadows, sizeof(read_shadows), PROT_NONE) == 0;
        threads_available = prepare_workers();
        error = install_svc_filter(leader);
    }

    const IlemuA32Hello hello = {
        ILEMU_A32_PAGE_SIZE,
        ILEMU_A32_CAP_VFP | ILEMU_A32_CAP_TLS | ILEMU_A32_CAP_SVC |
            ILEMU_A32_CAP_TIMEOUT | ILEMU_A32_CAP_WRITE_GUARDS | ILEMU_A32_CAP_RUN_SVC_COPYOUT |
            ILEMU_A32_CAP_RUN_SVC_COPYOUT_EXTENDED |
            ILEMU_A32_CAP_RUN_SVC_RESULTS |
            ILEMU_A32_CAP_TRACKED_WRITE_GUARD |
            ILEMU_A32_CAP_INLINE_DIRTY_PAGE | ILEMU_A32_CAP_RESET_IMAGE |
            ILEMU_A32_CAP_INLINE_DIRTY_BATCH | ILEMU_A32_CAP_RUN_AFTER_REPAIR |
            ILEMU_A32_CAP_INLINE_DIRTY_BATCH_V2 | ILEMU_A32_CAP_PROBE_ANYWHERE_RANGE |
            ILEMU_A32_CAP_FIND_ANYWHERE_RANGE |
            (threads_available ? ILEMU_A32_CAP_RUN_THREADS | ILEMU_A32_CAP_THREAD_SLOTS : 0) |
            (have_host_load_layout ? ILEMU_A32_CAP_HOST_LOAD_LAYOUT : 0) |
            (exchange ? ILEMU_A32_CAP_RUN_EXCHANGE | ILEMU_A32_CAP_STREAM_RUN_REPLY |
                        ILEMU_A32_CAP_STREAM_PUSH_REPLY | ILEMU_A32_CAP_RUN_SVC_SAMPLE |
                        ILEMU_A32_CAP_RUN_MACH_SAMPLE | ILEMU_A32_CAP_RUN_SVC_CLOCK : 0) |
            (read_shadow_available ? ILEMU_A32_CAP_READ_SHADOW : 0) |
            (alias_channel_available ?
                ILEMU_A32_CAP_DATA_ALIAS | ILEMU_A32_CAP_CANONICAL_PAGE |
                    ILEMU_A32_CAP_CANONICAL_RANGE | ILEMU_A32_CAP_RUN_AFTER_CANONICAL : 0),
    };
    const IlemuA32HelloV2 greeting = { hello,
        ILEMU_A32_EXT_TRACKED_READ_REPAIR | ILEMU_A32_EXT_VM_RANGES_V1 | ILEMU_A32_EXT_VM_RANGES |
        (trampoline_ro && threads_available && runner_frequency && have_host_load_layout ?
            ILEMU_A32_EXT_FAST_TRAMPOLINES | ILEMU_A32_EXT_COPYOUT_TRAMPOLINE : 0) |
        (threads_available && staging_base && have_host_load_layout ? ILEMU_A32_EXT_ASYNC_CHANNELS : 0) |
        ILEMU_A32_EXT_KEEP_IMMUTABLE | ILEMU_A32_EXT_REPLY_FUTEX | ILEMU_A32_EXT_COMPACT_CALLS | ILEMU_A32_EXT_IMMUTABLE | ILEMU_A32_EXT_MAP_DATA | ILEMU_A32_EXT_PRIVATE_WRITE_REPAIR | ILEMU_A32_EXT_CALL_INLINE |
            (threads_available ? ILEMU_A32_EXT_KERNEL_ENTRY | ILEMU_A32_EXT_THREAD_VIEW | ILEMU_A32_EXT_TIMEOFDAY_COPYOUT : 0) };
    reply(ILEMU_A32_HELLO, error, &greeting, extended_hello ? sizeof(greeting) : sizeof(hello));
    if (error)
        finish(1);

    __atomic_store_n(&worker_states[0], DISPATCH, __ATOMIC_RELEASE);
    command_loop(leader);
}

static _Noreturn void command_loop(struct Carrier *owner)
{
    IlemuA32Header header;
    for (;;) {
        receive_next_frame();
        if (!read_all(&header, sizeof(header)))
            break;
        if (header.magic != ILEMU_A32_MAGIC || header.version != ILEMU_A32_VERSION ||
            header.payload_size > sizeof(IlemuA32Range) + ILEMU_A32_MAX_RANGE)
            finish(1);
        const bool run = is_run_frame(header.opcode);
        if (shared_request && run && request_offset != sizeof(header))
            finish(1);
        const bool locked = async_open && !run;
        const bool destructive = locked && (header.status || header.opcode == ILEMU_A32_UNMAP ||
            header.opcode == ILEMU_A32_PUSH || header.opcode == ILEMU_A32_PULL ||
            header.opcode == ILEMU_A32_SET_FAST_TRAPS ||
            header.opcode == ILEMU_A32_RESET_IMAGE || header.opcode == ILEMU_A32_RESET_KEEP_IMMUTABLE ||
            header.opcode == ILEMU_A32_READ_SHADOW_REVOKE || header.opcode == ILEMU_A32_QUIESCE ||
            (header.opcode == ILEMU_A32_MAP_DATA &&
             header.payload_size > sizeof(IlemuA32Range) + ILEMU_A32_SLOT_EXTENSION));
        if (locked) {
            if (destructive)
                begin_quiesce();
            else
                vm_op_lock();
        }
        if (header.status) {
            restore_immutable(header.status);
            header.status = 0;
        }
        if (shared_request && (header.payload_size > request_end - request_offset ||
                (run && header.payload_size != request_end - request_offset)))
            finish(1);

        switch (header.opcode) {
        case ILEMU_A32_OPEN_ASYNC_CHANNEL:
        case ILEMU_A32_INTERRUPT_CHANNEL: {
            IlemuA32OpenAsyncChannelRequest request;
            if (!exchange_v4 || !staging_base || header.payload_size != sizeof(request) ||
                !read_all(&request, sizeof(request)) || request.channel >= ILEMU_A32_MAX_ASYNC_CHANNELS)
                finish(1);
            const unsigned k = request.channel;
            struct Carrier *worker = &async_carriers[k];
            if (header.opcode == ILEMU_A32_INTERRUPT_CHANNEL) {
                if (worker->async && __atomic_load_n(&worker->running, __ATOMIC_SEQ_CST) &&
                    __atomic_load_n(&worker->async->frames->active, __ATOMIC_ACQUIRE) ==
                    __atomic_load_n(&worker->async->frames->interrupt_gen, __ATOMIC_ACQUIRE))
                    shorten_timer(worker);
                else
                    invalidate_watchdog(worker); // Cancellation raced the stop.
                reply(header.opcode, 0, NULL, 0);
                break;
            }
            if (!worker->async) {
                worker->async = &async_states[k];
                worker->async->frames = &exchange_v4->async_channels[k];
            }
            if (!ensure_worker(ILEMU_A32_MAX_THREAD_SLOTS + k)) {
                reply(header.opcode, EAGAIN, NULL, 0);
                break;
            }
            if (!async_open)
                async_open = true;
            const IlemuA32OpenAsyncChannelReply opened = { worker->tid };
            reply(header.opcode, 0, &opened, sizeof(opened));
            break;
        }
        case ILEMU_A32_QUIESCE:
            if (header.payload_size)
                finish(1);
            reply(header.opcode, 0, NULL, 0);
            break;
        case ILEMU_A32_MAP_DATA:
        case ILEMU_A32_MAP:
        case ILEMU_A32_UNMAP:
        case ILEMU_A32_PROTECT:
        case ILEMU_A32_PUSH:
        case ILEMU_A32_PULL:
            handle_range(&header, destructive);
            break;
        case ILEMU_A32_RUN:
        case ILEMU_A32_RUN_SVC_COPYOUT:
        case ILEMU_A32_RUN_SVC_COPYOUT_EXTENDED:
        case ILEMU_A32_RUN_SVC_RESULTS:
        case ILEMU_A32_RUN_SVC_SAMPLE:
        case ILEMU_A32_RUN_SVC_CLOCK:
        case ILEMU_A32_RUN_REGISTER_CALLS:
        case ILEMU_A32_RUN_GUARDED:
        case ILEMU_A32_RUN_INLINE:
        case ILEMU_A32_RUN_INLINE_BATCH:
        case ILEMU_A32_RUN_INLINE_BATCH_V2:
            handle_run(owner, &header, NULL, NULL, 0);
            break;
        case ILEMU_A32_SET_FAST_TRAPS: {
            IlemuA32FastTrapSpec sites[ILEMU_A32_TRAMP_COUNT];
            if (!trampoline_rw || !threads_available || !have_host_load_layout ||
                header.payload_size > sizeof(sites) || header.payload_size % sizeof(*sites) ||
                !read_all(sites, header.payload_size))
                finish(1);
            set_fast_traps(sites, header.payload_size / sizeof(*sites));
            reply(header.opcode, 0, &trampoline_table, sizeof(trampoline_table));
            break;
        }
        case ILEMU_A32_SET_KERNEL_VIEW: {
            IlemuKernelView kernel_view = {0};
            if ((header.payload_size != sizeof(kernel_view) &&
                 header.payload_size != offsetof(IlemuKernelView, thread_self_id)) ||
                !read_all(&kernel_view, header.payload_size))
                finish(1);
            if (trampoline_rw && trampoline_view(&kernel_view)) {
                uint64_t now;
                read_monotonic(owner, &now);
            }
            const uint32_t next = kernel_view_idx ^ 1;
            kernel_views[next] = kernel_view;
            __atomic_store_n(&kernel_view_idx, next, __ATOMIC_RELEASE);
            // A running carrier owns its snapshot until the next RUN.
            // Refill under vm_op_lock only after a task-wide change.
            for (unsigned i = 0; i < ILEMU_A32_MAX_ASYNC_CHANNELS; ++i)
                __atomic_store_n(&async_states[i].view_current, false, __ATOMIC_RELAXED);
            reply(header.opcode, 0, NULL, 0);
            break;
        }
        case ILEMU_A32_RUN_THREADS:
        case ILEMU_A32_RUN_SLOTS:
            handle_threads(owner, &header);
            break;
        case ILEMU_A32_RUN_AFTER_CANONICAL:
        case ILEMU_A32_RUN_AFTER_REPAIR:
            handle_run_after_repair(owner, &header);
            break;
        case ILEMU_A32_READ_SHADOW_INSTALL:
        case ILEMU_A32_READ_SHADOW_REVOKE:
            handle_read_shadow(&header);
            break;
        case ILEMU_A32_MAP_IMMUTABLE:
            handle_immutable(owner, &header);
            break;
        case ILEMU_A32_MAP_DATA_ALIAS:
            handle_data_alias(&header);
            break;
        case ILEMU_A32_PROBE_ANYWHERE_RANGE:
            handle_anywhere_probe(&header);
            break;
        case ILEMU_A32_FIND_ANYWHERE_RANGE:
            handle_anywhere_search(&header);
            break;
        case ILEMU_A32_MAP_CANONICAL_RANGE:
        case ILEMU_A32_MAP_CANONICAL_PAGE:
            handle_canonical_page(owner, &header);
            break;
        case ILEMU_A32_BEGIN_EXCHANGE:
            if (header.payload_size || !exchange || shared_request || exchange_active)
                finish(1);
            exchange_active = true;
            reply(header.opcode, 0, NULL, 0);
            break;
        case ILEMU_A32_HOST_LOAD_LAYOUT:
            if (header.payload_size)
                finish(1);
            if (have_host_load_layout)
                reply(header.opcode, 0, &host_load_layout, sizeof(host_load_layout));
            else
                reply(header.opcode, ENOTSUP, NULL, 0);
            break;
        case ILEMU_A32_RESET_KEEP_IMMUTABLE:
        case ILEMU_A32_RESET_IMAGE:
            if (header.payload_size)
                finish(1);
            reply(header.opcode, reset_image(header.opcode == ILEMU_A32_RESET_KEEP_IMMUTABLE), NULL, 0);
            break;
        case ILEMU_A32_SHUTDOWN:
            if (header.payload_size)
                finish(1);
            reply(header.opcode, 0, NULL, 0);
            finish(0);
        default:
            finish(1);
        }
        if (locked) {
            if (destructive)
                end_quiesce();
            else
                vm_op_unlock();
        }
    }
    finish(0);
}
