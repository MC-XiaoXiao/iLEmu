/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "arm/a32_decode.hpp"
#include "arm/integer_semantics.hpp"
#include "arm/pc_write.hpp"
#include "arm/t32_decode.hpp"
#include "execution/run.hpp"
#include "runner/exclusive_guard.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>

namespace ilemu::execution::native_a32 {

struct GuardedExclusiveWindow {
    // Include a short retry path on either side of the store. Only resident
    // RX mirrors participate, including for a straddling Thumb instruction.
    struct Signature {
        static constexpr std::uint32_t reach = 40;
        std::array<std::uint16_t, reach + 2U> halves {};
        std::array<std::uint64_t, 2> code_storage {};
        std::uint32_t begin = 0;
        std::uint64_t end = 0;
        bool operator==(const Signature&) const = default;

        [[nodiscard]] arm::Instruction decode(std::uint32_t pc, bool is_thumb) const
        {
            if (pc < begin || std::uint64_t { pc } + 2U > end)
                return {};
            const auto index = (pc - begin) / 2U;
            const auto first = halves[index];
            if (is_thumb && !arm::thumb_is_wide(first))
                return arm::decode_t32(first, {}, 0);
            if (std::uint64_t { pc } + 4U > end)
                return {};
            const auto second = halves[index + 1U];
            return is_thumb ? arm::decode_t32(first, second, 0)
                            : arm::decode_a32(first | (std::uint32_t { second } << 16U));
        }
    };

    Signature signature;
    std::uint32_t load_pc;
    std::uint32_t store_pc;
    bool thumb;

    [[nodiscard]] static std::optional<GuardedExclusiveWindow> from_guard_fault(
        const Signature& code, std::uint32_t pc, bool thumb, std::uint32_t address)
    {
        if ((pc & (thumb ? 1U : 3U)) || pc < code.begin ||
            std::uint64_t { pc } + 4U > code.end)
            return {};
        const auto index = (pc - code.begin) / 2U;
        const auto first = code.halves[index];
        const auto second = code.halves[index + 1U];
        if (thumb ? !ilemu_a32_thumb_store_exclusive(first, second)
                  : !ilemu_a32_arm_store_exclusive(first | (std::uint32_t { second } << 16U)))
            return {};
        const auto store = code.decode(pc, thumb);
        if (store.kind != arm::InstructionKind::ExclusiveTransfer || store.load ||
            (address & (store.access_size - 1U)))
            return {};

        const auto step = thumb ? 2U : 4U;
        for (auto candidate = pc; candidate - code.begin >= step;) {
            candidate -= step;
            const auto load = code.decode(candidate, thumb);
            if (load.kind != arm::InstructionKind::ExclusiveTransfer)
                continue;
            if (!load.load || load.rn != store.rn || load.immediate != store.immediate ||
                load.access_size != store.access_size)
                return {};
            return GuardedExclusiveWindow { code, candidate, pc, thumb };
        }
        return {};
    }

    [[nodiscard]] bool accepts_entry(const CpuThreadState& thread) const
    {
        const auto pc = thread.registers[15];
        return (thread.cpsr & 0x220U) == (thumb ? 0x20U : 0U) &&
            !(pc & (thumb ? 1U : 3U)) && pc >= signature.begin && pc < signature.end &&
            (pc <= load_pc || pc >= std::uint64_t { store_pc } + 4U);
    }

    // Follow only register setup and direct branches into the matching load.
    // A yield can resume after the store at a MOV followed by B retry.
    // Never rewind the PC or predict the lock value. The checked interpreter
    // evaluates the real ALU, IT state, contention branches and reservations.
    [[nodiscard]] std::optional<InstructionRegion> validated_region(
        const CpuThreadState& thread, const Signature& current, std::uint32_t address) const
    {
        if (!accepts_entry(thread) || current != signature)
            return {};
        const auto load = current.decode(load_pc, thumb);
        auto base = thread.registers[load.rn];
        auto pc = thread.registers[15];
        auto begin = pc;
        auto end = std::uint64_t { store_pc } + 4U;
        for (unsigned count = 0; count <= Signature::reach / 2U; ++count) {
            if (pc == load_pc) {
                if (base + load.immediate != address)
                    return {};
                return InstructionRegion { begin, end };
            }
            if (pc < current.begin || pc >= current.end || (pc > load_pc && pc <= store_pc))
                return {};
            const auto inst = current.decode(pc, thumb);
            end = std::max(end, std::uint64_t { pc } + inst.size);
            if (inst.kind == arm::InstructionKind::Branch && !inst.link && !inst.exchange &&
                arm::condition_passed(inst.condition, thread.cpsr)) {
                const auto target = pc + inst.pc_offset + inst.immediate;
                if (target > load_pc || (target <= pc && pc < load_pc))
                    return {};
                begin = std::min(begin, target);
                pc = target;
                continue;
            }
            if (inst.kind == arm::InstructionKind::DataProcessing && !arm::alu_writes_pc(inst)) {
                // The retry may restore the operand from a saved register.
                // This is only an address check, never a guest register write.
                if (inst.rd == load.rn && (inst.opcode < 8U || inst.opcode > 11U)) {
                    if (inst.opcode != 13U || inst.condition != 14U || inst.register_shift ||
                        inst.shift_amount || inst.shift != arm::ShiftKind::Lsl || inst.rm == 15U)
                        return {};
                    base = inst.immediate_operand ? inst.immediate : thread.registers[inst.rm];
                }
            } else if (inst.kind != arm::InstructionKind::Nop &&
                       inst.kind != arm::InstructionKind::IfThen) {
                return {};
            }
            pc += inst.size;
        }
        return {};
    }
};

} // namespace ilemu::execution::native_a32
