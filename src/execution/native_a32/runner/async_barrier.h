/* SPDX-License-Identifier: GPL-3.0-or-later */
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
        if (__atomic_compare_exchange_n(word, &expected, 1, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
            return;
#if defined(__arm__) || defined(__aarch64__)
        __asm__ volatile("yield");
#endif
    }
    while (__atomic_exchange_n(word, 2, __ATOMIC_SEQ_CST))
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

static void release_vm_user(void)
{
    if (!__atomic_sub_fetch(&runner_locks[ACTIVE_VM_USERS], 1, __ATOMIC_SEQ_CST) && quiescing())
        wake_private(&runner_locks[ACTIVE_VM_USERS], 1);
}

static void leave_vm(void)
{
    __atomic_sub_fetch(&runner_locks[ADMITTED_VM_USERS], 1, __ATOMIC_RELAXED);
    release_vm_user();
}

// In the SC order either our increment precedes the writer's user-count
// check, or we see its closed gate/held lock and back out before touching
// the VM. Check both: a quiescer drops the lock to drain existing users,
// and a mapper can install a temporary RW mapping without quiescing.
static bool try_enter_vm(const struct AsyncState *state)
{
    __atomic_add_fetch(&runner_locks[ACTIVE_VM_USERS], 1, __ATOMIC_SEQ_CST);
    if (!quiescing() && !__atomic_load_n(&runner_locks[VM_OP_LOCK], __ATOMIC_SEQ_CST) &&
        (!(state->request.reserved & ILEMU_A32_KERNEL_ENTRY) ||
         __atomic_load_n(&state->view_current, __ATOMIC_RELAXED))) {
        __atomic_add_fetch(&runner_locks[ADMITTED_VM_USERS], 1, __ATOMIC_RELAXED);
        return true;
    }
    release_vm_user();
    return false;
}

// Never wait for the quiescer while holding its VM lock.
static void enter_vm_locked(void)
{
    while (quiescing()) {
        // State 2 registers waiters under the lock. FUTEX_WAIT rechecks
        // the word if the quiescer opens the gate before we can sleep.
        uint32_t *gate = &runner_locks[QUIESCE_REQUESTED];
        __atomic_store_n(gate, 2, __ATOMIC_SEQ_CST);
        vm_op_unlock();
        wait_private(gate, 2);
        vm_op_lock();
    }
    __atomic_add_fetch(&runner_locks[ACTIVE_VM_USERS], 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&runner_locks[ADMITTED_VM_USERS], 1, __ATOMIC_RELAXED);
    vm_op_unlock();
}

static void begin_quiesce(void)
{
    lock_word(&runner_locks[QUIESCE_MUTEX]);
    // Serialize with locked admissions. Fast admissions recheck this
    // gate after incrementing, even while we drop the lock to drain.
    vm_op_lock();
    __atomic_store_n(&runner_locks[QUIESCE_REQUESTED], 1, __ATOMIC_SEQ_CST);
    uint32_t users = __atomic_load_n(&runner_locks[ACTIVE_VM_USERS], __ATOMIC_SEQ_CST);
    if (users) {
        vm_op_unlock();
        for (unsigned i = 0; i < ILEMU_A32_MAX_ASYNC_CHANNELS; ++i)
            if (__atomic_load_n(&async_carriers[i].running, __ATOMIC_SEQ_CST))
                shorten_timer(&async_carriers[i]);
        while ((users = __atomic_load_n(&runner_locks[ACTIVE_VM_USERS], __ATOMIC_SEQ_CST)))
            wait_private(&runner_locks[ACTIVE_VM_USERS], users);
        vm_op_lock();
    }
    // Admission is closed and all users have left. This also covers idle
    // channels that could otherwise reuse a timer across a VM reset.
    invalidate_async_watchdogs();
}

static void end_quiesce(void)
{
    const uint32_t gate = __atomic_exchange_n(&runner_locks[QUIESCE_REQUESTED], 0, __ATOMIC_SEQ_CST);
    vm_op_unlock();
    if (gate == 2)
        wake_private(&runner_locks[QUIESCE_REQUESTED], INT_MAX);
    unlock_word(&runner_locks[QUIESCE_MUTEX]);
}

static bool interrupted(const struct Carrier *carrier)
{
    return __atomic_load_n(&carrier->async->frames->interrupt_gen, __ATOMIC_ACQUIRE) ==
        carrier->async->generation;
}

static bool park_guest(struct Carrier *carrier, uint32_t pc)
{
    const uint64_t deadline = carrier->async->run_deadline_ns;
    invalidate_watchdog(carrier);
    leave_vm();
    vm_op_lock();
    enter_vm_locked();
    uint64_t now;
    if (interrupted(carrier) || !(page_flags(pc) & ILEMU_A32_EXEC) ||
        !read_monotonic(carrier, &now) || now >= deadline)
        return false;
    // Keep the cache invalid even after a successful resume. A second
    // pause in this RUN still uses the same original deadline.
    if (arm_deadline(carrier, deadline))
        return false;
    if (quiescing() || interrupted(carrier))
        shorten_timer(carrier);
    return true;
}
