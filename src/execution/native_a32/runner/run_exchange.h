/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "../protocol.h"

#include <stdbool.h>
#include <stdint.h>

/*
 * One outstanding batch, with independent request and reply slots.
 * The receiver offers a short window. Whoever closes it first chooses
 * the transport for the entire batch. A late sender uses the stream.
 * A sender never reuses its bytes before the next request/reply handshake.
 */
enum {
    ILEMU_A32_STREAM = 0,
    ILEMU_A32_LISTENING = 1,
};

typedef struct {
    uint32_t state;
    uint8_t bytes[ILEMU_A32_SLOT_BYTES - sizeof(uint32_t)];
} IlemuA32FrameSlot;

typedef struct {
    IlemuA32FrameSlot request;
    IlemuA32FrameSlot reply;
} IlemuA32RunExchange;

/* Slot states 0 and 1 are reserved. A committed size always includes at
 * least one header. A release publication makes the entire payload visible
 * before the receiver takes the slot. Only the receiver opens a new offer. */
static inline bool is_run_frame(uint32_t opcode)
{
    return opcode == ILEMU_A32_RUN || opcode == ILEMU_A32_RUN_GUARDED ||
        opcode == ILEMU_A32_RUN_INLINE || opcode == ILEMU_A32_RUN_INLINE_BATCH ||
        opcode == ILEMU_A32_RUN_INLINE_BATCH_V2 || opcode == ILEMU_A32_RUN_AFTER_REPAIR;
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

static inline uint32_t take_frame(IlemuA32FrameSlot *slot)
{
    const uint32_t state = __atomic_exchange_n(&slot->state, ILEMU_A32_STREAM, __ATOMIC_ACQUIRE);
    return state == ILEMU_A32_LISTENING ? (uint32_t)ILEMU_A32_STREAM : state;
}
