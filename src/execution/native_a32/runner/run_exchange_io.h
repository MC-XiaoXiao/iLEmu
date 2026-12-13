/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "run_exchange.h"

/* Private dispatcher state. Only the frame bytes and the two atomic slot
 * states cross processes. The inherited descriptor is closed before HELLO. */
static IlemuA32RunExchange *exchange;
static bool exchange_active;
static bool offered_request;
static bool shared_request;
static size_t request_offset;
static size_t request_end;
static size_t reply_bytes;
static bool streaming_reply;

_Static_assert(sizeof(*exchange) == 3U * ILEMU_A32_PAGE_SIZE,
               "the exchange has one fast page and two outer pages");
_Static_assert(sizeof(IlemuA32Header) + sizeof(IlemuA32RunRepair) +
               sizeof(IlemuA32InlineBatchRequestV2) + ILEMU_A32_PAGE_SIZE <=
               sizeof(exchange->request_bytes),
               "a data-bearing repair and RUN fit together");
_Static_assert(sizeof(IlemuA32Header) + sizeof(IlemuA32RunResult) +
               ILEMU_A32_MAX_DIRTY_PAGES * sizeof(uint32_t) + sizeof(IlemuA32InlineDirtyPage) <=
               sizeof(exchange->reply_bytes), "a single-page reply fits with all promoted addresses");

enum { short_exchange_offset = ILEMU_A32_PAGE_SIZE };
_Static_assert(sizeof(exchange->request_bytes) >= short_exchange_offset +
               sizeof(IlemuA32Header) + sizeof(IlemuA32InlineBatchRequestV2),
               "short RUN request stays in the middle page");
_Static_assert(offsetof(IlemuA32RunExchange, reply_bytes) + sizeof(IlemuA32Header) +
               sizeof(IlemuA32RunResult) + (5 * ILEMU_A32_MAX_REGISTER_CALLS + 1) * sizeof(uint32_t) <=
               short_exchange_offset + ILEMU_A32_PAGE_SIZE,
               "short RUN response stays in the middle page");

static void prepare_exchange(void)
{
    if (!getenv(ILEMU_A32_EXCHANGE_ENV))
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
        /* Give the frequently toggled page its own VMA where supported,
         * avoiding repeated splits and merges. This hint is optional. */
        (void)madvise((uint8_t *)mapped + short_exchange_offset, ILEMU_A32_PAGE_SIZE, MADV_RANDOM);
    }
}

static void protect_exchange(int protection)
{
    if (exchange_active && CALL(__NR_mprotect, exchange, sizeof(*exchange), protection) != 0)
        finish(1);
}

static void protect_short_exchange(int protection)
{
    if (CALL(__NR_mprotect, (uint8_t *)exchange + short_exchange_offset,
             ILEMU_A32_PAGE_SIZE, protection) != 0)
        finish(1);
}

static void receive_next_frame(void)
{
    if (shared_request && request_offset < request_end)
        return;
    shared_request = false;
    streaming_reply = false;
    reply_bytes = 0;
    if (!offered_request)
        return;
    offered_request = false;
    IlemuA32FrameSlot *slot = &exchange->request;
    // A bounded probe uses no guest timer or host syscall. Once the window
    // closes, idle helpers block on the same socket as older clients.
    enum { max_request_probes = 524288 };
    for (unsigned i = 0; i < max_request_probes; ++i) {
        if (frame_state(slot) != ILEMU_A32_LISTENING)
            break;
        __asm__ volatile("yield");
    }
    const uint32_t length = take_frame(slot);
    if (!length)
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
    // Only MAP+PUSH and PULL+PROTECT use pipelined stream commands.
    // Never wait between their already queued headers.
    const bool complete = shared_request ? request_offset == request_end :
        header->opcode != ILEMU_A32_MAP && header->opcode != ILEMU_A32_PULL &&
        header->opcode != ILEMU_A32_PROTECT && header->opcode != ILEMU_A32_HELLO;
    // A withdrawn reply may fall back from the signal handler to the
    // command loop. Keep the original request offer across that handoff.
    if (complete && !offered_request) {
        offer_frame(&exchange->request);
        offered_request = true;
    }
    // MAP+PUSH has no shared reply offer on the stream. An isolated
    // refresh can acknowledge directly before the next RUN.
    if (streaming_reply || (!shared_request && !is_run_frame(header->opcode) &&
                            header->opcode != ILEMU_A32_PUSH))
        return false;

    IlemuA32FrameSlot *slot = &exchange->reply;
    const size_t size = sizeof(*header) + header->payload_size;
    if (size <= sizeof(exchange->reply_bytes) - reply_bytes &&
        frame_state(slot) == ILEMU_A32_LISTENING) {
        memcpy(exchange->reply_bytes + reply_bytes, header, sizeof(*header));
        if (header->payload_size)
            memcpy(exchange->reply_bytes + reply_bytes + sizeof(*header), payload, header->payload_size);
        if (!complete) {
            reply_bytes += size;
            return true;
        }
        if (publish_frame(slot, reply_bytes + size))
            return true;
    }
    // No response bytes have been published. Send the complete batch
    // over the original stream, preserving any earlier receipts in order.
    streaming_reply = true;
    publish_frame(slot, ILEMU_A32_STREAM);
    if (reply_bytes) {
        struct iovec prefix = { .iov_base = exchange->reply_bytes, .iov_len = reply_bytes };
        write_stream(&prefix, 1);
    }
    return false;
}
