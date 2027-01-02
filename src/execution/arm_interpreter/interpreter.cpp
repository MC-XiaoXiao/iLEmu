/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "arm/program_status.hpp"
#include "arm_interpreter/interpreter.hpp"
#include "execution/cooperation.hpp"
#include "simd.hpp"
#include "arm/a32_decode.hpp"
#include "arm/integer_semantics.hpp"
#include "arm/t32_decode.hpp"
#include "arm/multiply.hpp"
#include "arm/integer_divide.hpp"
#include "arm/integer_transform.hpp"
#include "arm/parallel_saturating.hpp"
#include "arm/saturating_arithmetic.hpp"
#include "arm/parallel_arithmetic.hpp"
#include "arm/floating_conversion.hpp"
#include "arm/floating_arithmetic.hpp"
#include "arm/floating_comparison.hpp"
#include "arm/floating_immediate.hpp"
#include "arm/floating_system.hpp"
#include "arm/pc_write.hpp"
#include "arm/architectural_stop.hpp"
#include "arm_memory/multiple.hpp"
#include "arm_memory/transfer.hpp"
#include "arm_memory/exclusive.hpp"
#include "arm_memory/vector_transfer.hpp"

namespace ilemu::execution {
namespace {
    std::uint32_t read_register(
        const CpuThreadState& state, unsigned reg, const arm::Instruction& inst)
    {
        if (reg != 15)
            return state.registers[reg];
        const auto pc = state.registers[15] + inst.pc_offset;
        return inst.align_pc ? pc & ~3U : pc;
    }

    using arm::AluResult;
    AluResult data_processing(
        const CpuThreadState& state, const arm::Instruction& inst)
    {
        const bool carry = (state.cpsr & (1U << 29)) != 0;
        const auto shifted =
            inst.immediate_operand
                ? arm::ShiftResult { inst.immediate,
                      inst.shift_amount == 0 ? carry
                                             : (inst.immediate >> 31) != 0 }
                : arm::shift(read_register(state, inst.rm, inst), inst.shift,
                      inst.register_shift ? state.registers[inst.rs] & 255U
                                          : inst.shift_amount,
                      carry, inst.register_shift);
        return arm::calculate_alu(inst.opcode, inst.set_flags,
            read_register(state, inst.rn, inst), shifted, state.cpsr);
    }

    struct Profiles {
        ThumbArithmeticProfile arithmetic;
        VfpRegisterProfile vfp;
        VfpInstructionProfile floating;
        ArmInstructionProfile architecture;
        IntegerDivideProfile division;
        ThumbMemoryProfile memory;
        AdvancedSimdProfile simd;
        AluPcWriteProfile pc_write;
        FloatingExceptionProfile exceptions;
        bool operator==(const Profiles&) const = default;

        static Profiles read(const InstructionSource& source)
        {
            return { source.thumb_arithmetic_profile(), source.vfp_register_profile(),
                source.vfp_instruction_profile(), source.arm_instruction_profile(),
                source.integer_divide_profile(), source.thumb_memory_profile(),
                source.advanced_simd_profile(), source.alu_pc_write_profile(),
                source.floating_exception_profile() };
        }
    };
}

struct ArmInterpreter::PageCache {
    struct Entry {
        std::uint32_t bits;
        unsigned it;
        bool thumb;
        std::optional<arm::Instruction> decoded;
    };
    static constexpr unsigned index_bits = 9;
    std::array<Entry, 1U << index_bits> entries {};
    std::shared_ptr<const CodeIdentity> identity;
    Profiles profiles {};

