/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

// All callers can have guest TLS installed. No pthread or libc operations.
static void wait_private(uint32_t *word, uint32_t value)
{
    runner_worker_syscall(__NR_futex, (uintptr_t)word, FUTEX_WAIT_PRIVATE, value);
}

static void wake_private(uint32_t *word, unsigned count)
{
    runner_worker_syscall(__NR_futex, (uintptr_t)word, FUTEX_WAKE_PRIVATE, count);
}

static void lock_word(uint32_t *word)
{
    for (unsigned i = 0; i < 32; ++i) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(word, &expected, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return;
#if defined(__arm__) || defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
    while (__atomic_exchange_n(word, 2, __ATOMIC_ACQUIRE))
        wait_private(word, 2);
}

static void unlock_word(uint32_t *word)
{
    if (__atomic_exchange_n(word, 0, __ATOMIC_RELEASE) == 2)
        wake_private(word, 1);
}

static void vm_op_lock(void) { lock_word(&runner_locks[VM_OP_LOCK]); }
static void vm_op_unlock(void) { unlock_word(&runner_locks[VM_OP_LOCK]); }
static bool quiescing(void)
{
    return __atomic_load_n(&runner_locks[QUIESCE_REQUESTED], __ATOMIC_SEQ_CST);
}

static void leave_vm(void)
{
    if (!__atomic_sub_fetch(&runner_locks[ACTIVE_VM_USERS], 1, __ATOMIC_SEQ_CST) && quiescing())
        wake_private(&runner_locks[ACTIVE_VM_USERS], 1);
}

static void enter_vm(void)
{
    for (;;) {
        const uint32_t epoch = __atomic_load_n(&runner_locks[QUIESCE_EPOCH], __ATOMIC_ACQUIRE);
        if (quiescing()) {
            wait_private(&runner_locks[QUIESCE_EPOCH], epoch);
            continue;
        }
        __atomic_add_fetch(&runner_locks[ACTIVE_VM_USERS], 1, __ATOMIC_SEQ_CST);
        if (!quiescing())
            return;
        leave_vm();
    }
}

static void begin_quiesce(void)
{
    lock_word(&runner_locks[QUIESCE_MUTEX]);
    __atomic_store_n(&runner_locks[QUIESCE_REQUESTED], 1, __ATOMIC_SEQ_CST);
    uint32_t users = __atomic_load_n(&runner_locks[ACTIVE_VM_USERS], __ATOMIC_SEQ_CST);
    if (users) {
        for (unsigned i = 0; i < ILEMU_A32_MAX_ASYNC_CHANNELS; ++i)
            if (__atomic_load_n(&async_carriers[i].running, __ATOMIC_SEQ_CST))
                shorten_timer(&async_carriers[i]);
        while ((users = __atomic_load_n(&runner_locks[ACTIVE_VM_USERS], __ATOMIC_SEQ_CST)))
            wait_private(&runner_locks[ACTIVE_VM_USERS], users);
    }
    vm_op_lock();
}

static void end_quiesce(void)
{
    vm_op_unlock();
    __atomic_store_n(&runner_locks[QUIESCE_REQUESTED], 0, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&runner_locks[QUIESCE_EPOCH], 1, __ATOMIC_RELEASE);
    wake_private(&runner_locks[QUIESCE_EPOCH], INT_MAX);
    unlock_word(&runner_locks[QUIESCE_MUTEX]);
}

static bool interrupted(const struct Carrier *carrier)
{
    return __atomic_load_n(&carrier->async->frames->interrupt_gen, __ATOMIC_ACQUIRE) ==
        carrier->async->generation;
}

static bool park_guest(struct Carrier *carrier, uint32_t pc)
{
    leave_vm();
    enter_vm();
    uint64_t now;
    if (interrupted(carrier) || !(page_flags(pc) & ILEMU_A32_EXEC) ||
        !read_monotonic(carrier, &now) || now >= carrier->watchdog_deadline_ns)
        return false;
    const uint64_t remaining = carrier->watchdog_deadline_ns - now;
    const struct itimerspec timer = { .it_value = {
        .tv_sec = (time_t)(remaining / UINT64_C(1000000000)),
        .tv_nsec = (long)(remaining % UINT64_C(1000000000)) } };
    if (CALL(__NR_timer_settime, carrier->timer_id, 0, &timer) < 0)
        return false;
    if (quiescing() || interrupted(carrier))
        shorten_timer(carrier);
    return true;
}
