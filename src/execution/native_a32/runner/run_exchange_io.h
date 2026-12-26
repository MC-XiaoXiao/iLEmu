/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "run_exchange.h"

/* Private dispatcher state. Only the frame bytes and the two atomic slot
 * states cross processes. The inherited descriptor is closed before HELLO. */
static IlemuA32RunExchange *exchange;
static bool exchange_active;
static bool request_wait_enabled;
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

static void prepare_exchange(void)
{
    const char *mode = getenv(ILEMU_A32_EXCHANGE_ENV);
    if (!mode)
        return;
    const int fd = ILEMU_A32_EXCHANGE_FD;
    struct stat64 info;
    const int required = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;
    if (fstat64(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size != sizeof(*exchange) || fcntl(fd, F_GET_SEALS) != required)
        return;
    void *mapped = mmap(NULL, sizeof(*exchange), PROT_NONE, MAP_SHARED, fd, 0);
    if (mapped != MAP_FAILED) {
        exchange = mapped;
        request_wait_enabled = strcmp(mode, ILEMU_A32_EXCHANGE_WAIT_MODE) == 0;
        // Keep the three frequently toggled pages in separate VMAs to
        // avoid splitting the mapping on every short or single-page RUN.
        uint8_t *center = (uint8_t *)mapped + short_exchange_offset;
        (void)madvise(center, ILEMU_A32_PAGE_SIZE, MADV_RANDOM);
        (void)madvise(center - ILEMU_A32_PAGE_SIZE, ILEMU_A32_PAGE_SIZE, MADV_SEQUENTIAL);
        (void)madvise(center + ILEMU_A32_PAGE_SIZE, ILEMU_A32_PAGE_SIZE, MADV_SEQUENTIAL);
    }
}

// Only the command owner changes access, with guest execution stopped.
// Active pages form a single interval containing both slot words. Grow
// only on the requested side and seal the interval before guest entry.
enum ExchangePage { REQUEST_PAGE, CONTROL_PAGE, REPLY_PAGE };
static volatile sig_atomic_t exchange_first, exchange_end;

static void protect_exchange(unsigned first, unsigned end, int protection)
{
    uint8_t *base = (uint8_t *)exchange + first * ILEMU_A32_PAGE_SIZE;
    if (CALL(__NR_mprotect, base, (end - first) * ILEMU_A32_PAGE_SIZE, protection) != 0)
        finish(1);
}

static void expose_frame(enum ExchangePage side, size_t size)
{
    const unsigned center = short_exchange_offset / ILEMU_A32_PAGE_SIZE;
    const unsigned extra = (size + sizeof(IlemuA32FrameSlot) + ILEMU_A32_PAGE_SIZE / 2U - 1U)
        / ILEMU_A32_PAGE_SIZE;
    const unsigned first = center - (side == REQUEST_PAGE ? extra : 0);
    const unsigned end = center + 1U + (side == REPLY_PAGE ? extra : 0);
    if (!exchange_end) {
        protect_exchange(first, end, PROT_READ | PROT_WRITE);
        exchange_first = first;
        exchange_end = end;
    } else if (first < (unsigned)exchange_first) {
        protect_exchange(first, (unsigned)exchange_first, PROT_READ | PROT_WRITE);
        exchange_first = first;
    } else if (end > (unsigned)exchange_end) {
        protect_exchange((unsigned)exchange_end, end, PROT_READ | PROT_WRITE);
        exchange_end = end;
    }
}

static void seal_exchange(void)
{
    if (exchange_end) {
        protect_exchange((unsigned)exchange_first, (unsigned)exchange_end, PROT_NONE);
        exchange_end = 0;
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

static void wait_for_request(IlemuA32FrameSlot *slot)
{
    // A client that hasn't taken our reply may need this very CPU. Only
    // extend the probe through host work if the client is already running.
    // The final take_frame acquires the payload, so probes need no barrier.
    enum { reply_probes = 8192, max_request_probes = 65536 };
    for (unsigned i = 0; i < max_request_probes; ++i) {
        if (__atomic_load_n(&slot->state, __ATOMIC_RELAXED) != ILEMU_A32_LISTENING)
            return;
        if (i == reply_probes && (request_offer != SHARED_REPLY ||
                frame_state(&exchange->reply) > ILEMU_A32_WAITING))
            break;
#if defined(__arm__) || defined(__aarch64__)
        __asm__ volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#endif
    }
    if (!request_wait_enabled)
        return;

    // Compete with publication and withdrawal before sleeping. A concurrent
    // sender either wins the slot or observes WAITING and wakes us. The
    // kernel rechecks the state, so a wake before FUTEX_WAIT cannot be lost.
    uint32_t expected = ILEMU_A32_LISTENING;
    if (!__atomic_compare_exchange_n(&slot->state, &expected, ILEMU_A32_WAITING,
                                     false, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        return;
    // Bound the wait even if the client exits. On timeout, interruption or
    // error take_frame still arbitrates between a committed frame and the
    // original socket. The signal path can have guest TLS installed here.
    (void)runner_syscall(__NR_futex, (uintptr_t)&slot->state, FUTEX_WAIT,
                         ILEMU_A32_WAITING, (uintptr_t)&request_timeout, 0, 0);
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
    wait_for_request(slot);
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

static bool exchange_reply(const IlemuA32Header *header, const void *payload)
{
    if (!exchange_active)
        return false;
    const size_t size = sizeof(*header) + header->payload_size;
    const bool fits = size <= sizeof(exchange->reply_bytes) - reply_bytes;
    expose_frame(REPLY_PAGE, fits ? reply_bytes + size : 0);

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
        memcpy(exchange->reply_bytes + reply_bytes, header, sizeof(*header));
        if (header->payload_size)
            memcpy(exchange->reply_bytes + reply_bytes + sizeof(*header), payload, header->payload_size);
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
