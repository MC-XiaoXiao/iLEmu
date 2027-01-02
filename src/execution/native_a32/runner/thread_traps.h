/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "../protocol.h"
#include <stdbool.h>

// At -Oz even a constant divisor can call an EABI helper with guest TLS.
// For a constant d > 1, floor(2^32 / d) underestimates by at most one
// quotient unit. Correct the residual after the high-half multiply.
static inline __attribute__((always_inline)) uint32_t divide_u32_constant(uint32_t value, uint32_t d)
{
    const uint32_t reciprocal = (uint32_t)((UINT64_C(1) << 32) / d);
    const uint32_t quotient = (uint32_t)(((uint64_t)value * reciprocal) >> 32);
    return quotient + (value - quotient * d >= d);
}

// Compute ceil(1e9 * 2^64 / frequency) once at startup. Long division
// keeps even the setup code independent of ARM EABI divide helpers.
struct TickScale { uint32_t whole, high, low; };

static inline struct TickScale tick_scale(uint32_t frequency)
{
    uint32_t words[] = { 1000000000U, 0, 0 };
    uint64_t remainder = 0;
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t word = words[i];
        for (unsigned bit = 0; bit < 32; ++bit) {
            remainder = (remainder << 1) | (word >> 31);
            word <<= 1;
            if (remainder >= frequency) {
                remainder -= frequency;
                ++word;
            }
        }
        words[i] = word;
    }
    const uint64_t fraction = (((uint64_t)words[1] << 32) | words[2]) + (remainder != 0);
    const struct TickScale scale = { words[0], (uint32_t)(fraction >> 32), (uint32_t)fraction };
    return scale;
}

// For ticks < frequency < 2^32 the upward error is < 1/frequency,
// too small to cross the next integer nanosecond, even at exact ties.
static inline uint32_t tick_nanoseconds(uint32_t ticks, struct TickScale scale)
{
    const uint32_t carry = (uint32_t)(((uint64_t)ticks * scale.low) >> 32);
    return ticks * scale.whole + (uint32_t)(((uint64_t)ticks * scale.high + carry) >> 32);
}

// ARMv7 has no 64-bit divide. Compute the high half of ns * floor(2^64 / 1e9)
// with 32-bit products. This estimate is at most one second short, so the
// remainder fits in 32 bits even before correction. Both wire ABIs use the
// low 32 bits of seconds, including for a saturated wall clock.
struct ClockParts { uint32_t seconds, nanoseconds; };

static inline struct ClockParts split_nanoseconds(uint64_t ns)
{
    const uint64_t reciprocal = UINT64_MAX / 1000000000U;
    const uint32_t a = (uint32_t)reciprocal, b = (uint32_t)(reciprocal >> 32);
    const uint32_t lo = (uint32_t)ns, hi = (uint32_t)(ns >> 32);
    const uint64_t middle = ((uint64_t)lo * a >> 32) + (uint64_t)hi * a + (uint64_t)lo * b;
    uint32_t seconds = hi * b + (uint32_t)(middle >> 32);
    uint32_t nanos = lo - seconds * 1000000000U;
    if (nanos >= 1000000000U) {
        ++seconds;
        nanos -= 1000000000U;
    }
    const struct ClockParts parts = { seconds, nanos };
    return parts;
}

// Register calls snapshot their arguments before returning to the guest.
// Keep multi-destination clock writes behind replay of that journal.
static inline bool ilemu_thread_entry_ordered(const IlemuKernelView *view,
    uint32_t number, unsigned pending_register_calls)
{
    return !pending_register_calls || number != 116U ||
        view->register_timeofday != ILEMU_TIMEOFDAY_COPYOUT;
}

// All three admitted routes use bsd_success(0), including the second
// return word. Older shared-region and real rwlock implementations stay out.
static inline bool ilemu_thread_zero_result(const IlemuA32ThreadView *thread,
    uint32_t number, uint32_t action)
{
    const uint32_t flags = thread->has_signal_mask;
    return (number == 333U && !action && (flags & ILEMU_THREAD_CANCEL_QUERY)) ||
        (number == 299U && (flags & ILEMU_THREAD_RW_DOWNGRADE_STUB)) ||
        (number == 300U && (flags & ILEMU_THREAD_RW_UPGRADE_STUB));
}

/* Every carrier uses its own request, including single-thread runs.
 * Copyout must never fault, promote a page or start a new write journal. */
static inline bool ilemu_thread_trap(const IlemuKernelView *view,
    const IlemuA32ThreadView *thread, uint32_t number,
    uint32_t input, uint32_t output, bool (*writable)(uint32_t),
    uint32_t *value)
{
    if (number == 286U) {
        *value = 3U; // ESRCH, no temporary credentials
        return true;
    }
    if (number == 180U && view->kdebug_disabled) {
        *value = 22U;
        return true;
    }
    if (number == 372U && thread->thread_self_id) {
        *value = thread->thread_self_id;
        return true;
    }
    if ((number != 48U && number != 329U) || !(thread->has_signal_mask & ILEMU_THREAD_SIGNAL_MASK) || input ||
        (output && !writable(output)))
        return false;
    if (output)
        *(volatile uint32_t *)(uintptr_t)output = thread->signal_mask;
    *value = 0;
    return true;
}

static inline void write_clock_pair(uint32_t address, uint32_t low, uint32_t high)
{
    if (address) {
        volatile uint32_t *out = (volatile uint32_t *)(uintptr_t)address;
        out[0] = low;
        out[1] = high;
    }
}

static inline bool ilemu_timeofday_copyout(uint32_t tv, uint32_t tz, uint32_t mach,
    uint64_t wall, uint64_t now, bool (*writable)(uint32_t))
{
    if (!writable(tv) || !writable(tz) || !writable(mach))
        return false;
    const struct ClockParts parts = split_nanoseconds(wall);
    write_clock_pair(tv, parts.seconds, divide_u32_constant(parts.nanoseconds, 1000U));
    write_clock_pair(tz, 0, 0);
    write_clock_pair(mach, (uint32_t)now, (uint32_t)(now >> 32));
    return true;
}
