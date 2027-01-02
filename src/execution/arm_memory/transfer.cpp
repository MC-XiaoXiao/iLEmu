/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "arm_memory/transfer.hpp"
#include "arm/integer_semantics.hpp"
#include "endian.hpp"
#include "dual_transfer.hpp"
#include <bit>

namespace ilemu::execution::arm_memory {
Transfer prepare(const CpuThreadState& state, const arm::Instruction& inst,
    std::uint32_t pc_store_offset)
{
    const auto read = [&](unsigned r) {
        if (r != 15)
            return state.registers[r];
        const auto pc = state.registers[15] + inst.pc_offset;
        return inst.align_pc ? pc & ~3U : pc;
    };
    const auto offset =
        inst.immediate_operand
            ? inst.immediate
            : arm::shift(read(inst.rm), inst.shift, inst.shift_amount,
                  (state.cpsr & (1U << 29)) != 0, false)
                  .value;
    const auto base = read(inst.rn);
    const auto updated = inst.add ? base + offset : base - offset;
    return { 0, inst.index ? updated : base, updated,
        inst.rd == 15 ? state.registers[15] + pc_store_offset : read(inst.rd),
        control(inst), inst.kind == arm::InstructionKind::DualTransfer
                           ? read(inst.rs) : 0U };
}

namespace {
Completion retire_scalar(CpuThreadState& state, const Transfer& transfer, std::uint32_t value)
{
    const auto rd = (transfer.control >> 8U) & 15U;
    const auto rn = (transfer.control >> 12U) & 15U;
    const bool table_branch = (transfer.control & table_branch_bit) != 0;
    const bool load = (transfer.control & load_bit) != 0;
    if (load) {
        const auto size = transfer.control & 7U;
        if (state.cpsr & (1U << 9))
            value = reverse(value, size);
        if (size != 4)
            value &= size == 1 ? 0xffU : 0xffffU;
        if ((transfer.control & signed_bit) != 0) {
            const auto sign = size == 1 ? 0x80U : 0x8000U;
            const auto mask = size == 1 ? 0xffU : 0xffffU;
            value = ((value & mask) ^ sign) - sign;
        }
    }
    if (load && rd == 15 && !table_branch && (value & 3U) == 2U)
        return { StopReason::UnsupportedInstruction, { } };
    if (table_branch) {
        // Table offsets are unsigned and relative to the unaligned Thumb PC.
        // BranchWritePC preserves execution state, unlike a load into PC.
        state.registers[15] += 4U + (value << 1U);
        return { };
    }
    if ((transfer.control & writeback_bit) != 0)
        state.registers[rn] = transfer.updated_base;
    if (load && rd != 15)
        state.registers[rd] = value;
    if (load && rd == 15) {
        state.cpsr = (state.cpsr & ~(1U << 5)) | ((value & 1U) << 5);
        state.registers[15] = value & ((value & 1U) != 0 ? ~1U : ~3U);
    } else
        state.registers[15] += (transfer.control >> 16U) & 7U;
    return { };
}
}

std::optional<Completion> try_direct_load(CpuThreadState& state,
    const DirectMemory& memory, const Transfer& transfer)
{
    // Absolute-offset page table entries are only used on 64-bit hosts.
    if constexpr (sizeof(std::uintptr_t) < sizeof(std::uint64_t))
        return {};
    const auto size = transfer.control & 7U;
    if (!memory.read || (transfer.control & (load_bit | dual_bit)) != load_bit ||
        (size != 1 && size != 2 && size != 4) ||
        ((transfer.control >> 8U) & 15U) == 15U)
        return {};
    // A misaligned load must satisfy the adapter's policy and fit in this
    // translation. Checked access handles second-page permissions and faults.
    if ((transfer.address & (size - 1U)) != 0 &&
        (!memory.permits_unaligned || (transfer.address & 4095U) > 4096U - size))
        return {};
    // The table stores host-page minus guest-page, not a C++ array base.
    const auto* bias = memory.read[transfer.address >> 12U];
    if (!bias)
        return {};
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(
        reinterpret_cast<std::uintptr_t>(bias) + transfer.address);
    std::uint32_t value = bytes[0];
    if (size >= 2)
        value |= std::uint32_t { bytes[1] } << 8U;
    if (size == 4)
        value |= (std::uint32_t { bytes[2] } << 16U) | (std::uint32_t { bytes[3] } << 24U);
    return retire_scalar(state, transfer, value);
}

std::optional<Completion> try_leased_store(CpuThreadState& state,
    MemoryAccess& memory, const Transfer& transfer)
{
    if constexpr (std::endian::native != std::endian::little)
        return {};
    const auto size = transfer.control & 7U;
    if ((transfer.control & (load_bit | dual_bit | table_branch_bit)) != 0 ||
        (size != 1 && size != 2 && size != 4) || (transfer.address & (size - 1U)) != 0)
        return {};
    const auto value = (state.cpsr & (1U << 9U)) != 0
        ? reverse(transfer.value, size) : transfer.value;
    if (!memory.try_write_leased(transfer.address,
            std::as_bytes(std::span { &value, 1U }).first(size)))
        return {};
    return retire_scalar(state, transfer, value);
}

Completion complete(
    CpuThreadState& state, MemoryAccess& memory, const Transfer& transfer)
{
    if ((transfer.control & dual_bit) != 0)
        return complete_dual(state, memory, transfer);
    const auto size = transfer.control & 7U;
    const auto rd = (transfer.control >> 8U) & 15U;
    const bool table_branch = (transfer.control & table_branch_bit) != 0;
    const bool load = (transfer.control & load_bit) != 0;
    const bool big_endian = (state.cpsr & (1U << 9)) != 0;
    if (load && rd == 15 && !table_branch && (transfer.address & 3U) != 0)
        return { StopReason::UnsupportedInstruction, { } };
    std::optional<MemoryFault> fault;
    auto value = transfer.value;
    if (load) {
        const auto result =
            memory.read(transfer.address, static_cast<AccessSize>(size));
        fault = result.fault;
        value = result.value;
    } else {
        fault = memory.write(transfer.address, static_cast<AccessSize>(size),
            big_endian ? reverse(value, size) : value);
    }
    if (fault) {
        state.abort_state = { fault->status, fault->address };
        return { StopReason::DataFault, fault };
    }
    return retire_scalar(state, transfer, value);
}
}