    const Profiles& bind(const InstructionSource& source)
    {
        auto key = source.instruction_model_identity();
        if (!key || key != identity) {
            const auto next = Profiles::read(source);
            // The whole table shares one model key. Dynamic sources can
            // reuse decodes only while every profile remains identical.
            if (next != profiles) {
                for (auto& entry : entries)
                    entry.decoded.reset();
                profiles = next;
            }
            identity = std::move(key);
        }
        return profiles;
    }
};

ArmInterpreter::ArmInterpreter() = default;
ArmInterpreter::~ArmInterpreter() = default;

RunResult ArmInterpreter::run(
    CpuThreadState& state, InstructionSource& source, const RunRequest& request)
{
    return run_slice(state, source, request, context_, UINT64_MAX);
}

RunResult ArmInterpreter::run_slice(CpuThreadState& state,
    InstructionSource& source, const RunRequest& request, ExecutorContext& context,
    std::uint64_t instruction_limit, std::uint64_t ticks_consumed)
{
    return run_slice_impl<false>(state, source, request, context, instruction_limit,
        ticks_consumed, nullptr);
}

RunResult ArmInterpreter::run_page(CpuThreadState& state, InstructionSource& source,
    InstructionRegion region, std::chrono::steady_clock::time_point deadline,
    StopRequests& stops)
{
    if (!page_cache_)
        page_cache_ = std::make_unique<PageCache>();
    const PageSlice slice { *page_cache_, region, stops };
    const RunRequest request { .tick_budget = UINT64_MAX, .deadline = deadline,
        .block_end_pc = std::nullopt };
    return run_slice_impl<true>(state, source, request, context_, 128, 0, &slice);
}

template<bool assisted>
RunResult ArmInterpreter::run_slice_impl(CpuThreadState& state,
    InstructionSource& source, const RunRequest& request, ExecutorContext& context,
    std::uint64_t instruction_limit, std::uint64_t ticks_consumed, const PageSlice* page)
{
    context.bind_memory(source.data_memory());
    RunResult result;
    result.ticks_consumed = ticks_consumed;
    std::uint64_t instructions = 0;
    const auto profiles = assisted ? page->cache.bind(source) : Profiles::read(source);
    const bool mixed_timing = source.supports_mixed_instruction_timing();
    std::unique_ptr<InstructionLease> lease;
    std::optional<InstructionRegion> leased_region;
    // Page tables are borrowed for one code lease. Keep checked accesses,
    // which can change the VM, on the existing release-and-reacquire path.
    std::optional<DirectMemory> leased_memory;
    const auto direct_view = [&](MemoryAccess& memory) {
        if (!assisted || !lease)
            return memory.direct_memory();
        if (!leased_memory)
            leased_memory = memory.direct_memory();
        return *leased_memory;
    };
    bool leased_thumb = false;
    unsigned leased_instructions = 0;
    for (;;) {
        result.pc = state.registers[15];
        result.instruction.reset();
        result.memory_fault.reset();
        result.reason = context.stops.consume();
        if constexpr (assisted)
            result.reason = result.reason | page->stops.consume();
        if (!assisted && result.ticks_consumed >= request.tick_budget &&
            request.mode != ExecutionMode::SingleStep)
            result.reason = result.reason | StopReason::TickBudget;
        const bool timed = request.deadline != std::chrono::steady_clock::time_point::max();
        if (((assisted || timed) && GuestCooperationScope::requested()) ||
            (timed && (!assisted || instructions % 8 == 0) &&
                std::chrono::steady_clock::now() >= request.deadline))
            result.reason = result.reason | StopReason::HostDeadline;
        if (result.reason != StopReason::None)
            return result;
        if (instructions == instruction_limit || (assisted &&
                (result.pc < page->region.begin || result.pc >= page->region.end)))
            return result;
        const bool thumb = (state.cpsr & 0x20U) != 0;
        const auto it = arm::it_state(state.cpsr);
        if ((state.cpsr & (0x1fU | 0x01000000U)) != 0x10U ||
            (!thumb && it != 0)) {
            result.reason = StopReason::UnsupportedInstruction;
            return result;
        }
        if ((result.pc & (thumb ? 1U : 3U)) != 0) {
            result.reason = StopReason::FetchFault;
            return result;
        }
        // Reuse the source's existing pinned, inspectable view. Bound each
        // lease so a register-only loop also releases pending memory writers.
        const bool can_continue = lease && leased_region && leased_instructions < 32 &&
            (thumb == leased_thumb || mixed_timing);
        if (assisted && can_continue &&
            (result.pc < leased_region->begin || result.pc >= leased_region->end)) {
            // A branch between denied pages can stay in the same lease only
            // when the target is already executable, resident and pinned.
            const auto view = lease->cached_continuation(result.pc);
            if (view && view->inspectable)
                leased_region = view->region;
        }
        const bool reuse = can_continue && result.pc >= leased_region->begin &&
            std::uint64_t { result.pc } + 4U <= leased_region->end;
        if (!reuse) {
            lease.reset();
            leased_memory.reset();
            lease = source.acquire_code_lease(result.pc, thumb);
            leased_thumb = thumb;
            leased_instructions = 0;
            if (auto fault = source.prepare_instruction_fetch(
                    result.pc, thumb ? 2U : 4U)) {
                result.memory_fault = fault;
                result.reason = StopReason::FetchFault;
                return result;
            }
        }
        std::optional<std::uint16_t> second;
        if (thumb) {
            const auto first = source.fetch16(result.pc);
            if (first && arm::thumb_is_wide(*first)) {
                if (!reuse) {
                    if (auto fault = source.prepare_instruction_fetch(
                            result.pc + 2U, 2U)) {
                        result.memory_fault = fault;
                        result.reason = StopReason::FetchFault;
                        return result;
                    }
                }
                second = source.fetch16(result.pc + 2U);
            }
            if (!first || (arm::thumb_is_wide(*first) && !second)) {
                result.reason = StopReason::FetchFault;
                return result;
            }
            result.instruction =
                *first | (std::uint32_t { second.value_or(0) } << 16U);
        } else {
            result.instruction = source.fetch32(result.pc);
        }
        if (!result.instruction) {
            result.reason = StopReason::FetchFault;
            return result;
        }
        if (!reuse) {
            const auto view = lease ? lease->cached_continuation(result.pc)
                                    : std::nullopt;
            leased_region = view && view->inspectable
                ? std::optional { view->region } : std::nullopt;
        }
        ++leased_instructions;
        const auto bits = *result.instruction;
        const auto decode = [&] {
            if (thumb)
                return arm::decode_t32(static_cast<std::uint16_t>(bits), second, it,
                    profiles.arithmetic, profiles.vfp, profiles.architecture,
                    profiles.floating, profiles.division, profiles.memory, profiles.simd);
            return arm::decode_a32(bits, profiles.vfp, profiles.architecture,
                profiles.floating, profiles.division, profiles.simd);
        };
        // Always fetch both halves of wide instructions before consulting
        // the cache. No lease, translation or guest pointer escapes the run.
        std::optional<arm::Instruction> local;
        const auto& inst = [&]() -> const arm::Instruction& {
            if constexpr (!assisted)
                return local.emplace(decode());
            auto& table = page->cache.entries;
            // The decoder returns PC-relative operands. Identical instruction
            // words at different addresses can share a decode, and branches
            // to the same offset in another page no longer evict each other.
            const auto key = bits ^ (it << 16U) ^ (thumb ? 0x80000000U : 0U);
            const auto slot = (key * 0x9e3779b9U) >> (32U - PageCache::index_bits);
            auto& entry = table[slot];
            if (!entry.decoded || entry.bits != bits || entry.thumb != thumb || entry.it != it)
                entry = { bits, it, thumb, decode() };
            return *entry.decoded;
        }();
        const bool passed = arm::condition_passed(inst.condition, state.cpsr);
        if (inst.condition == 15 ||
            (passed &&
                (inst.kind == arm::InstructionKind::Unsupported ||
                    (inst.kind == arm::InstructionKind::FloatingArithmetic &&
                        (state.fpscr & arm::floating_arithmetic_controls(
                            std::get<arm::FloatingArithmeticOperands>(inst.vector).operation)) != 0) ||
                    (inst.kind == arm::InstructionKind::FloatingImmediate &&
                        (state.fpscr & arm::floating_vector_controls) != 0) ||
                    (inst.kind == arm::InstructionKind::FloatingComparison &&
                        (state.fpscr & arm::floating_comparison_controls) != 0) ||
                    (inst.kind == arm::InstructionKind::FloatingConversion &&
                        (state.fpscr & arm::floating_exception_enables) != 0) ||
                    ((inst.kind == arm::InstructionKind::TableBranch ||
                         inst.kind == arm::InstructionKind::Transfer ||
                         inst.kind == arm::InstructionKind::DualTransfer ||
                         inst.kind == arm::InstructionKind::ExclusiveTransfer ||
                         inst.kind == arm::InstructionKind::Swap ||
                         inst.kind == arm::InstructionKind::MultipleTransfer ||
                         inst.kind == arm::InstructionKind::VectorTransfer) &&
                        !source.data_memory())))) {
            result.reason = StopReason::UnsupportedInstruction;
            return result;
        }
        const bool alu_pc = arm::alu_writes_pc(inst);
        AluResult alu { };
        std::optional<arm::PcWrite> alu_target;
        if (passed && inst.kind == arm::InstructionKind::DataProcessing) {
            alu = data_processing(state, inst);
            if (alu_pc) {
                alu_target = arm::alu_write_pc(
                    alu.value, thumb, profiles.pc_write);
                if (!alu_target) {
                    result.reason = StopReason::UnsupportedInstruction;
                    return result;
                }
            }
        }
        std::uint32_t branch_target = 0;
        if (passed && inst.kind == arm::InstructionKind::BranchExchange) {
            branch_target = read_register(state, inst.rm, inst);
            if ((branch_target & 3U) == 2U) {
                result.reason = StopReason::UnsupportedInstruction;
                return result;
            }
        }
        // Native assists retire instructions without charging guest ticks.
        std::uint64_t ticks = 0;
        if constexpr (!assisted) {
            ticks = mixed_timing ? source.ticks_for_instruction(thumb, result.pc, bits)
                                 : source.ticks_for_instruction(result.pc, bits);
            if (ticks == 0 || ticks > UINT64_MAX - result.ticks_consumed) {
                result.reason = StopReason::InvalidTiming;
                return result;
            }
        }
        if (passed) {
            if (const auto stop = arm::ArchitecturalStop::from(inst)) {
                stop->retire(state, result, thumb, it, ticks, request.mode);
                if constexpr (assisted)
                    ++result.low_address_assisted_instructions;
                return result;
            }
        }
        if (passed) {
            switch (inst.kind) {
            case arm::InstructionKind::FloatingSystem: {
                const auto& v = std::get<arm::FloatingSystemOperands>(inst.vector);
                if (!v.to_core)
                    state.fpscr = state.registers[v.core] &
                        arm::fpscr_write_mask(profiles.exceptions);
                else if (v.core == 15)
                    state.cpsr = (state.cpsr & 0x0fffffffU) |
                        (state.fpscr & 0xf0000000U);
                else
                    state.registers[v.core] = state.fpscr;
                break;
            }
            case arm::InstructionKind::ClearExclusive:
            case arm::InstructionKind::Swap:
            case arm::InstructionKind::ExclusiveTransfer: {
                const auto transfer = arm_memory::prepare_exclusive(state, inst);
                lease.reset();
                const auto completion = arm_memory::complete_exclusive(
                    state, source.data_memory(), context.exclusive, transfer);
                if (completion.reason != StopReason::None) {
                    result.reason = completion.reason;
                    result.memory_fault = completion.fault;
                    return result;
                }
                break;
            }
            case arm::InstructionKind::SystemControl:
                switch (inst.system) {
                case arm::SystemOperation::ProgramStatusRegister:
                    if (inst.load)
                        state.registers[inst.rd] = arm::read_program_status(state.cpsr);
                    else {
                        const auto mask = arm::program_status_write_mask(inst.opcode);
                        const auto value = inst.immediate_operand
                            ? inst.immediate : state.registers[inst.rd];
                        state.cpsr = (state.cpsr & ~mask) | (value & mask);
                    }
                    break;
                case arm::SystemOperation::ThreadPointerReadWrite:
                    if (inst.load)
                        state.registers[inst.rd] = state.thread_pointer_user_rw;
                    else
                        state.thread_pointer_user_rw = state.registers[inst.rd];
                    break;
                case arm::SystemOperation::ThreadPointerReadOnly:
                    state.registers[inst.rd] = state.cthread_self.value_or(0);
                    break;
                default:
                    // Checked accesses complete synchronously; the next
                    // instruction reacquires its code view, including for ISB.
                    lease.reset();
                    std::atomic_thread_fence(std::memory_order_seq_cst);
                    break;
                }
                break;
            case arm::InstructionKind::VectorTransfer: {
                auto& memory = *source.data_memory();
                const auto transfer = arm_memory::prepare_vector(state, inst,
                    direct_view(memory).permits_unaligned != 0);
                lease.reset();
                const auto completion =
                    arm_memory::complete_vector(state, memory, transfer);
                if (completion.reason != StopReason::None) {
                    result.reason = completion.reason;
                    result.memory_fault = completion.fault;
                    return result;
                }
                break;
            }
            case arm::InstructionKind::MultipleTransfer: {
                auto& memory = *source.data_memory();
                const auto direct = direct_view(memory);
                const auto offset = direct.pc_store_offset;
                if (!inst.load && (inst.registers & 0x8000U) != 0 &&
                    offset != 8 && offset != 12) {
                    result.reason = StopReason::UnsupportedInstruction;
                    return result;
                }
                const auto transfer =
                    arm_memory::prepare_multiple(state, inst, offset);
                std::optional<arm_memory::Completion> completion;
                if (assisted && lease)
                    completion = inst.load
                        ? arm_memory::try_direct_load_multiple(state, direct, transfer)
                        : arm_memory::try_leased_store(state, memory, transfer);
                if (!completion) {
                    lease.reset();
                    completion = arm_memory::complete_multiple(state, memory, transfer);
                }
                if (completion->reason != StopReason::None) {
                    result.reason = completion->reason;
                    result.memory_fault = completion->fault;
                    return result;
                }
                break;
            }
            case arm::InstructionKind::TableBranch:
            case arm::InstructionKind::DualTransfer:
            case arm::InstructionKind::Transfer: {
                auto& memory = *source.data_memory();
                const auto direct = direct_view(memory);
                if (inst.rd == 15 && !inst.load &&
                    direct.pc_store_offset != 8 &&
                    direct.pc_store_offset != 12) {
                    result.reason = StopReason::UnsupportedInstruction;
                    return result;
                }
                const auto transfer =
                    arm_memory::prepare(state, inst, direct.pc_store_offset);
                // Page assists own a stable VM view. Drop the bounded code
                // lease before any checked access that can change the view.
                std::optional<arm_memory::Completion> completion;
                if (assisted && lease)
                    completion = inst.load
                        ? arm_memory::try_direct_load(state, direct, transfer)
                        : arm_memory::try_leased_store(state, memory, transfer);
                if (!completion) {
                    lease.reset();
                    completion = arm_memory::complete(state, memory, transfer);
                }
                if (completion->reason != StopReason::None) {
                    result.reason = completion->reason;
                    result.memory_fault = completion->fault;
                    return result;
                }
                break;
            }
            case arm::InstructionKind::DataProcessing:
                if (alu_pc) {
                    state.registers[15] = alu_target->address;
                    state.cpsr = (alu.cpsr & ~0x20U) |
                        (alu_target->thumb ? 0x20U : 0U);
                } else {
                    if (inst.opcode < 8 || inst.opcode > 11)
                        state.registers[inst.rd] = alu.value;
                    state.cpsr = alu.cpsr;
                }
                break;
            case arm::InstructionKind::ParallelArithmetic: {
                const auto result = arm::parallel_arithmetic(inst,
                    state.registers[inst.rn], state.registers[inst.rm], state.cpsr);
                state.registers[inst.rd] = result.value;
                state.cpsr = result.cpsr;
                break;
            }
            case arm::InstructionKind::SaturatingArithmetic: {
                const auto result = arm::saturating_arithmetic(inst,
                    state.registers[inst.rn], state.registers[inst.rm], state.cpsr);
                state.registers[inst.rd] = result.value;
                state.cpsr = result.cpsr;
                break;
            }
            case arm::InstructionKind::ParallelSaturating:
                state.registers[inst.rd] = arm::parallel_saturating(inst,
                    state.registers[inst.rn], state.registers[inst.rm]);
                break;
            case arm::InstructionKind::IntegerTransform:
                state.registers[inst.rd] = arm::integer_transform(inst,
                    state.registers[inst.rm], state.registers[inst.rn]);
                break;
            case arm::InstructionKind::IntegerDivide:
                state.registers[inst.rd] = arm::integer_divide(inst,
                    state.registers[inst.rn], state.registers[inst.rm]);
                break;
            case arm::InstructionKind::PackHalfword: {
                const auto shifted = arm::shift(state.registers[inst.rm],
                    inst.shift, inst.shift_amount, false, false).value;
                const auto a = state.registers[inst.rn];
                state.registers[inst.rd] = inst.shift == arm::ShiftKind::Lsl
                    ? (a & 0xffffU) | (shifted & 0xffff0000U)
                    : (a & 0xffff0000U) | (shifted & 0xffffU);
                break;
            }
            case arm::InstructionKind::FloatingArithmetic: {
                const auto& v = std::get<arm::FloatingArithmeticOperands>(inst.vector);
                const auto value = [&](unsigned word) {
                    std::uint64_t result = state.extension_registers[word];
                    if (v.wide)
                        result |= std::uint64_t { state.extension_registers[word + 1U] } << 32U;
                    return result;
                };
                const auto result = arm::calculate_floating(v, value(v.first),
                    value(v.second), value(v.destination), state.fpscr);
                state.extension_registers[v.destination] = static_cast<std::uint32_t>(result.value);
                if (v.wide)
                    state.extension_registers[v.destination + 1U] = static_cast<std::uint32_t>(result.value >> 32U);
                state.fpscr |= result.exceptions;
                break;
            }
            case arm::InstructionKind::FloatingImmediate: {
                const auto& v = std::get<arm::FloatingImmediateOperands>(inst.vector);
                const auto value = arm::expand_floating_immediate(v);
                state.extension_registers[v.destination] = static_cast<std::uint32_t>(value);
                if (v.wide)
                    state.extension_registers[v.destination + 1U] = static_cast<std::uint32_t>(value >> 32U);
                break;
            }
            case arm::InstructionKind::FloatingComparison: {
                const auto& v = std::get<arm::FloatingComparisonOperands>(inst.vector);
                const auto value = [&](unsigned word) {
                    return std::uint64_t { state.extension_registers[word] } |
                        (v.wide ? std::uint64_t { state.extension_registers[word + 1U] } << 32U : 0U);
                };
                const auto comparison = arm::compare_floating(v,
                    value(v.first), v.with_zero ? 0U : value(v.second), state.fpscr);
                state.fpscr = (state.fpscr & 0x0fffffffU) |
                    comparison.nzcv | comparison.exceptions;
                break;
            }
            case arm::InstructionKind::FloatingConversion: {
                const auto& v = std::get<arm::FloatingConversionOperands>(inst.vector);
                std::uint64_t input = state.extension_registers[v.source];
                if (v.source_double)
                    input |= std::uint64_t { state.extension_registers[v.source + 1U] } << 32U;
                const auto converted = arm::convert_floating(v, input, state.fpscr);
                state.extension_registers[v.destination] = static_cast<std::uint32_t>(converted.value);
                if (v.destination_double)
                    state.extension_registers[v.destination + 1U] = static_cast<std::uint32_t>(converted.value >> 32U);
                state.fpscr |= converted.exceptions;
                break;
            }
            case arm::InstructionKind::VectorCoreMove:
                move_core_vector(state,
                    std::get<arm::VectorCoreMoveOperands>(inst.vector));
                break;
            case arm::InstructionKind::VectorDuplicate:
                duplicate_vector(state,
                    std::get<arm::VectorDuplicateOperands>(inst.vector));
                break;
            case arm::InstructionKind::VectorFloatingConversion:
                convert_vector(state,
                    std::get<arm::VectorFloatingConversionOperands>(inst.vector));
                break;
            case arm::InstructionKind::VectorFloatingArithmetic:
                floating_vector(state,
                    std::get<arm::VectorFloatingArithmeticOperands>(inst.vector));
                break;
            case arm::InstructionKind::VectorIntegerArithmetic:
                integer_vector(state,
                    std::get<arm::VectorIntegerOperands>(inst.vector));
                break;
            case arm::InstructionKind::VectorBitwise:
                bitwise_vector(state,
                    std::get<arm::VectorBitwiseOperands>(inst.vector));
                break;
            case arm::InstructionKind::VectorImmediate:
                immediate_vector(state,
                    std::get<arm::VectorImmediateOperands>(inst.vector));
                break;
            case arm::InstructionKind::VectorExtract:
                extract_vector(state,
                    std::get<arm::VectorExtractOperands>(inst.vector));
                break;
            case arm::InstructionKind::VectorShiftImmediate:
                shift_vector(state,
                    std::get<arm::VectorShiftImmediateOperands>(inst.vector));
                break;
            case arm::InstructionKind::VectorReverse:
                reverse_vector(state,
                    std::get<arm::VectorReverseOperands>(inst.vector));
                break;
            case arm::InstructionKind::WideImmediate:
                state.registers[inst.rd] =
                    inst.opcode != 0 ? (state.registers[inst.rd] & 0xffffU) |
                                           (inst.immediate << 16U)
                                     : inst.immediate;
                break;
            case arm::InstructionKind::Multiply: {
                const auto product = arm::calculate_multiply(inst, state.registers[inst.rm],
                    state.registers[inst.rs], state.registers[inst.rd],
                    state.registers[inst.rn], state.cpsr);
                state.registers[inst.rd] = static_cast<std::uint32_t>(product.value);
                if (arm::multiply_writes_pair(inst))
                    state.registers[inst.rn] = static_cast<std::uint32_t>(product.value >> 32U);
                state.cpsr = product.cpsr;
                break;
            }
            case arm::InstructionKind::Branch:
                if (inst.link)
                    state.registers[14] =
                        (result.pc + inst.size) | (thumb ? 1U : 0U);
                if (inst.exchange)
                    state.cpsr ^= 0x20U;
                break;
            case arm::InstructionKind::BranchExchange:
                if (inst.link)
                    state.registers[14] =
                        (result.pc + inst.size) | (thumb ? 1U : 0U);
                state.cpsr =
                    (state.cpsr & ~(1U << 5)) | ((branch_target & 1U) << 5);
                break;
            default:
                break;
            }
        }
        const bool compare_branch =
            inst.kind == arm::InstructionKind::CompareBranch &&
            ((state.registers[inst.rn] != 0) == (inst.opcode != 0));
        if (!(passed &&
                (inst.kind == arm::InstructionKind::TableBranch ||
                    inst.kind == arm::InstructionKind::Transfer ||
                    inst.kind == arm::InstructionKind::DualTransfer ||
                    inst.kind == arm::InstructionKind::ExclusiveTransfer ||
                    inst.kind == arm::InstructionKind::Swap ||
                    inst.kind == arm::InstructionKind::ClearExclusive ||
                    inst.kind == arm::InstructionKind::MultipleTransfer ||
                    inst.kind == arm::InstructionKind::VectorTransfer ||
                    alu_pc)))
            state.registers[15] =
                passed && (inst.kind == arm::InstructionKind::Branch ||
                              compare_branch)
                    ? (inst.align_pc ? (result.pc + inst.pc_offset) & ~3U
                                     : result.pc + inst.pc_offset) +
                          inst.immediate
                : passed && inst.kind == arm::InstructionKind::BranchExchange
                    ? branch_target & ((branch_target & 1U) != 0 ? ~1U : ~3U)
                    : result.pc + inst.size;
        if (thumb)
            state.cpsr = arm::with_it_state(
                state.cpsr, passed && inst.kind == arm::InstructionKind::IfThen
                                ? inst.immediate
                                : arm::advance_it(it));
        if constexpr (assisted)
            ++result.low_address_assisted_instructions;
        else
            result.ticks_consumed += ticks;
        if (request.mode == ExecutionMode::SingleStep) {
            result.pc = state.registers[15];
            result.reason = StopReason::SingleStep;
            return result;
        }
        if (request.stop_at_control_flow &&
            (state.registers[15] != result.pc + inst.size ||
                ((state.cpsr & 0x20U) != 0) != thumb ||
                request.block_end_pc == state.registers[15])) {
            result.pc = state.registers[15];
            result.reason = StopReason::BackendSwitch;
            return result;
        }
        ++instructions;
    }
}
}
