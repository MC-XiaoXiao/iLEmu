/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

// No stream fallback on these channels. The next request acknowledges the
// previous reply. All copies below must be safe with guest TLS installed.
static void async_reply(struct AsyncState *state, int error, const void *d)
{
    IlemuA32AsyncChannel *frames = state->frames;
    const uint32_t size = error ? 0 : sizeof(state->result) + state->count * sizeof(uint32_t);
    const IlemuA32Header header = { ILEMU_A32_MAGIC, ILEMU_A32_VERSION,
        error ? ILEMU_A32_RUN_AFTER_REPAIR : ILEMU_A32_RUN_GUARDED, size, (uint32_t)error };
    __builtin_memcpy_inline(frames->reply_bytes, &header, sizeof(header));
    if (!error) {
        uint8_t *out = frames->reply_bytes + sizeof(header);
        __builtin_memcpy_inline(out, &state->result, d_offset);
        __builtin_memcpy_inline(out + d_offset, d, d_end - d_offset);
        __builtin_memcpy_inline(out + d_end, (const uint8_t *)&state->result + d_end, sizeof(state->result) - d_end);
        for (unsigned i = 0; i < state->count; ++i)
            __builtin_memcpy_inline(out + sizeof(state->result) + i * 4, &state->dirty[i], 4);
    }
    __atomic_store_n(&frames->active, 0, __ATOMIC_RELEASE);
    offer_frame(&frames->request);
    if (!publish_reply_frame(&frames->reply, sizeof(header) + size))
        finish(1);
}

static const void *next_async_run(struct Carrier *carrier, const void *stopped_d)
{
    struct AsyncState *state = carrier->async;
    IlemuA32AsyncChannel *frames = state->frames;
    if (stopped_d)
        async_reply(state, 0, stopped_d);
    for (;;) {
        // Only worker turns train the gap history. A long gap between
        // frames must not shorten the next direct SVC handoff.
        const bool terminal = state->result.reason == ILEMU_A32_SVC ||
                              state->result.reason == ILEMU_A32_TIMEOUT;
        const bool train = state->worker && terminal;
        const bool short_wait = terminal && ((state->request.reserved & 1U) ||
                                             state->result.reason == ILEMU_A32_TIMEOUT);
        bool late = false;
        // No withdrawal here. The committed length stays ours until
        // async_reply offers the next request before publishing the reply.
        uint32_t length;
        while ((length = __atomic_load_n(&frames->request.state, __ATOMIC_RELAXED)) <= ILEMU_A32_WAITING) {
            if (length == ILEMU_A32_WAITING)
                runner_syscall(__NR_futex, (uintptr_t)&frames->request.state, FUTEX_WAIT,
                               ILEMU_A32_WAITING, (uintptr_t)&request_timeout, 0, 0);
            else
                late = wait_for_request(&frames->request, short_wait ? NULL : &frames->reply,
                                        train ? &state->slow_requests : NULL);
        }
        // Only a committed length carries payload. Pair that load with the
        // sender's release once, avoiding a DMB on each LISTENING/WAITING.
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        const bool worker = (frames->flags & ILEMU_A32_ASYNC_WORKER) != 0;
        state->slow_requests = next_slow_waits(state->slow_requests, train && late && worker);
        state->worker = worker;
        IlemuA32Header header;
        if (length < sizeof(header) + sizeof(state->request) || length > sizeof(frames->request_bytes))
            finish(1);
        __builtin_memcpy_inline(&header, frames->request_bytes, sizeof(header));
        if (header.magic != ILEMU_A32_MAGIC || header.version != ILEMU_A32_VERSION ||
            header.status || header.payload_size != length - sizeof(header))
            finish(1);
        const uint8_t *input = frames->request_bytes + sizeof(header);
        IlemuA32RunRepair repair;
        const bool repairing = header.opcode == ILEMU_A32_RUN_AFTER_REPAIR;
        uint32_t bytes = 0;
        if (repairing) {
            __builtin_memcpy_inline(&repair, input, sizeof(repair));
            input += sizeof(repair);
            if (repair.run_opcode != ILEMU_A32_RUN_GUARDED ||
                repair.operation < ILEMU_A32_REPAIR_MAP_ZERO || repair.operation > ILEMU_A32_REPAIR_MAP_RANGE)
                finish(1);
            if (repair.operation == ILEMU_A32_REPAIR_MAP_RANGE) {
                uint32_t count;
                __builtin_memcpy_inline(&count, input, sizeof(count));
                input += sizeof(count);
                if (count < 2 || count > ILEMU_A32_MAX_READ_AHEAD)
                    finish(1);
                bytes = count * ILEMU_A32_PAGE_SIZE;
            } else if (repair.operation == ILEMU_A32_REPAIR_MAP_DATA)
                bytes = ILEMU_A32_PAGE_SIZE;
        } else if (header.opcode != ILEMU_A32_RUN_GUARDED)
            finish(1);
        if (input - frames->request_bytes + sizeof(state->request) + bytes != length)
            finish(1);
        const void *d = load_chained_request(&state->request, input);
        if (!valid_run_state(&state->request))
            finish(1);
        state->generation = __atomic_load_n(&frames->run_gen, __ATOMIC_RELAXED);
        state->count = 0;
        reset_run_result(&state->result);
        if (repairing || !try_enter_vm(state)) {
            vm_op_lock();
            if (repairing) {
                const int error = repair_run_page(&repair, input + sizeof(state->request), bytes, true);
                if (error) {
                    vm_op_unlock();
                    async_reply(state, error, NULL);
                    continue;
                }
            }
            if (state->request.reserved & ILEMU_A32_KERNEL_ENTRY) {
                const uint32_t index = __atomic_load_n(&kernel_view_idx, __ATOMIC_ACQUIRE);
                __builtin_memcpy_inline(&state->view, &kernel_views[index], sizeof(state->view));
                __atomic_store_n(&state->view_current, true, __ATOMIC_RELAXED);
            }
            enter_vm_locked();
        }
        carrier->request = &state->request;
        carrier->result = &state->result;
        apply_policy(carrier, state->request.reserved & 1);
        __atomic_store_n(&frames->active, state->generation, __ATOMIC_RELEASE);
        state->result.concurrent_slots = __atomic_load_n(&runner_locks[ADMITTED_VM_USERS], __ATOMIC_ACQUIRE);
        return d;
    }
}

static _Noreturn void async_worker_loop(struct Carrier *carrier, uint32_t *mailbox)
{
    IlemuA32AsyncChannel *frames = carrier->async->frames;
    __atomic_store_n(&frames->carrier_tid, carrier->tid, __ATOMIC_RELEASE);
    offer_frame(&frames->request);
    publish_state(mailbox, PARKED);
    // The first entry goes through ENTER_SIGNAL with a complete request.
    const void *d = next_async_run(carrier, NULL);
    __builtin_memcpy_inline(carrier->async->request.state.d, d, d_end - d_offset);
    execute_thread(carrier);
    finish(1);
}
