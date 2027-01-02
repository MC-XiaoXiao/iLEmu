// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <x86intrin.h>
#endif

namespace ilemu::multiply64 {
using Word = std::uint64_t;

// Each row accumulates into initialized words and returns its new high limb.
inline Word portable(Word* out, const Word* lhs, Word rhs, std::size_t count)
{
    Word carry = 0;
    const auto step = [&](std::size_t i) {
        const auto sum = __uint128_t(lhs[i]) * rhs + out[i] + carry;
        out[i] = static_cast<Word>(sum);
        carry = static_cast<Word>(sum >> 64);
    };
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        step(i);
        step(i + 1);
        step(i + 2);
        step(i + 3);
    }
    for (; i < count; ++i)
        step(i);
    return carry;
}

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
__attribute__((target("bmi2,adx"), always_inline))
inline Word accumulate(Word& out, Word lhs, Word rhs, Word carry)
{
    unsigned long long high, sum;
    const auto low = _mulx_u64(lhs, rhs, &high);
    const auto first = _addcarryx_u64(0, low, out, &sum);
    const auto second = _addcarryx_u64(0, sum, carry, &sum);
    out = sum;
    return high + first + second;
}

__attribute__((target("bmi2,adx")))
inline Word accelerated(Word* out, const Word* lhs, Word rhs, std::size_t count)
{
    Word carry = 0;
    std::size_t i = 0;
    for (; i + 4 <= count; i += 4) {
        carry = accumulate(out[i], lhs[i], rhs, carry);
        carry = accumulate(out[i + 1], lhs[i + 1], rhs, carry);
        carry = accumulate(out[i + 2], lhs[i + 2], rhs, carry);
        carry = accumulate(out[i + 3], lhs[i + 3], rhs, carry);
    }
    for (; i < count; ++i)
        carry = accumulate(out[i], lhs[i], rhs, carry);
    return carry;
}
#endif

inline auto row_function()
{
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    static const bool has_bmi2_adx = __builtin_cpu_supports("bmi2") && __builtin_cpu_supports("adx");
    if (has_bmi2_adx)
        return &accelerated;
#endif
    return &portable;
}
} // namespace ilemu::multiply64
