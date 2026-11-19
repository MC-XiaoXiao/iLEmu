// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Define guest ARM thread-state flavors and register layouts.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-4903.241.1/osfmk/mach/arm/thread_status.h

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace ilemu::darwin::arm_thread {

// The iPhoneOS 1.0 ARM_THREAD_STATE flavor used by libSystem: r0-r15 followed
// by CPSR, matching the 17-natural state accepted by thread_create_running.
inline constexpr std::uint32_t general_state_flavor = 1;
inline constexpr std::size_t general_register_count = 16;
inline constexpr std::size_t cpsr_index = general_register_count;
inline constexpr std::size_t general_state_word_count =
    general_register_count + 1U;

// ARM_THREAD_STATE64 contains X0-X30, SP, PC, CPSR and one padding word.
inline constexpr std::uint32_t general_state64_flavor = 6U;
inline constexpr std::uint32_t general_state64_word_count = 68U;

// ARM_VFP_STATE exposes 32 D registers as 64 natural words, then FPSCR.
// Historical kernels also accept a 33-word prefix containing only D0-D15.
inline constexpr std::uint32_t floating_state_flavor = 2U;
inline constexpr std::size_t floating_register_words = 64U;
inline constexpr std::size_t floating_fpscr_index = floating_register_words;
inline constexpr std::size_t floating_state_word_count = 65U;
inline constexpr std::size_t floating_prefix_word_count = 33U;
inline constexpr std::size_t maximum_state_word_count = 144U;

// ARM_EXCEPTION_STATE: exception number, FSR and FAR. Native setters are no-ops.
inline constexpr std::uint32_t exception_state_flavor = 3U;
inline constexpr std::size_t exception_state_word_count = 3U;

// Native ARM machine_thread_get_state flavor 0 enumerates the ABI namespace,
// including debug state whose emulation may be deferred. This is
// not a writable state or an exception-delivery snapshot (_MachineStateCount=0).
inline constexpr std::uint32_t flavor_list = 0U;
inline constexpr std::array<std::uint32_t, 4> state_flavors {
    general_state_flavor, floating_state_flavor, exception_state_flavor, 4U
};

using GeneralState = std::array<std::uint32_t, general_state_word_count>;

// _MachineStateCount used by native exception delivery. Unsupported flavors
// have no snapshot; do not silently substitute a general register state.
constexpr std::uint32_t state_word_count(std::uint32_t flavor)
{
    return flavor == general_state_flavor ? general_state_word_count
        : flavor == floating_state_flavor ? floating_state_word_count
        : flavor == exception_state_flavor ? exception_state_word_count : 0U;
}

constexpr std::uint32_t reply_word_count(std::uint32_t flavor, std::uint32_t capacity)
{
    if (flavor == flavor_list)
        return capacity >= state_flavors.size() ? state_flavors.size() : 0U;
    if (flavor == general_state_flavor)
        return capacity >= general_state_word_count ? general_state_word_count : 0U;
    if (flavor == exception_state_flavor)
        return capacity >= exception_state_word_count ? exception_state_word_count : 0U;
    if (flavor != floating_state_flavor || capacity < floating_prefix_word_count)
        return 0U;
    return capacity < floating_state_word_count ? floating_prefix_word_count
        : capacity > maximum_state_word_count ? maximum_state_word_count : capacity;
}

// State words physically present, excluding trailing MIG capacity/padding.
constexpr std::uint32_t transfer_word_count(std::uint32_t flavor, std::uint32_t capacity)
{
    if (!reply_word_count(flavor, capacity))
        return 0U;
    if (flavor == flavor_list)
        return state_flavors.size();
    return flavor == floating_state_flavor && capacity < floating_state_word_count
        ? floating_prefix_word_count - 1U : state_word_count(flavor);
}


// arm/status.c machine_thread_set_state preserves PSR_USER_MASK: the
// asynchronous-abort, IRQ/FIQ masks and mode belong to the target thread.
// NZCV, Q, GE and Thumb state remain writable by the guest.
inline constexpr std::uint32_t privileged_cpsr_mask = 0x1dfU;
inline constexpr std::uint32_t user_cpsr = 0x10U;
constexpr std::uint32_t restored_cpsr(
    std::uint32_t requested, std::uint32_t current)
{
    return (requested & ~privileged_cpsr_mask) |
           (current & privileged_cpsr_mask);
}

} // namespace ilemu::darwin::arm_thread
