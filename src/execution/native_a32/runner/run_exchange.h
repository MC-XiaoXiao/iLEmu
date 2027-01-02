/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "../protocol.h"

#include <stdbool.h>
#include <stdint.h>

/*
 * One outstanding batch, with independent request and reply slots.
 * The receiver offers a short window. Whoever closes it first chooses
 * the transport for the entire batch. An opted-in client can also wake
 * a parked request receiver. A late sender uses the stream.
 * A sender never reuses its bytes before the next request/reply handshake.
 */
enum {
    ILEMU_A32_STREAM = 0,
    ILEMU_A32_LISTENING = 1,
    ILEMU_A32_WAITING = 2,
};

#define ILEMU_A32_EXCHANGE_WAIT_MODE "futex"

// A hint in the existing async flags word. Zero (including an older
// sender) keeps the full control-owner request window.
enum { ILEMU_A32_ASYNC_WORKER = 1U, ILEMU_A32_SLOW_WAITS = 3U };

static inline unsigned next_slow_waits(unsigned previous, bool late)
{
    return !late ? 0U : previous < ILEMU_A32_SLOW_WAITS ? previous + 1U : previous;
}

typedef struct {
    uint32_t state;
} IlemuA32FrameSlot;

/* The mapping starts on a page boundary. Give each monitored word its
 * own line so copying a frame cannot wake the peer before publication.
 * Keep the 20-byte reply header at 4 mod 8 for the following RUN result. */
enum { ILEMU_A32_FRAME_LINE = 64, ILEMU_A32_FRAME_CAPACITY =
    ILEMU_A32_SLOT_BYTES - ILEMU_A32_FRAME_LINE - sizeof(uint32_t) };
typedef struct {
    uint8_t request_bytes[ILEMU_A32_FRAME_CAPACITY];
    uint32_t request_gap;
    IlemuA32FrameSlot request;
    uint8_t request_padding[ILEMU_A32_FRAME_LINE - sizeof(IlemuA32FrameSlot)];
    IlemuA32FrameSlot reply;
    uint8_t reply_padding[ILEMU_A32_FRAME_LINE - sizeof(IlemuA32FrameSlot)];
    uint32_t reply_gap;
    uint8_t reply_bytes[ILEMU_A32_FRAME_CAPACITY];
} IlemuA32RunExchange;

/* The mapping starts on a page boundary. Each producer owns its cache line. */
typedef struct {
    IlemuA32FrameSlot request;
    uint32_t carrier_tid, run_gen, flags;
    uint8_t request_padding[48];
    IlemuA32FrameSlot reply;
    uint32_t interrupt_gen, active;
    uint8_t reply_padding[52];
    uint8_t request_bytes[36 * 1024 - 128];
    uint8_t reply_bytes[4096];
} IlemuA32AsyncChannel;

typedef struct {
    IlemuA32RunExchange control;
    IlemuA32AsyncChannel async_channels[ILEMU_A32_MAX_ASYNC_CHANNELS];
} IlemuA32ExchangeV4;

#ifdef __cplusplus
#define FRAME_ASSERT static_assert
#else
#define FRAME_ASSERT _Static_assert
#endif
FRAME_ASSERT(offsetof(IlemuA32RunExchange, request) == ILEMU_A32_SLOT_BYTES - ILEMU_A32_FRAME_LINE &&
    ILEMU_A32_SLOT_BYTES % ILEMU_A32_FRAME_LINE == 0, "isolated request line");
FRAME_ASSERT(offsetof(IlemuA32RunExchange, request_bytes) == 0 &&
    ILEMU_A32_FRAME_CAPACITY % 8 == 4, "right-aligned request and sample offsets");
FRAME_ASSERT(offsetof(IlemuA32RunExchange, reply) == ILEMU_A32_SLOT_BYTES &&
    offsetof(IlemuA32RunExchange, reply_bytes) >= ILEMU_A32_SLOT_BYTES + ILEMU_A32_FRAME_LINE,
    "isolated reply line");
FRAME_ASSERT((offsetof(IlemuA32RunExchange, reply_bytes) + sizeof(IlemuA32Header)) % 8 == 0,
    "aligned RUN result");
