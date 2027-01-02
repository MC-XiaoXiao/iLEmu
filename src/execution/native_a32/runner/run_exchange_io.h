/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "run_exchange.h"

#if defined(__arm__)
#include <asm/hwcap.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/auxv.h>
#endif

/* Private dispatcher state. Only the frame bytes and the two atomic slot
 * states cross processes. The inherited descriptor is closed before HELLO. */
static IlemuA32RunExchange *exchange;
static IlemuA32ExchangeV4 *exchange_v4;
static size_t exchange_size;
static bool exchange_active;
static bool request_wait_enabled;
static bool runner_no_spin_next;
static const struct timespec request_timeout = { .tv_sec = 0, .tv_nsec = 500000000 };
static enum { NO_OFFER, OFFERED, SHARED_REPLY } request_offer;
static bool shared_request;
static size_t request_offset;
static size_t request_end;
static size_t reply_bytes;
static bool streaming_reply;

_Static_assert(sizeof(*exchange) == 2U * ILEMU_A32_SLOT_BYTES,
               "the exchange contains two packed slots");
_Static_assert(sizeof(IlemuA32Header) + sizeof(IlemuA32RunRepair) +
               sizeof(uint32_t) + sizeof(IlemuA32InlineBatchRequestV2) + ILEMU_A32_SLOT_EXTENSION <=
               sizeof(exchange->request_bytes),
               "a range repair and RUN fit together");
_Static_assert(sizeof(IlemuA32Header) + sizeof(IlemuA32RunResult) +
               (ILEMU_A32_MAX_DIRTY_PAGES + 1) * sizeof(uint32_t) +
               ILEMU_A32_MAX_READ_AHEAD * sizeof(IlemuA32InlineDirtyPage) <=
               sizeof(exchange->reply_bytes), "a full range fits with all promoted addresses (large journals checked at runtime)");

enum { short_exchange_offset = ILEMU_A32_SLOT_EXTENSION };
_Static_assert(sizeof(exchange->request_bytes) == sizeof(exchange->reply_bytes),
               "frame slots have equal space in the center page");
_Static_assert(sizeof(exchange->request_bytes) >= short_exchange_offset +
               sizeof(IlemuA32Header) + sizeof(IlemuA32InlineBatchRequestV2),
               "short RUN request stays in the middle page");
_Static_assert(offsetof(IlemuA32RunExchange, reply_bytes) + sizeof(IlemuA32Header) +
               sizeof(IlemuA32RunResult) + ILEMU_A32_MAX_DIRTY_PAGES * sizeof(uint32_t) +
               sizeof(uint32_t) <=
               short_exchange_offset + ILEMU_A32_PAGE_SIZE,
               "short RUN response stays in the middle page");

#if defined(__arm__)
static uint32_t runner_frequency;
static struct TickScale runner_tick_scale;
static uint32_t request_ticks, unconsumed_ticks;
static bool runner_wfe_enabled;
static sigjmp_buf timer_probe_env;

static inline uint64_t runner_cntvct(void)
{
    uint32_t lo, hi;
    __asm__ volatile("mrrc p15, 1, %0, %1, c14" : "=r"(lo), "=r"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static void timer_probe_sigill(int signo)
{
    siglongjmp(timer_probe_env, signo);
}

// Startup is single-threaded, before guest signal handlers or TLS. Either
// register can trap independently, even on a CPU with an event stream.
static uint32_t probe_runner_timer(void)
{
    sigset_t mask;
    struct sigaction previous;
    if (sigprocmask(SIG_SETMASK, NULL, &mask) != 0 || sigismember(&mask, SIGILL) != 0 ||
        sigaction(SIGILL, NULL, &previous) != 0)
        return 0;

    uint32_t frequency;
    if (sigsetjmp(timer_probe_env, 1) == 0) {
        struct sigaction action = { .sa_handler = timer_probe_sigill };
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGILL, &action, NULL) != 0)
            return 0;
        __asm__ volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(frequency));
        (void)runner_cntvct();
    } else {
        frequency = 0;
    }
    if (sigaction(SIGILL, &previous, NULL) != 0)
        finish(1); // Never leave a handler targeting a stale jump buffer.
    return frequency;
}

