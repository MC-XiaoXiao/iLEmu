/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "arm/a32_decode.hpp"
#include "arm/integer_semantics.hpp"
#include "execution/native_memory.hpp"
#include "execution/run.hpp"
#include "runner/exclusive_guard.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace ilemu::execution::native_a32 {

struct GuardedExclusiveWindow {
    struct Signature {
        static constexpr std::uint32_t bytes_before_store = 40;
        std::array<std::uint32_t, bytes_before_store / 4U + 1U> words;
        std::array<std::uint64_t, 2> code_storage {};
        bool operator==(const Signature&) const = default;
    };

    Signature signature;
    std::uint32_t signature_start;
    std::uint32_t begin;
    std::uint32_t load_pc;
    std::uint32_t store_pc;

    [[nodiscard]] static bool valid_fault_site(std::uint32_t address, std::uint32_t pc)
    {
        return !((address | pc) & 3U) && pc >= Signature::bytes_before_store &&
            pc <= UINT32_MAX - 4U;
    }

    [[nodiscard]] static std::optional<GuardedExclusiveWindow> from_guard_fault(
        const Signature& signature, std::uint32_t store_pc)
    {
        if (!ilemu_a32_arm_store_exclusive(signature.words.back()))
            return {};
        const auto store = arm::decode_a32(signature.words.back());
        if (store.kind != arm::InstructionKind::ExclusiveTransfer || store.load ||
            store.access_size != 4U)
            return {};

        std::optional<std::size_t> load;
        for (std::size_t index = signature.words.size() - 1U; index-- != 0U;) {
            const auto inst = arm::decode_a32(signature.words[index]);
            if (inst.kind == arm::InstructionKind::ExclusiveTransfer && inst.load &&
                inst.rn == store.rn && inst.access_size == store.access_size) {
                load = index;
                break;
            }
        }
        if (!load)
            return {};

        auto begin = *load;
        for (auto index = *load; index-- != 0U;) {
            if (arm::decode_a32(signature.words[index]).kind == arm::InstructionKind::Svc) {
                begin = index + 1U;
                break;
            }
        }
        const auto first = store_pc - Signature::bytes_before_store;
        return GuardedExclusiveWindow {
            signature, first, first + static_cast<std::uint32_t>(begin * 4U),
            first + static_cast<std::uint32_t>(*load * 4U), store_pc };
    }

    [[nodiscard]] bool accepts_entry(const CpuThreadState& thread) const
    {
        const auto pc = thread.registers[15];
        return (thread.cpsr & 0x220U) == 0 && (pc & 3U) == 0 &&
            pc >= begin && pc <= load_pc;
    }

    [[nodiscard]] std::optional<InstructionRegion> validated_region(
        const CpuThreadState& thread, const Signature& current, std::uint32_t data_address,
        const NativePageBytes& data) const
    {
        if (!accepts_entry(thread) || current != signature || (data_address & 3U) ||
            !contains_natural_pair(thread, data_address, data))
            return {};
        return InstructionRegion { thread.registers[15], std::uint64_t { store_pc } + 4U };
    }

private:
    // Accept a small forward path with one 32-bit exclusive load and store.
    // The snapshot is only a proof that the natural path stays in the window.
    // It changes no register, VM state or reservation. Negative cached values,
    // taken exits and arbitrary instructions use the normal native path.
    [[nodiscard]] bool contains_natural_pair(const CpuThreadState& entry,
        std::uint32_t data_address, const NativePageBytes& data) const
    {
        auto state = entry;
        bool loaded = false;
        auto pc = entry.registers[15];
        while (pc <= store_pc) {
            const auto inst = arm::decode_a32(signature.words[(pc - signature_start) / 4U]);
            if (inst.condition == 15U || inst.kind == arm::InstructionKind::Unsupported)
                return false;
            if (!arm::condition_passed(inst.condition, state.cpsr)) {
                pc += 4U;
                continue;
            }
            if (inst.kind == arm::InstructionKind::Branch && !inst.link && !inst.exchange) {
                const auto target = pc + 8U + inst.immediate;
                if (target <= pc || target > store_pc || (target & 3U))
                    return false;
                pc = target;
                continue;
            }
            if (inst.kind == arm::InstructionKind::ExclusiveTransfer && inst.access_size == 4U &&
                inst.rn != 15U && state.registers[inst.rn] + inst.immediate == data_address) {
                if (!inst.load)
                    return loaded && pc == store_pc;
                if (loaded || pc != load_pc || inst.rd == 15U)
                    return false;
                const auto offset = data_address - (data_address & ~(native_page_size - 1U));
                std::uint32_t value = 0;
                for (unsigned byte = 0; byte < 4; ++byte)
                    value |= std::to_integer<std::uint32_t>(data[offset + byte]) << (8U * byte);
                state.registers[inst.rd] = value;
                loaded = true;
            } else if (inst.kind == arm::InstructionKind::DataProcessing &&
                inst.opcode == 10U && inst.immediate_operand && inst.rn != 15U) {
                // CMP updates flags only. The carry input is relevant to
                // other ALU operations, but CMP's subtraction determines C.
                state.cpsr = arm::calculate_alu(inst.opcode, true, state.registers[inst.rn],
                    { inst.immediate, false }, state.cpsr).cpsr;
            } else {
                return false;
            }
            pc += 4U;
        }
        return false;
    }

};

} // namespace ilemu::execution::native_a32
