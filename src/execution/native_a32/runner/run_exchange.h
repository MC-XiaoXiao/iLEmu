/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "../protocol.h"

#include <stdbool.h>
#include <stdint.h>

/*
 * One outstanding batch, with independent request and reply slots.
 * The receiver offers a short window. Whoever closes it first chooses
 * the transport for the entire batch. A negotiated sender can also wake
 * a parked receiver. A late sender uses the stream.
 * A sender never reuses its bytes before the next request/reply handshake.
 */
enum {
    ILEMU_A32_STREAM = 0,
    ILEMU_A32_LISTENING = 1,
    ILEMU_A32_WAITING = 2, /* Either slot with EXT_REPLY_WAIT, otherwise request only. */
    /* During a negotiated serial RUN only. The reply slot carries an
     * IlemuPortCall. The request slot returns a word or STREAM to decline.
     * Publishing this state transfers sole responsibility to the client. */
    ILEMU_A32_PORT_REQUEST = 3,
};

/* Old clients use "1". Old runners only check that the variable exists. */
#define ILEMU_A32_EXCHANGE_WAIT_MODE "futex"

typedef struct {
    uint32_t state;
} IlemuA32FrameSlot;

/* Requests end at the request state. Replies start after the reply state.
 * The fast RUN handoff needs only the middle page, including both atomics.
 * The command loop can still use each slot's full independent capacity. */
typedef struct {
    uint8_t request_bytes[ILEMU_A32_SLOT_BYTES - sizeof(uint32_t)];
    IlemuA32FrameSlot request;
    IlemuA32FrameSlot reply;
    uint8_t reply_bytes[ILEMU_A32_SLOT_BYTES - sizeof(uint32_t)];
} IlemuA32RunExchange;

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

/* Slot states 0..3 are reserved. A committed size always includes at
 * least one header. A release publication makes the entire payload visible
 * before the receiver takes the slot. Only the receiver opens a new offer. */
static inline bool is_run_frame(uint32_t opcode)
{
    return opcode == ILEMU_A32_RUN_THREADS || opcode == ILEMU_A32_RUN_SLOTS ||
        opcode == ILEMU_A32_RUN_EPOCH ||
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

static inline bool publish_frame(IlemuA32FrameSlot *slot, uint32_t size)
{
    uint32_t expected = ILEMU_A32_LISTENING;
    return __atomic_compare_exchange_n(&slot->state, &expected, size, false,
        __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

/* Return the offer that was consumed. Only a committed WAITING slot
 * needs a futex wake. A withdrawn offer leaves the stream in charge. */
static inline uint32_t commit_frame(IlemuA32FrameSlot *slot, uint32_t size)
{
    if (publish_frame(slot, size))
        return ILEMU_A32_LISTENING;
    uint32_t expected = ILEMU_A32_WAITING;
    return __atomic_compare_exchange_n(&slot->state, &expected, size, false,
        __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? ILEMU_A32_WAITING : ILEMU_A32_STREAM;
}

static inline uint32_t take_frame(IlemuA32FrameSlot *slot)
{
    const uint32_t state = __atomic_exchange_n(&slot->state, ILEMU_A32_STREAM, __ATOMIC_ACQUIRE);
    return state <= ILEMU_A32_WAITING ? (uint32_t)ILEMU_A32_STREAM : state;
}