static inline uint32_t runner_ldrex_u32(const volatile uint32_t *address)
{
    uint32_t value;
    __asm__ volatile("ldrex %0, [%1]" : "=&r"(value) : "r"(address) : "memory");
    return value;
}
#endif

static void prepare_exchange(void)
{
#if defined(__arm__)
    runner_frequency = probe_runner_timer();
    if (runner_frequency)
        runner_tick_scale = tick_scale(runner_frequency);
#endif
    const char *mode = getenv(ILEMU_A32_EXCHANGE_V5_ENV);
    const bool v4 = mode != NULL;
    if (!mode)
        mode = getenv(ILEMU_A32_EXCHANGE_V5_CONTROL_ENV);
    if (!mode)
        return;
    exchange_size = v4 ? sizeof(*exchange_v4) : sizeof(*exchange);
    const int fd = ILEMU_A32_EXCHANGE_FD;
    struct stat64 info;
    const int required = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
    if (fstat64(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
        (uint64_t)info.st_size != exchange_size || fcntl(fd, F_GET_SEALS) != required)
        return;
    void *mapped = mmap(NULL, exchange_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped != MAP_FAILED) {
        exchange = mapped;
        if (v4)
            exchange_v4 = mapped;
        request_wait_enabled = strcmp(mode, ILEMU_A32_EXCHANGE_WAIT_MODE) == 0;
#if defined(__arm__)
        request_ticks = divide_u32_constant(runner_frequency, 12500U);    // 80 us
        unconsumed_ticks = divide_u32_constant(runner_frequency, 80000U); // 12.5 us
        runner_wfe_enabled = request_ticks && (getauxval(AT_HWCAP) & HWCAP_EVTSTRM) != 0;
#endif
    }
}

static void offer_next_request(void)
{
    offer_frame(&exchange->request);
    request_offer = OFFERED;
}

static bool publish_reply_frame(IlemuA32FrameSlot *slot, uint32_t size)
{
    if (publish_frame(slot, size))
        return true;
    uint32_t expected = ILEMU_A32_WAITING;
    if (!__atomic_compare_exchange_n(&slot->state, &expected, size, false,
                                     __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        return false;
    (void)CALL(__NR_futex, &slot->state, FUTEX_WAKE, 1);
    return true;
}

static void publish_reply_stream(IlemuA32FrameSlot *slot)
{
    (void)publish_reply_frame(slot, ILEMU_A32_STREAM);
}

static bool publish_reply(uint32_t size)
{
    if (!publish_reply_frame(&exchange->reply, size))
        return false;
    request_offer = SHARED_REPLY;
    return true;
}

static inline bool probe_request(IlemuA32FrameSlot *slot, const IlemuA32FrameSlot *reply_slot)
{
#if defined(__arm__)
    enum { reply_probes = 1024, max_request_probes = 4096 };
#else
    enum { reply_probes = 8192, max_request_probes = 65536 };
#endif
    for (unsigned i = 0; i < max_request_probes; ++i) {
        if (__atomic_load_n(&slot->state, __ATOMIC_RELAXED) != ILEMU_A32_LISTENING)
            return true;
        if (i == reply_probes && (!reply_slot ||
                __atomic_load_n(&reply_slot->state, __ATOMIC_RELAXED) > ILEMU_A32_WAITING))
            break;
#if defined(__arm__) || defined(__aarch64__)
        __asm__ volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
    }
    return false;
}

#if defined(__arm__)
// Specialize the two loops so the event path has no per-wake mode test.
// Only the final take_frame acquires the payload. Always re-arm the
// exclusive monitor before WFE and check publication before the timer.
static inline __attribute__((always_inline)) bool probe_timed_request(
    IlemuA32FrameSlot *slot, const IlemuA32FrameSlot *reply_slot, bool use_wfe, uint64_t *start)
{
    const uint32_t initial = use_wfe ? runner_ldrex_u32(&slot->state) :
        __atomic_load_n(&slot->state, __ATOMIC_RELAXED);
    if (initial != ILEMU_A32_LISTENING)
        return true;
    *start = runner_cntvct();
    uint32_t budget = unconsumed_ticks;
    // Unrelated events can wake WFE. Keep the full cap even for workers.
    const unsigned max_wakes = 4096U;
    for (unsigned i = 1; i <= max_wakes; ++i) {
        if (use_wfe)
            __asm__ volatile("wfe" ::: "memory");
        else
            __asm__ volatile("yield");
        const uint32_t state = use_wfe ? runner_ldrex_u32(&slot->state) :
            __atomic_load_n(&slot->state, __ATOMIC_RELAXED);
        if (state != ILEMU_A32_LISTENING)
            return true;
        if (!use_wfe && i % 16)
            continue;
        const uint64_t elapsed = runner_cntvct() - *start;
        if (elapsed < budget)
            continue;
        // Extend only when the client has already consumed our reply.
        if (elapsed >= request_ticks || !reply_slot ||
            __atomic_load_n(&reply_slot->state, __ATOMIC_RELAXED) > ILEMU_A32_WAITING)
            break;
        budget = request_ticks;
    }
    return false;
}
#endif

static bool request_no_spin(const IlemuA32FrameSlot *slot)
{
    if (slot == &exchange->request)
        return runner_no_spin_next;
    // Each async carrier owns its previous request. The sender can already
    // be overwriting the shared bytes, and the command owner runs separately.
    _Static_assert(offsetof(IlemuA32AsyncChannel, request) == 0, "request starts channel");
    const IlemuA32AsyncChannel *channel = (const IlemuA32AsyncChannel *)slot;
    const size_t index = channel - exchange_v4->async_channels;
    return (async_states[index].request.reserved & ILEMU_A32_RUN_NO_SPIN) != 0;
}

static bool park_for_request(IlemuA32FrameSlot *slot)
{
    // Compete with publication and withdrawal before sleeping. A concurrent
    // sender either wins the slot or observes WAITING and wakes us. The
    // kernel rechecks the state, so a wake before FUTEX_WAIT cannot be lost.
    uint32_t expected = ILEMU_A32_LISTENING;
    if (!__atomic_compare_exchange_n(&slot->state, &expected, ILEMU_A32_WAITING,
                                     false, __ATOMIC_RELEASE, __ATOMIC_RELAXED) ||
        __atomic_load_n(&slot->state, __ATOMIC_RELAXED) != ILEMU_A32_WAITING)
        return false;
    // Bound the wait even if the client exits. On timeout, interruption or
    // error take_frame still arbitrates between a committed frame and the
    // original socket. The signal path can have guest TLS installed here.
    return runner_syscall(__NR_futex, (uintptr_t)&slot->state, FUTEX_WAIT,
                          ILEMU_A32_WAITING, (uintptr_t)&request_timeout, 0, 0) == 0;
}

// Report only handoffs that actually slept and took at least twice the
// full probe budget. A fast response or a raced park resets the history.
static bool wait_for_request(IlemuA32FrameSlot *slot, const IlemuA32FrameSlot *reply_slot,
                             const unsigned *slow_requests)
{
    if (request_wait_enabled && request_no_spin(slot)) {
        (void)park_for_request(slot);
        return false;
    }
#if defined(__arm__)
    uint64_t start = 0;
    if (request_ticks) {
        if (slow_requests && *slow_requests >= ILEMU_A32_SLOW_WAITS)
            reply_slot = NULL;
        if (runner_wfe_enabled) {
            const bool ready = probe_timed_request(slot, reply_slot, true, &start);
            __asm__ volatile("clrex" ::: "memory");
            if (ready)
                return false;
        } else if (probe_timed_request(slot, reply_slot, false, &start)) {
            return false;
        }
    } else if (probe_request(slot, reply_slot)) {
        return false;
    }
#else
    (void)slow_requests;
    if (probe_request(slot, reply_slot))
        return false;
#endif
    if (!request_wait_enabled || !park_for_request(slot))
        return false;
#if defined(__arm__)
    return slow_requests && request_ticks && runner_cntvct() - start >= 2U * request_ticks;
#else
    return false;
#endif
}

static void receive_next_frame(void)
{
    if (shared_request && request_offset < request_end)
        return;
    shared_request = false;
    streaming_reply = false;
    reply_bytes = 0;
    if (request_offer == NO_OFFER)
        return;
    IlemuA32FrameSlot *slot = &exchange->request;
    (void)wait_for_request(slot,
        request_offer == SHARED_REPLY ? &exchange->reply : NULL, NULL);
    request_offer = NO_OFFER;
    const uint32_t length = take_frame(slot);
    if (!length || length == ILEMU_A32_WAITING)
        return;
    if (length < sizeof(IlemuA32Header) || length > sizeof(exchange->request_bytes))
        finish(1);
    shared_request = true;
    request_offset = 0;
    request_end = length;
}

// Only publication commits the offer. On withdrawal the same payload is
// still available to reply() for writev, including after a batch prefix.
static uint8_t *offered_run_payload(size_t size)
{
    if (!exchange_active || streaming_reply ||
        sizeof(IlemuA32Header) + size > sizeof(exchange->reply_bytes) - reply_bytes ||
        !reply_offered(&exchange->reply))
        return NULL;
    return exchange->reply_bytes + reply_bytes + sizeof(IlemuA32Header);
}

static bool exchange_reply(const IlemuA32Header *header, const void *payload)
{
    if (!exchange_active)
        return false;
    // A standalone shared command normally has only a receipt. Publication
    // itself arbitrates with withdrawal, so no speculative slot read is
    // needed. A failed CAS leaves the original header for the stream.
    if (shared_request && request_offset == request_end && request_offer == NO_OFFER &&
        !header->payload_size && !reply_bytes && !streaming_reply) {
        offer_next_request();
        __builtin_memcpy_inline(exchange->reply_bytes, header, sizeof(*header));
        return publish_reply(sizeof(*header));
    }
    const size_t size = sizeof(*header) + header->payload_size;
    const bool fits = size <= sizeof(exchange->reply_bytes) - reply_bytes;

    // Only MAP+PUSH and PULL+PROTECT use pipelined stream commands.
    // Never wait between their already queued headers.
    const bool complete = shared_request ? request_offset == request_end :
        header->opcode != ILEMU_A32_MAP && header->opcode != ILEMU_A32_PULL &&
        header->opcode != ILEMU_A32_PROTECT && header->opcode != ILEMU_A32_HELLO;
    if (complete && request_offer == NO_OFFER)
        offer_next_request();
    // MAP+PUSH has no shared reply offer on the stream. An isolated
    // refresh can acknowledge directly before the next RUN.
    if (streaming_reply || (!shared_request && !is_run_frame(header->opcode) &&
                            header->opcode != ILEMU_A32_PUSH))
        return false;

    IlemuA32FrameSlot *slot = &exchange->reply;
    if (fits && reply_offered(slot)) {
        __builtin_memcpy_inline(exchange->reply_bytes + reply_bytes, header, sizeof(*header));
        uint8_t *out = exchange->reply_bytes + reply_bytes + sizeof(*header);
        if (header->payload_size && out != payload) {
            if (header->opcode == ILEMU_A32_PULL)
                copy_page_bytes(out, payload, header->payload_size);
            else if (header->payload_size >= sizeof(IlemuA32RunResult) && is_run_frame(header->opcode))
                copy_run_result(out, payload, header->payload_size);
            else
                copy_wire_bytes(out, payload, header->payload_size);
        }
        if (!complete) {
            reply_bytes += size;
            return true;
        }
        if (publish_reply(reply_bytes + size))
            return true;
    }
    // No response bytes have been published. Send the complete batch
    // over the original stream, preserving any earlier receipts in order.
    streaming_reply = true;
    publish_reply_stream(slot);
    if (reply_bytes) {
        struct iovec prefix = { .iov_base = exchange->reply_bytes, .iov_len = reply_bytes };
        write_stream(&prefix, 1);
    }
    return false;
}
