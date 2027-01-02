/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "arm_memory/multiple.hpp"
#include <array>
#include <bit>

namespace ilemu::execution::arm_memory {
namespace {
    std::uint32_t endian(std::uint32_t value, bool big)
    {
        return big ? ((value & 255U) << 24U) | ((value & 0xff00U) << 8U) |
                         ((value >> 8U) & 0xff00U) | (value >> 24U)
                   : value;
    }
}
MultipleTransfer prepare_multiple(const CpuThreadState& state,
    const arm::Instruction& inst, std::uint32_t pc_store_offset)
{
    const auto base = state.registers[inst.rn];
    const auto length =
        4U * static_cast<unsigned>(std::popcount(inst.registers));
    const auto address = inst.add ? base : base - length;
    return { 0, address + (inst.index == inst.add ? 4U : 0U), base,
        inst.add ? base + length : base - length,
        state.registers[15] + pc_store_offset, multiple_control(inst) };
}
static Completion retire_multiple(CpuThreadState& state,
    const MultipleTransfer& transfer, std::uint32_t target)
{
    const auto pc = state.registers[15];
    if ((transfer.control & multiple_writeback) != 0)
        state.registers[(transfer.control >> 20U) & 15U] = transfer.updated_base;
    if ((transfer.control & (multiple_load | 0x8000U)) == (multiple_load | 0x8000U)) {
        state.cpsr = (state.cpsr & ~0x20U) | ((target & 1U) << 5U);
        state.registers[15] = target & ((target & 1U) ? ~1U : ~3U);
    } else
        state.registers[15] = pc + ((transfer.control >> 24U) & 7U);
    return { };
}

template <bool load, typename Access>
static Completion transfer_words(CpuThreadState& state,
    const MultipleTransfer& transfer, MultipleAlignment alignment, Access access)
{
    const auto registers = transfer.control & 0xffffU;
    const auto rn = (transfer.control >> 20U) & 15U;
    const bool big = (state.cpsr & (1U << 9U)) != 0;
    const auto pc = state.registers[15];
    const auto abort = [&](MemoryFault fault) {
        // Previously completed accesses remain visible; the faulting
        // instruction and base register remain restartable.
        state.registers[rn] = transfer.base;
        state.abort_state = { fault.status, fault.address };
        return Completion { StopReason::DataFault, fault };
    };
    if (alignment == MultipleAlignment::RequireWord && (transfer.address & 3U) != 0)
        return abort({ transfer.address, 1U | (load ? 0U : 1U << 11U) });
    auto address = transfer.address;
    std::uint32_t target = pc;
    for (auto pending = registers; pending; pending &= pending - 1U) {
        const auto reg = static_cast<unsigned>(std::countr_zero(pending));
        if constexpr (load) {
            const auto result = access(address);
            if (result.fault)
                return abort(*result.fault);
            const auto value = endian(result.value, big);
            if (reg == 15) {
                if ((value & 3U) == 2U) {
                    state.registers[rn] = transfer.base;
                    return { StopReason::UnsupportedInstruction, { } };
                }
                target = value;
            } else
                state.registers[reg] = value;
        } else {
            const auto value =
                reg == 15 ? transfer.pc_value : state.registers[reg];
            if (const auto fault = access(address, endian(value, big)))
                return abort(*fault);
        }
        address += 4U;
    }
    return retire_multiple(state, transfer, target);
}

Completion complete_multiple(CpuThreadState& state, MemoryAccess& memory,
    const MultipleTransfer& transfer, MultipleAlignment alignment)
{
    if ((transfer.control & multiple_load) != 0)
        return transfer_words<true>(state, transfer, alignment,
            [&](std::uint32_t address) { return memory.read(address, AccessSize::Word); });
    return transfer_words<false>(state, transfer, alignment,
        [&](std::uint32_t address, std::uint32_t value) {
            return memory.write(address, AccessSize::Word, value);
        });
}

std::optional<Completion> try_direct_load_multiple(CpuThreadState& state,
    const DirectMemory& memory, const MultipleTransfer& transfer)
{
    if constexpr (sizeof(std::uintptr_t) < sizeof(std::uint64_t))
        return {};
    const auto registers = transfer.control & 0xffffU;
    if (!memory.read || (transfer.control & multiple_load) == 0 || !registers ||
        (transfer.address & 3U) != 0)
        return {};
    // Leave cross-page transfers to checked memory so a fault on the second
    // page still commits exactly the prefix read from the first.
    const auto bytes = 4U * static_cast<unsigned>(std::popcount(registers));
    if ((transfer.address & 4095U) + bytes > 4096U)
        return {};
    const auto* bias = memory.read[transfer.address >> 12U];
    if (!bias)
        return {};
    return transfer_words<true>(state, transfer, MultipleAlignment::RequireWord,
        [bias](std::uint32_t address) {
            const auto* p = reinterpret_cast<const std::uint8_t*>(
                reinterpret_cast<std::uintptr_t>(bias) + address);
            return MemoryRead { p[0] | (std::uint32_t { p[1] } << 8U) |
                (std::uint32_t { p[2] } << 16U) | (std::uint32_t { p[3] } << 24U), {} };
        });
}

std::optional<Completion> try_leased_store(CpuThreadState& state,
    MemoryAccess& memory, const MultipleTransfer& transfer)
{
    if constexpr (std::endian::native != std::endian::little)
        return {};
    auto pending = transfer.control & 0xffffU;
    if ((transfer.control & multiple_load) != 0 || !pending || (transfer.address & 3U) != 0)
        return {};
    const bool big = (state.cpsr & (1U << 9U)) != 0;
    std::array<std::uint32_t, 16> words;
    unsigned count = 0;
    for (; pending; pending &= pending - 1U) {
        const auto reg = static_cast<unsigned>(std::countr_zero(pending));
        const auto value = reg == 15 ? transfer.pc_value : state.registers[reg];
        words[count++] = endian(value, big);
    }
    if (!memory.try_write_leased(transfer.address,
            std::as_bytes(std::span { words }.first(count))))
        return {};
    return retire_multiple(state, transfer, 0);
}
}