FRAME_ASSERT(sizeof(IlemuA32RunExchange) == 2U * ILEMU_A32_SLOT_BYTES, "control size");
FRAME_ASSERT(offsetof(IlemuA32AsyncChannel, reply) == 64, "separate producers");
FRAME_ASSERT(sizeof(IlemuA32AsyncChannel) == 10 * 4096, "channel size");
FRAME_ASSERT(sizeof(IlemuA32ExchangeV4) == 97 * 4096, "V4 size");
FRAME_ASSERT(sizeof(IlemuA32Header) + sizeof(IlemuA32RunRepair) + sizeof(uint32_t) +
    sizeof(IlemuA32RunRequest) + ILEMU_A32_SLOT_EXTENSION <=
    sizeof(((IlemuA32AsyncChannel *)0)->request_bytes), "range repair fits");
FRAME_ASSERT(sizeof(IlemuA32Header) + sizeof(IlemuA32RunResult) +
    sizeof(uint32_t) * ILEMU_A32_MAX_DIRTY_PAGES <= 4096, "journal fits");
#undef FRAME_ASSERT

/* Both sides validate the length before computing this offset. */
static inline uint8_t *request_payload(IlemuA32RunExchange *frames, size_t size)
{
    return frames->request_bytes + (sizeof(frames->request_bytes) - size);
}

/* Only during RUN_SVC_SAMPLE, outside its command bytes. The runner
 * release-stores 1 after trapping. The owner writes the pair at +4 and
 * release-stores 0. A timeout ends the RUN without consuming the pair.
 * A late answer is harmless: only this owner can send the next command. */
static inline uint8_t *sample_slot(IlemuA32RunExchange *frames)
{
    return frames->request_bytes + ILEMU_A32_SLOT_EXTENSION;
}

/* Slot states 0..2 are reserved. A committed size always includes at
 * least one header. A release publication makes the entire payload visible
 * before the receiver takes the slot. Only the receiver opens a new offer. */
static inline bool is_run_frame(uint32_t opcode)
{
    return opcode == ILEMU_A32_RUN_THREADS || opcode == ILEMU_A32_RUN_SLOTS ||
        opcode == ILEMU_A32_RUN || opcode == ILEMU_A32_RUN_GUARDED ||
        opcode == ILEMU_A32_RUN_SVC_COPYOUT || opcode == ILEMU_A32_RUN_SVC_COPYOUT_EXTENDED ||
        opcode == ILEMU_A32_RUN_SVC_RESULTS ||
        opcode == ILEMU_A32_RUN_REGISTER_CALLS || opcode == ILEMU_A32_RUN_SVC_SAMPLE ||
        opcode == ILEMU_A32_RUN_SVC_CLOCK ||
        opcode == ILEMU_A32_RUN_INLINE || opcode == ILEMU_A32_RUN_INLINE_BATCH ||
        opcode == ILEMU_A32_RUN_INLINE_BATCH_V2 || opcode == ILEMU_A32_RUN_AFTER_REPAIR ||
        opcode == ILEMU_A32_RUN_AFTER_CANONICAL;
}

static inline void offer_frame(IlemuA32FrameSlot *slot)
{
    __atomic_store_n(&slot->state, ILEMU_A32_LISTENING, __ATOMIC_RELEASE);
}

static inline uint32_t frame_state(const IlemuA32FrameSlot *slot)
{
    return __atomic_load_n(&slot->state, __ATOMIC_ACQUIRE);
}

static inline bool reply_offered(const IlemuA32FrameSlot *slot)
{
    const uint32_t state = frame_state(slot);
    return state == ILEMU_A32_LISTENING || state == ILEMU_A32_WAITING;
}

static inline bool publish_frame(IlemuA32FrameSlot *slot, uint32_t size)
{
    uint32_t expected = ILEMU_A32_LISTENING;
    return __atomic_compare_exchange_n(&slot->state, &expected, size, false,
        __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

static inline uint32_t take_frame(IlemuA32FrameSlot *slot)
{
    // Only this receiver can reopen a committed slot. Clearing it also
    // tells the request probe that the client has consumed the reply.
    const uint32_t length = frame_state(slot);
    if (length > ILEMU_A32_WAITING) {
        __atomic_store_n(&slot->state, ILEMU_A32_STREAM, __ATOMIC_RELAXED);
        return length;
    }
    // Withdrawal must still arbitrate atomically with a late publisher.
    const uint32_t state = __atomic_exchange_n(&slot->state, ILEMU_A32_STREAM, __ATOMIC_ACQUIRE);
    return state == ILEMU_A32_LISTENING ? (uint32_t)ILEMU_A32_STREAM : state;
}
