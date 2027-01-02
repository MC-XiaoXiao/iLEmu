/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace ilemu::darwin::arm64_signal_context {

// Layouts from the N51 Darwin 13 sendsig and sigreturn routines.
struct SignalInfo {
    std::uint32_t signal, error, code, pid, uid, status;
    std::uint64_t address, value, band;
    std::array<std::uint64_t, 7> reserved;
};

struct UserContext {
    std::uint32_t on_stack, signal_mask;
    std::uint64_t stack_address, stack_size;
    std::uint32_t stack_flags, stack_padding;
    std::uint64_t link, machine_size, machine_address;
};

struct GeneralState {
    std::array<std::uint64_t, 31> registers;
    std::uint64_t sp, pc;
    std::uint32_t cpsr, padding;
};

struct alignas(16) NeonState {
    std::array<std::array<std::uint64_t, 2>, 32> registers;
    std::uint32_t fpsr, fpcr;
};

struct MachineContext {
    std::uint64_t far;
    std::uint32_t esr, exception;
    GeneralState general;
    NeonState neon;
};

struct Frame {
    SignalInfo information;
    UserContext user;
    MachineContext machine;
};

inline constexpr std::uint32_t sigreturn_syscall = 184;
inline constexpr std::uint32_t sigsuspend_nocancel = 410;
inline constexpr std::uint32_t traditional = 1;
inline constexpr std::uint32_t with_information = 30;
inline constexpr std::uint64_t red_zone = 128;
inline constexpr std::uint32_t nzcv = 0xf0000000U;

static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(SignalInfo) == 0x68);
static_assert(sizeof(UserContext) == 0x38);
static_assert(sizeof(GeneralState) == 0x110);
static_assert(sizeof(NeonState) == 0x210);
static_assert(offsetof(MachineContext, general) == 0x10);
static_assert(offsetof(MachineContext, neon) == 0x120);
static_assert(sizeof(MachineContext) == 0x330);
static_assert(offsetof(Frame, user) == 0x68);
static_assert(offsetof(Frame, machine) == 0xa0);
static_assert(sizeof(Frame) == 0x3d0);

} // namespace ilemu::darwin::arm64_signal_context
