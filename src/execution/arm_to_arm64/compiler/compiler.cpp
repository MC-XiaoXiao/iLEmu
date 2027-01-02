/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "compiler.hpp"
#include "runtime/native_abi.hpp"
#include "register_writes.hpp"
#include "address_windows.hpp"
#include "address_segments.hpp"
#include "window_compilation.hpp"
#include "emit/native_frame.hpp"
#include "arm/program_status.hpp"
#include "cycle_tier.hpp"
#include "instruction_window.hpp"
#include "dynamic_backedge.hpp"
#include "emit/exchange_paths.hpp"
#include "arm/t32_decode.hpp"
#include "arm/multiply.hpp"
#include "emit/integer_emitter.hpp"
#include "emit/memory_emitter.hpp"
#include "emit/address_registers.hpp"
#include "emit/multiple_emitter.hpp"
#include "emit/simd_emitter.hpp"
#include "emit/floating_emitter.hpp"
#include "emit/floating_environment.hpp"
#include "floating_register_plan.hpp"
#include "arm/floating_conversion.hpp"
#include "arm/floating_arithmetic.hpp"
#include "arm/floating_comparison.hpp"
#include "arm/floating_system.hpp"
#include "arm/pc_write.hpp"
#include "emit/system_emitter.hpp"
#include "emit/exclusive_emitter.hpp"
#include "emit/vector_memory_emitter.hpp"
#include <algorithm>
#include <array>
#include <cstddef>
#include <deque>
#include <limits>
#include <map>
#include <memory_resource>
#include <stdexcept>
#include <oaknut/oaknut.hpp>
#include <type_traits>
#include <tuple>
#include <utility>

namespace ilemu::execution::arm64 {
namespace {
    using namespace oaknut;
    using namespace oaknut::util;
    static_assert(std::is_standard_layout_v<CpuThreadState>);
    static_assert(std::is_standard_layout_v<NativeOutcome>);
    constexpr auto cpsr_offset = offsetof(CpuThreadState, cpsr);
    constexpr unsigned maximum_trace_instructions = 256;

    struct Exit {
        Label label;
        // Empty only when the control callback already published the reason.
        std::optional<StopReason> reason;
        std::uint64_t ticks;
        std::uint32_t state_pc, report_pc, word, svc;
        bool dynamic_pc, instruction, backedge, thumb;
        unsigned it;
        unsigned address_mask;
        AddressRegisters::Offsets deferred_offsets;
        auto payload() const
        {
            return std::tuple { reason, state_pc, report_pc, word, svc,
                dynamic_pc, instruction, it, thumb, address_mask };
        }
    };
    class Emitter {
    public:
        Emitter(CompiledTrace& trace, bool big_endian, bool thumb,
            std::uint32_t pc, unsigned it, bool single_step,
            std::pmr::memory_resource* temporary, bool fast_reads, bool cache_reads,
            std::optional<RegisterShiftRange> shift_range,
            const AddressWindows* windows, const FloatingRegisterPlan* floating,
            const AddressSegments* segments, const AddressWindows* promotion_windows,
            bool address_registers)
            : trace_(trace)
            , code_(trace.words, reinterpret_cast<std::uint32_t*>(0x1000))
            , vectors_(code_, floating && floating->scalars.count != 0
                  ? &floating->scalars : nullptr)
            , arithmetic_(code_, vectors_)
            , floating_(floating && floating->standard_controls)
            , integer_(code_, shift_range)
            , exchanges_(code_, integer_)
            , address_registers_(code_, address_registers
                  ? segments ? segments->registers().plan()
                             : windows ? windows->register_plan() : AddressRegisterPlan {}
                  : AddressRegisterPlan {})
            , address_scopes_(address_registers && segments ? &segments->registers() : nullptr)
            , memory_(code_, integer_, big_endian, fast_reads, cache_reads,
                fast_reads && !single_step, temporary, windows, segments)
            , vector_splits_(*temporary)
            , windows_(windows)
            , promotion_windows_(promotion_windows)
            , thumb_(thumb)
            , entry_thumb_(thumb)
            , split_vectors_(fast_reads && !single_step && !windows)
            , backedge_(pc, it, thumb, !single_step)
            , head_(*temporary), loop_tail_(*temporary), epilogue_(*temporary)
            , exits_(temporary)
        {
            memory_.addresses().registers(&address_registers_);
        }
        Label label() const
        {
            return Label { *exits_.get_allocator().resource() };
        }
        Label& exit(std::optional<StopReason> reason, std::uint64_t ticks,
            std::uint32_t pc, std::optional<std::uint32_t> word = { },
            std::uint32_t svc = 0, bool dynamic_pc = false,
            std::optional<unsigned> it = { }, bool backedge = true)
        {
            exits_.push_back({ label(), reason, ticks,
                reason == StopReason::Svc ? pc + size_ : pc, pc,
                word.value_or(0), svc, dynamic_pc, word.has_value(), backedge,
                thumb_,
                it.value_or(it_), address_registers_.mask(),
                address_registers_.deferred_offsets() });
            return exits_.back().label;
        }
        void observe_instruction(const arm::Instruction& inst)
        {
            // Static branch continuations neither call out nor touch SIMD.
            // Each compiled entry still defines its first product before use.
            arithmetic_.observe(inst, arithmetic_.has_product() &&
                (inst.kind == arm::InstructionKind::Branch ||
                    inst.kind == arm::InstructionKind::CompareBranch ||
                    IntegerEmitter::preserves_vector_scratch(inst)));
        }
        void location(unsigned it, unsigned size)
        {
            it_ = it;
            size_ = size;
        }
        void position(unsigned step)
        {
            if (address_scopes_) {
                const auto scope = address_scopes_->at(step);
                address_registers_.scope(scope.allowed, scope.ending);
            }
            memory_.addresses().position(step);
        }
        void retired(unsigned it) { it_ = it; }
        void mode(bool thumb) { thumb_ = thumb; }
        void disable_backedges() { backedge_.disable(); }
        unsigned expansion_copies(unsigned maximum)
        {
            const auto total_growth = memory_.read_expansion_growth();
            if (total_growth == 0)
                return maximum;
            const auto words = trace_.words.size() - cycle_end_;
            const auto growth = total_growth - cycle_growth_;
            cycle_end_ = trace_.words.size();
            cycle_growth_ = total_growth;
            if (first_cycle_words_ == 0) {
                first_cycle_words_ = words;
                first_cycle_growth_ = growth;
                return std::max(1U, static_cast<unsigned>(
                    maximum * (words - growth) / words));
            }
            // First-use invariant guards can dwarf the repeated body. Charge
            // the first copy separately, then measure the steady second copy
            // before multiplying added read code across the old copy budget.
            const auto budget = first_cycle_words_ - first_cycle_growth_ +
                (maximum - 1U) * (words - growth);
            const auto copies = budget > first_cycle_words_
                ? 1U + static_cast<unsigned>((budget - first_cycle_words_) / words)
                : 1U;
            return std::min(maximum, std::max(2U, copies));
        }
        bool continue_cycle(std::uint32_t fallthrough)
        {
            Exit* continuation = nullptr;
            for (auto& out : exits_) {
                if (!accepts_backedge(out))
                    continue;
                if (continuation)
                    return false;
                continuation = &out;
            }
            if (!continuation)
                return false;
            // A failed instruction condition follows its ordinary paid exit.
            code_.B(exit(StopReason::None, trace_.maximum_ticks, fallthrough));
            code_.l(continuation->label);
            // Binding resolved every incoming branch. A new label keeps the
            // precise prefix exit; a matching target falls into the next copy.
            continuation->label = label();
            backedge_.branch_on_mismatch(code_, continuation->label);
            continued_cycle_ = true;
            return true;
        }
        void prologue()
        {
            NativeFrame::entry(trace_.words);
            integer_.enter_shift_range();
            entry_end_ = cycle_end_ = trace_.words.size();
            code_.l(head_);
        }
        void finish(std::uint32_t pc, CycleExpansion expansion)
        {
            const bool natural_backedge = trace_.closed;
            trace_.closed |= std::any_of(exits_.begin(), exits_.end(),
                [&](const Exit& out) { return accepts_backedge(out); });
            // Only a guarded dynamic edge may loop. An ordinary fallthrough
            // still publishes its paid prefix and next PC to the dispatcher.
            if (!natural_backedge)
                code_.B(exit(StopReason::None, trace_.maximum_ticks, pc));
            if (trace_.closed) {
                // Every accepted edge has returned to the entry ISA/IT.
                mode(entry_thumb_);
                code_.l(loop_tail_);
                address_registers_.finish_group();
                if (AddSubImm::is_valid(trace_.maximum_ticks))
                    code_.ADD(X24, X24, AddSubImm { trace_.maximum_ticks });
                else {
                    code_.MOV(X16, trace_.maximum_ticks);
                    code_.ADD(X24, X24, X16);
                }
                code_.SUB(X23, X23, 1);
                code_.CBZ(X23, exit(StopReason::None, 0, backedge_.pc(), { },
                    0, false, backedge_.it()));
                // The selector proved the first group before entry. Validate
                // advancing windows only when another group will execute.
                if (windows_ && windows_->advances())
                    windows_->guard_group(code_, exit(StopReason::None, 0,
                        backedge_.pc(), {}, 0, false, backedge_.it()));
                if (promotion_windows_) {
                    Label stay = label();
                    promotion_windows_->guard_group(code_, stay);
                    code_.B(exit(StopReason::None, 0, backedge_.pc(), {},
                        0, false, backedge_.it()));
                    code_.l(stay);
                }
                floating_.next_group(code_);
                code_.SUB(X30, X30, 1);
                code_.CBNZ(X30, head_);
                // Preserve caller-saved guest registers and flags across the
                // noexcept control call. Callee-saved page caches stay live.
                code_.MRS(X21, SystemReg::NZCV);
                for (int i = 0; i < 14; i += 2)
                    code_.STP(WReg { i }, WReg { i + 1 }, SP, 96 + i * 4);
                code_.STR(W14, SP, 152);
                floating_.leave(code_);
                code_.LDR(X16, X20, offsetof(NativeOutcome, poll));
                code_.LDR(X0, X20, offsetof(NativeOutcome, control));
                vectors_.flush();
                code_.BLR(X16);
                floating_.resume(code_);
                vectors_.restore();
                code_.STR(W0, X20, offsetof(NativeOutcome, reason));
                code_.MOV(W17, W0);
                code_.MOV(X30, std::max(1U, 4096U / trace_.instructions));
                for (int i = 0; i < 14; i += 2)
                    code_.LDP(WReg { i }, WReg { i + 1 }, SP, 96 + i * 4);
                code_.LDR(W14, SP, 152);
                code_.MSR(SystemReg::NZCV, X21);
                code_.CBNZ(W17, exit({ }, 0, backedge_.pc(), { }, 0, false,
                    backedge_.it()));
                code_.B(head_);
            }
            if (natural_backedge)
                code_.B(exit(StopReason::None, 0, pc));
            memory_.finish();
            vector_splits_.finish(code_, memory_.addresses(), vectors_);
            for (auto& fallback : exchanges_.pending()) {
                code_.l(fallback.label);
                mode(fallback.thumb);
                location(fallback.it, fallback.instruction.size);
                if (arm::alu_writes_pc(fallback.instruction)) {
                    alu_target(fallback.instruction, fallback.pc,
                        fallback.word, fallback.before, fallback.interworks);
                    retired(fallback.next_it);
                    alu_branch(fallback.instruction, fallback.pc,
                        fallback.ticks, fallback.interworks, false);
                } else {
                    exchange_target(fallback.instruction, fallback.pc,
                        fallback.word, fallback.before);
                    retired(fallback.next_it);
                    // A mismatched target cannot return to the trace entry.
                    exchange(fallback.instruction, fallback.pc,
                        fallback.ticks, false);
                }
            }
            struct SharedExit {
                Label label;
                const Exit* example = nullptr;
                unsigned count = 0;
            };
            std::pmr::map<decltype(Exit { }.payload()), SharedExit> shared {
                exits_.get_allocator().resource() };
            // Hot guarded dynamic edges can close during finish too. Keep
            // compact cold exits free of an extra payload-indexing pass.
            const bool share = natural_backedge || continued_cycle_ ||
                (trace_.closed && expansion == CycleExpansion::Hot);
            if (share) {
                for (const auto& out : exits_) {
                    auto& payload = shared.try_emplace(
                        out.payload(), SharedExit { label() }).first->second;
                    payload.example = &out;
                    ++payload.count;
                }
            }
            for (auto& out : exits_) {
                code_.l(out.label);
                if (accepts_backedge(out))
                    backedge_.emit(code_, loop_tail_);
                // Different paid prefixes can share the final state payload
                // after their entry-relative address updates are published.
                address_registers_.publish_offsets(out.deferred_offsets);
                code_.MOV(X16, out.ticks);
                if (!share) {
                    publish_exit(out);
                    continue;
                }
                auto& payload = shared.at(out.payload());
                if (payload.count == 1)
                    publish_exit(out);
                else
                    code_.B(payload.label);
            }
            for (auto& [key, payload] : shared) {
                if (payload.count == 1)
                    continue;
                code_.l(payload.label);
                publish_exit(*payload.example);
            }
            code_.l(epilogue_);
            floating_.leave(code_);
            vectors_.flush();
            NativeFrame::publish(trace_.words);
            memory_.leave();
            Label leave = label();
            code_.LDR(X16, X20, offsetof(NativeOutcome, continuation_dispatch));
            code_.CBZ(X16, leave);
            code_.BR(X16);
            code_.l(leave);
            NativeFrame::leave(trace_.words);
            std::vector<std::uint32_t> initial;
            VectorCodeGenerator entry(initial);
            memory_.enter(entry);
            floating_.enter(entry);
            vectors_.restore(entry);
            memory_.addresses().finalize(trace_.closed, trace_.words, entry);
            if (!initial.empty()) {
                // Only the entry prefix precedes this boundary and it contains
                // no branches. All body labels/relative branches move together;
                // backedges skip initialization. Preserve head alignment.
                entry.align(16);
                trace_.words.insert(trace_.words.begin() +
                        static_cast<std::ptrdiff_t>(entry_end_),
                    initial.begin(), initial.end());
            }
        }
        void conditional_skip(unsigned condition, Label& target)
        {
            if (condition != 14)
                code_.B(static_cast<Cond>(condition ^ 1U), target);
        }
        // Target legality precedes timing/retirement, matching the interpreter.
        void exchange_target(const arm::Instruction& inst, std::uint32_t pc,
            std::uint32_t word, std::uint64_t ticks)
        {
            code_.MOV(W17,
                integer_.reg(inst.rm,
                    (pc + inst.pc_offset) & (inst.align_pc ? ~3U : ~0U), W17));
            guard_exchange_target(pc, word, ticks);
        }
        void guard_exchange_target(std::uint32_t pc,
            std::uint32_t word, std::uint64_t ticks)
        {
            Label valid = label();
            code_.TBNZ(W17, 0, valid);
            code_.TBZ(W17, 1, valid);
            code_.B(exit(StopReason::UnsupportedInstruction, ticks, pc, word));
            code_.l(valid);
        }
        void exchange(
            const arm::Instruction& inst, std::uint32_t pc, std::uint64_t ticks,
            bool backedge = true)
        {
            if (inst.link)
                code_.MOV(W14, (pc + inst.size) | (thumb_ ? 1U : 0U));
            code_.BFI(W22, W17, 5, 1);
            Label arm_target = label(), done = label();
            code_.TBZ(W17, 0, arm_target);
            code_.AND(W15, W17, 0xfffffffeU);
            code_.B(done);
            code_.l(arm_target);
            code_.AND(W15, W17, 0xfffffffcU);
            code_.l(done);
            code_.B(exit(StopReason::None, ticks, 0, { }, 0, true,
                { }, backedge));
        }
        void alu_target(const arm::Instruction& inst, std::uint32_t pc,
            std::uint32_t word, std::uint64_t before, bool interworks)
        {
            // PC is scratch until retirement; fixed-PC exits restore it.
            // The decoder excludes flag-writing exception-return forms.
            integer_.alu(inst, pc);
            code_.MOV(W17, W15);
            if (interworks)
                guard_exchange_target(pc, word, before);
        }
        void alu_branch(const arm::Instruction& inst, std::uint32_t pc,
            std::uint64_t ticks, bool interworks, bool backedge = true)
        {
            if (interworks)
                exchange(inst, pc, ticks, backedge);
            else {
                code_.AND(W15, W17, thumb_ ? ~1U : ~3U);
                code_.B(exit(StopReason::None, ticks, 0, { }, 0, true, { }, backedge));
            }
        }
        bool fast_indirect(const arm::Instruction& inst, std::uint32_t pc,
            std::uint32_t word, std::uint64_t before, std::uint64_t ticks,
            unsigned next_it, bool interworks,
            std::optional<TraceLocation> successor = {})
        {
            const auto destination = successor.value_or(
                TraceLocation { backedge_.pc(), entry_thumb_, backedge_.it() });
            if (!interworks && thumb_ != destination.thumb)
                return false;
            if (successor ? destination.it != next_it :
                !backedge_.accepts(StopReason::None, ticks, true, next_it, ticks))
                return false;
            if (inst.condition != 14)
                conditional_skip(inst.condition,
                    exit(StopReason::None, ticks, pc + inst.size,
                        { }, 0, false, next_it));
            exchanges_.emit(inst, pc, word, before, ticks, it_, next_it,
                destination.pc, interworks, thumb_, destination.thumb);
            if (successor && thumb_ != destination.thumb) {
                code_.BFI(W22, WZR, 10, 6);
                code_.BFI(W22, WZR, 25, 2);
            }
            return true;
        }
        bool invariant_indirect() const { return exchanges_.invariant(); }
        void invalidate_written_registers(const arm::Instruction& inst)
        {
            floating_.join(inst);
            if (inst.kind != arm::InstructionKind::ParallelSaturating)
                integer_.clear_parallel_values();
            // Static branches leave X17 intact; ALU emission revokes scratch
            // knowledge on its general paths. Indirect PC writes still clear.
            if (inst.kind != arm::InstructionKind::Multiply &&
                inst.kind != arm::InstructionKind::Branch &&
                (inst.kind != arm::InstructionKind::DataProcessing ||
                    arm::alu_writes_pc(inst)))
                integer_.clear_multiply_addend();
            const auto invalidate = [&](unsigned reg) {
                exchanges_.invalidate(reg);
                integer_.invalidate_multiply_addend(reg);
            };
            for_written_register(inst, invalidate);
            memory_.addresses().observe(inst);
            if (inst.kind == arm::InstructionKind::MultipleTransfer) {
                exchanges_.invalidate_all();
            }
        }
        VectorCodeGenerator& code() { return code_; }
        void vector_transfer(const arm::Instruction& inst, std::uint32_t pc,
            std::uint32_t word, std::uint64_t before, std::uint64_t cost,
            unsigned before_it, bool big_endian)
        {
            VectorMemoryEmitter emitter { code_, big_endian, memory_.addresses(),
                vectors_, memory_.label_memory() };
            // A dominating reference needs no checked or completed exit.
            if (emitter.emit_cached(inst))
                return;
            auto& checked = exit(static_cast<StopReason>(vector_exit), before,
                pc, word, 0, false, before_it);
            VectorMemoryEmitter::Split* split = nullptr;
            const auto key = VectorMemoryEmitter::address(inst);
            const bool page_split = split_vectors_ && VectorMemoryEmitter::supports_split(inst);
            if (page_split || (key && memory_.addresses().uses_segment(*key))) {
                auto& completed = exit(StopReason::None, before + cost,
                    pc + inst.size, {}, 0, false, {}, false);
                split = &vector_splits_.add(inst, big_endian, completed,
                    checked, cost, page_split);
            }
            emitter.emit(inst, pc, cost, checked, split);
        }
        VectorRegisters& vectors() { return vectors_; }
        bool needs_floating_guard(std::uint32_t mask) const
        {
            return (mask & ~floating_checked_) != 0;
        }
        void floating_guard(Label& failure, unsigned condition,
            std::uint32_t mask)
        {
            // An unconditional check covers later operations until a VMSR
            // invalidates it, including a conditionally executed VMSR.
            mask &= ~floating_checked_;
            if (condition == 14)
                floating_checked_ |= mask;
            code_.LDR(W16, X19, offsetof(CpuThreadState, fpscr));
            code_.MOV(W17, mask);
            code_.AND(W16, W16, W17);
            code_.CBNZ(W16, failure);
        }
        void parallel_saturating(const arm::Instruction& inst)
        {
            // Host SIMD saturation sets FPSR.QC. The existing environment
            // restores host state and merges only IEEE flags, not guest QC/Q/GE.
            floating_.use();
            integer_.parallel_saturating(inst);
        }
        void arithmetic(const arm::FloatingArithmeticOperands& v)
        {
            floating_.use();
            floating_.guest_controls(code_);
            arithmetic_.arithmetic(v);
        }
        void vector_arithmetic(const arm::VectorFloatingArithmeticOperands& v)
        {
            floating_.use();
            floating_.standard_controls(code_);
            SimdEmitter { code_, vectors_ }.floating(v);
            // Retain standard controls until a guest-control consumer needs
            // them. Predicate joins and group backedges revoke that knowledge.
        }
        void vector_conversion(const arm::VectorFloatingConversionOperands& v)
        {
            floating_.use();
            floating_.standard_controls(code_);
            SimdEmitter { code_, vectors_ }.conversion(v);
        }
        void comparison(const arm::FloatingComparisonOperands& v, bool preserve_apsr)
        {
            floating_.use();
            floating_.use_status();
            floating_.guest_controls(code_);
            FloatingEmitter { code_, vectors_ }.comparison(v, preserve_apsr);
        }
        void conversion(const arm::FloatingConversionOperands& v)
        {
            floating_.use();
            floating_.guest_controls(code_);
            FloatingEmitter { code_, vectors_ }.conversion(v);
        }
        void floating_system(const arm::FloatingSystemOperands& v,
            FloatingExceptionProfile profile, bool comparison_flags)
        {
            floating_.use_status();
            if (v.to_core && v.core == 15) {
                if (!comparison_flags)
                    code_.MSR(SystemReg::NZCV, X29);
                return;
            }
            floating_.use();
            floating_.guest_controls(code_);
            if (v.to_core) {
                floating_.synchronize(code_);
                code_.LDR(WReg { static_cast<int>(v.core) }, X19,
                    offsetof(CpuThreadState, fpscr));
            } else {
                code_.MOV(W17, arm::fpscr_write_mask(profile));
                code_.AND(W16, WReg { static_cast<int>(v.core) }, W17);
                code_.STR(W16, X19, offsetof(CpuThreadState, fpscr));
                floating_.resume(code_);
                floating_checked_ = 0;
            }
        }
        AddressRegisters& address_registers() { return address_registers_; }
        IntegerEmitter& integer() { return integer_; }
        class InstructionMemoryExits final : public MemoryExits {
        public:
            InstructionMemoryExits(Emitter& owner, std::uint32_t pc,
                std::uint32_t word, std::uint64_t before,
                std::uint64_t cost, unsigned it, StopReason checked)
                : owner_(owner)
                , pc_(pc)
                , word_(word)
                , it_(it)
                , before_(before)
                , cost_(cost)
                , checked_(checked)
            {
            }
            Label& get(MemoryExits::Kind kind) override
            {
                auto& label = labels_[static_cast<unsigned>(kind)];
                if (!label) {
                    switch (kind) {
                    case MemoryExits::Kind::Checked:
                        label = &owner_.exit(
                            checked_, before_, pc_, word_, 0, false, it_);
                        break;
                    case MemoryExits::Kind::Unsupported:
                        label = &owner_.exit(
                            StopReason::UnsupportedInstruction, before_,
                            pc_, word_, 0, false, it_);
                        break;
                    case MemoryExits::Kind::Branch:
                        label = &owner_.exit(StopReason::None,
                            before_ + cost_, 0, { }, 0, true);
                        break;
                    }
                }
                return *label;
            }

        private:
            Emitter& owner_;
            std::uint32_t pc_, word_;
            unsigned it_;
            std::uint64_t before_, cost_;
            StopReason checked_;
            std::array<Label*, 3> labels_ { };
        };

        void transfer(const arm::Instruction& inst, std::uint32_t pc,
            std::uint32_t word, std::uint64_t before, std::uint64_t cost,
            unsigned before_it)
        {
            InstructionMemoryExits exits { *this, pc, word, before,
                cost, before_it, static_cast<StopReason>(memory_exit) };
            memory_.emit(inst, pc, cost, exits);
        }

        void multiple(const arm::Instruction& inst, std::uint32_t pc,
            std::uint32_t word, std::uint64_t before, std::uint64_t cost,
            unsigned before_it, bool big_endian)
        {
            InstructionMemoryExits exits { *this, pc, word, before,
                cost, before_it, static_cast<StopReason>(multiple_exit) };
            MultipleEmitter { code_, big_endian, memory_.addresses(),
                memory_.label_memory() }
                .emit(inst, pc, cost, exits);
        }

    private:
        WReg outcome_constant(std::uint32_t value, WReg temporary)
        {
            if (value == 0)
                return WZR;
            code_.MOV(temporary, value);
            return temporary;
        }
        void publish_exit(const Exit& out)
        {
            address_registers_.restore(out.address_mask);
            code_.ADD(X16, X24, X16);
            code_.STR(X16, X20, offsetof(NativeOutcome, ticks));
            if (!out.dynamic_pc)
                code_.MOV(W15, out.state_pc);
            code_.STR(W15, X19, 60);
            if (out.dynamic_pc || out.report_pc == out.state_pc)
                code_.STR(W15, X20, offsetof(NativeOutcome, pc));
            else
                code_.STR(outcome_constant(out.report_pc, W16), X20,
                    offsetof(NativeOutcome, pc));
            if (out.reason)
                code_.STR(outcome_constant(
                    static_cast<std::uint32_t>(*out.reason), W16), X20,
                    offsetof(NativeOutcome, reason));
            static_assert(offsetof(NativeOutcome, svc) ==
                offsetof(NativeOutcome, word) + sizeof(std::uint32_t));
            const auto word = outcome_constant(out.word, W16);
            const auto svc = outcome_constant(out.svc, W17);
            code_.STP(word, svc, X20, offsetof(NativeOutcome, word));
            code_.STR(outcome_constant(out.instruction ? 1U : 0U, W16),
                X20, offsetof(NativeOutcome, has_instruction));
            // IT state is deterministic along the emitted path. Publish
            // it at exits instead of adding work to every guest operation.
            if (out.thumb) {
                code_.BFI(W22, WZR, 10, 6);
                code_.BFI(W22, WZR, 25, 2);
                if (out.it != 0) {
                    code_.MOV(W16, arm::with_it_state(0, out.it));
                    code_.ORR(W22, W22, W16);
                }
            }
            code_.B(epilogue_);
        }
        bool accepts_backedge(const Exit& out) const
        {
            return out.backedge &&
                backedge_.accepts(out.reason, out.ticks, out.dynamic_pc,
                    out.it, trace_.maximum_ticks);
        }
        CompiledTrace& trace_;
        VectorCodeGenerator code_;
        VectorRegisters vectors_;
        FloatingEmitter arithmetic_;
        FloatingEnvironment floating_;
        std::uint32_t floating_checked_ = 0;
        IntegerEmitter integer_;
        ExchangePaths exchanges_;
        AddressRegisters address_registers_;
        const AddressRegisterScopes* address_scopes_;
        MemoryEmitter memory_;
        VectorMemoryEmitter::Splits vector_splits_;
        const AddressWindows* windows_;
        const AddressWindows* promotion_windows_;
        bool thumb_;
        bool entry_thumb_;
        bool split_vectors_;
        bool continued_cycle_ = false;
        DynamicBackedge backedge_;
        std::size_t entry_end_ = 0, cycle_end_ = 0, first_cycle_words_ = 0;
        unsigned cycle_growth_ = 0, first_cycle_growth_ = 0;
        unsigned it_ = 0, size_ = 4;
        Label head_, loop_tail_, epilogue_;
        std::pmr::deque<Exit> exits_;
    };
}

static CompiledTrace compile_trace(InstructionSource& source,
    std::span<const InstructionRegion> permitted_regions, std::uint32_t pc,
    bool single_step, std::uint64_t maximum_ticks, bool big_endian, bool thumb,
    unsigned it, CycleExpansion expansion,
    std::optional<RegisterShiftRange> shift_range = {},
    const AddressWindows* windows = nullptr,
    unsigned instruction_limit = maximum_trace_instructions,
    const TracePath& path = TracePath {},
    const AddressSegments* shared_segments = nullptr,
    const AddressWindows* promotion_windows = nullptr,
    CycleFormation* formation = nullptr)
{
    const CodeRegions regions = permitted_regions.empty()
        ? CodeRegions { source.instruction_region(pc) } : CodeRegions { permitted_regions };
    if (!regions.containing(pc))
        throw std::invalid_argument("invalid instruction region");
    if (path)
        instruction_limit = std::min(instruction_limit, path.steps());
    const auto maximum_instructions = path ? TracePath::maximum_steps
                                          : maximum_trace_instructions;
    // Scratch containers stay in this call. Returned machine code keeps its
    // ordinary allocator and cannot retain a pointer into this buffer.
    alignas(std::max_align_t) std::array<std::byte, 12U * 1024U> scratch;
    std::pmr::monotonic_buffer_resource temporary {
        scratch.data(), scratch.size(), std::pmr::new_delete_resource() };
    InstructionWindow window(source, regions, thumb, &temporary, !single_step);
    CompiledTrace out;
    auto first = window.take(pc, it, true);
    // Standalone unconditional stops share portable retirement and need no
    // executable allocation. Conditional or combined traces still use code.
    if (first && first->word && first->instruction.condition == 14) {
        if (const auto stop = arm::ArchitecturalStop::from(first->instruction)) {
            const auto cost = window.timing(*first);
            if (cost != 0 && cost <= maximum_ticks) {
                out.stop = stop;
                out.maximum_ticks = cost;
                out.instructions = 1;
                out.ends_with_stop = true;
                out.first_instruction = first->word;
                return out;
            }
        }
    }
    // Code-free stops above need no lookahead. Ordinary traces also own
    // standard SIMD controls when every emitted path permits it; reuse each
    // inspected decode and timing during emission rather than fetching twice.
    std::size_t reservation_instructions = 1;
    bool cache_reads = false;
    std::optional<AddressSegments> local_segments;
    const auto* segments = shared_segments;
    std::optional<FloatingRegisterPlan> floating;
    if (!single_step) {
        window.repeat_cycle();
        if (!path) {
            instruction_limit = window.entry_prefix_limit(pc, it,
                std::min(maximum_instructions, instruction_limit), maximum_ticks);
            window.repeat_cycle();
        }
        cache_reads = !path && expansion == CycleExpansion::Hot &&
            window.single_dependent_read_cycle(
                pc, it, maximum_trace_instructions, maximum_ticks);
        floating.emplace(window.floating_registers(pc, it,
            std::min(maximum_instructions, instruction_limit), maximum_ticks,
            expansion == CycleExpansion::Hot, path));
        reservation_instructions = path ? path.steps() : window.cached_instructions();
        if (!path)
            reservation_instructions *= CycleTier::natural_copies(expansion);
        if (path && expansion == CycleExpansion::Hot && !segments) {
            window.repeat_cycle();
            local_segments.emplace(window.address_segments(
                std::min(maximum_instructions, instruction_limit), maximum_ticks, path));
            segments = &*local_segments;
        }
        window.mode(thumb);
        window.repeat_cycle();
        first = window.take(pc, it, true);
    }
    // Source capabilities and PC-write policy are fixed throughout a Run.
    const bool has_data_memory = source.data_memory() != nullptr;
    const auto alu_profile = source.alu_pc_write_profile();
    const bool mixed_timing = source.supports_mixed_instruction_timing();
    // Reuse paid lookahead for a bounded initial allocation. Larger traces
    // keep ordinary vector growth; standalone stops above allocate no code.
    const auto estimated_instructions = std::min<std::uint64_t>(
        { maximum_instructions, maximum_ticks, reservation_instructions });
    out.words.reserve(std::max<std::size_t>(256, 128 + 32 * estimated_instructions));
    // Larger read fallbacks are earned by the existing hot-cycle tier, so
    // short cold traces retain their compact code and translation cost.
    Emitter emit(out, big_endian, thumb, pc, it, single_step, &temporary,
        expansion == CycleExpansion::Hot, cache_reads, shift_range, windows,
        floating ? &*floating : nullptr, segments, promotion_windows,
        !single_step && expansion == CycleExpansion::Hot);
    emit.prologue();
    const auto start = pc;
    const auto start_it = it;
    const auto start_thumb = thumb;
    unsigned cycles = 0, cycle_length = 0, natural_copies = 0;
    unsigned original_natural_copies = 0;
    bool comparison_flags_live = false;
    const auto limit = single_step ? 1U
        : std::min(maximum_instructions, instruction_limit);
    for (unsigned n = 0; n < limit; ++n) {
        emit.position(n);
        const bool comparison_flags = std::exchange(comparison_flags_live, false);
        if (path && path[n] != TraceLocation { pc, thumb, it })
            throw std::invalid_argument("instruction path position mismatch");
        const auto region = regions.containing(pc);
        if (!region)
            break;
        window.mode(thumb);
        emit.mode(thumb);
        const bool alu_interworks = arm::alu_interworks(thumb, alu_profile);
        emit.location(it, thumb ? 2U : 4U);
        auto decoded = n == 0 ? std::move(first) : window.take(pc, it, false);
        if (!decoded)
            break;
        const auto word = decoded->word;
        auto inst = decoded->instruction;
        emit.observe_instruction(inst);
        out.path_candidate |= (inst.kind == arm::InstructionKind::Branch && inst.exchange) ||
            (inst.kind == arm::InstructionKind::BranchExchange && inst.link);
        if (n == 0)
            out.first_instruction = word;
        if (!word) {
            emit.code().B(
                emit.exit(StopReason::FetchFault, out.maximum_ticks, pc));
            break;
        }
        if (n != 0 && std::uint64_t { pc } + inst.size > region->end)
            break;
        const bool straddles = std::uint64_t { pc } + inst.size > region->end;
        if (straddles)
            emit.disable_backedges();
        emit.location(it, inst.size);
        const auto before = out.maximum_ticks;
        const bool unsupported =
            inst.kind == arm::InstructionKind::Unsupported ||
            ((inst.kind == arm::InstructionKind::TableBranch ||
                 inst.kind == arm::InstructionKind::Transfer ||
                 inst.kind == arm::InstructionKind::DualTransfer ||
                 inst.kind == arm::InstructionKind::ExclusiveTransfer ||
                 inst.kind == arm::InstructionKind::Swap ||
                 inst.kind == arm::InstructionKind::MultipleTransfer ||
                 inst.kind == arm::InstructionKind::VectorTransfer) &&
                !has_data_memory);
        if (inst.condition == 15 || (unsupported && inst.condition == 14)) {
            emit.code().B(emit.exit(
                StopReason::UnsupportedInstruction, before, pc, word));
            break;
        }
        if (unsupported)
            emit.code().B(static_cast<Cond>(inst.condition),
                emit.exit(
                    StopReason::UnsupportedInstruction, before, pc, word));
        const auto next_it = thumb ? (inst.kind == arm::InstructionKind::IfThen
                                             ? inst.immediate
                                             : arm::advance_it(it))
                                   : 0U;
        const auto edge = path ? path.edge(n, inst, next_it,
            DynamicBackedge::ends_trace(inst)) : std::nullopt;
        if (path && !edge)
            throw std::invalid_argument("instruction path successor mismatch");
        const auto floating_mask = inst.kind == arm::InstructionKind::FloatingImmediate
            ? arm::floating_vector_controls
            : inst.kind == arm::InstructionKind::FloatingComparison
            ? arm::floating_comparison_controls
            : inst.kind == arm::InstructionKind::FloatingConversion
            ? arm::floating_exception_enables
            : inst.kind == arm::InstructionKind::FloatingArithmetic
                ? arm::floating_arithmetic_controls(
                      std::get<arm::FloatingArithmeticOperands>(inst.vector).operation)
                : 0U;
        if (floating_mask != 0 && emit.needs_floating_guard(floating_mask)) {
            Label skipped = emit.label();
            emit.conditional_skip(inst.condition, skipped);
            emit.floating_guard(emit.exit(StopReason::UnsupportedInstruction,
                before, pc, word), inst.condition, floating_mask);
            if (inst.condition != 14)
                emit.code().l(skipped);
        }
        const bool writes_pc = arm::alu_writes_pc(inst);
        const auto cost = window.timing(*decoded);
        const bool valid_timing = cost != 0 && cost <= maximum_ticks - before;
        const auto indirect_successor = path && n + 1U < path.steps() &&
            edge == TracePath::Edge::Dynamic &&
            inst.kind == arm::InstructionKind::BranchExchange
            ? std::optional { path[n + 1U] } : std::nullopt;
        Label exchange_failed = emit.label();
        const bool fast_indirect =
            (inst.kind == arm::InstructionKind::BranchExchange || writes_pc) &&
            expansion == CycleExpansion::Hot &&
            edge != TracePath::Edge::NotTaken &&
            (!indirect_successor || mixed_timing) &&
            valid_timing && emit.fast_indirect(inst, pc, *word, before,
                before + cost, next_it,
                inst.kind == arm::InstructionKind::BranchExchange || alu_interworks,
                indirect_successor);
        if (inst.kind == arm::InstructionKind::BranchExchange &&
            !fast_indirect) {
            emit.conditional_skip(inst.condition, exchange_failed);
            emit.exchange_target(inst, pc, *word, before);
        }
        if (writes_pc && !fast_indirect) {
            Label skipped = emit.label();
            emit.conditional_skip(inst.condition, skipped);
            emit.alu_target(inst, pc, *word, before, alu_interworks);
            if (inst.condition != 14)
                emit.code().l(skipped);
        }
        if (!valid_timing) {
            if (inst.kind == arm::InstructionKind::BranchExchange &&
                inst.condition != 14)
                emit.code().l(exchange_failed);
            emit.code().B(
                emit.exit(StopReason::InvalidTiming, before, pc, word));
            break;
        }
        if (!unsupported &&
            (inst.kind == arm::InstructionKind::TableBranch ||
                inst.kind == arm::InstructionKind::Transfer ||
                inst.kind == arm::InstructionKind::DualTransfer ||
                inst.kind == arm::InstructionKind::MultipleTransfer ||
                inst.kind == arm::InstructionKind::VectorTransfer))
            out.accesses_memory = true;
        out.maximum_ticks += cost;
        ++out.instructions;
        if (inst.kind == arm::InstructionKind::Breakpoint) {
            out.ends_with_stop = inst.condition == 14;
            emit.code().B(emit.exit(StopReason::Breakpoint, out.maximum_ticks,
                pc, word, 0, false, it));
            break;
        }
        emit.retired(next_it);
        const auto next_pc = pc + inst.size;
        const bool closes_natural_cycle = next_pc == start && thumb == start_thumb &&
            next_it == start_it && cycles + 1U >=
                (natural_copies != 0 ? natural_copies :
                    std::min(CycleTier::natural_copies(expansion),
                        limit / (cycle_length == 0 ? n + 1U : cycle_length)));
        // Short budgets and SingleStep use precise one-instruction entries.
        // A normal entry has no poll inside a proven register-only segment.
        // A cycle's final linear instruction also publishes its flags. Its
        // next producer belongs to a later group and may never execute.
        auto logical_flags = LogicalFlagOutput::All;
        if (!single_step && !straddles && !closes_natural_cycle &&
            inst.set_flags) {
            if (window.flags_dead(inst, next_pc, next_it, limit - n - 1U,
                    maximum_ticks - out.maximum_ticks))
                inst.set_flags = false;
            else if (inst.kind == arm::InstructionKind::DataProcessing &&
                (inst.opcode == 0 || inst.opcode == 1 || inst.opcode == 8 ||
                    inst.opcode == 9 || inst.opcode >= 12) &&
                window.flags_dead(0xdU, next_pc, next_it, limit - n - 1U,
                    maximum_ticks - out.maximum_ticks, 0))
                logical_flags = LogicalFlagOutput::CarryOnly;
        }
        const bool preserve_integer_nzcv = single_step || straddles ||
            closes_natural_cycle ||
            !IntegerEmitter::clobbers_internal_flags(inst) ||
            !window.flags_dead(0xfU, next_pc, next_it, limit - n - 1U,
                maximum_ticks - out.maximum_ticks, 0);
        bool dynamic_end = false;
        if (inst.kind == arm::InstructionKind::BranchExchange) {
            if (!fast_indirect) {
                emit.exchange(inst, pc, out.maximum_ticks);
                if (inst.condition != 14)
                    emit.code().l(exchange_failed);
            }
            if (fast_indirect && indirect_successor) {
                pc = indirect_successor->pc;
                thumb = indirect_successor->thumb;
                emit.mode(thumb);
            } else {
                pc = next_pc;
                dynamic_end = edge != TracePath::Edge::NotTaken;
            }
        } else if (inst.kind == arm::InstructionKind::Branch) {
            const auto target = ((pc + inst.pc_offset) &
                (inst.align_pc ? ~3U : ~0U)) + inst.immediate;
            if (edge == TracePath::Edge::NotTaken) {
                if (inst.link || inst.exchange) {
                    Label skipped = emit.label();
                    emit.conditional_skip(inst.condition, skipped);
                    if (inst.link)
                        emit.code().MOV(W14, next_pc | (thumb ? 1U : 0U));
                    if (inst.exchange) {
                        emit.code().EOR(W22, W22, 0x20U);
                        emit.code().BFI(W22, WZR, 10, 6);
                        emit.code().BFI(W22, WZR, 25, 2);
                    }
                    emit.mode(inst.exchange ? !thumb : thumb);
                    emit.code().B(emit.exit(StopReason::None,
                        out.maximum_ticks, target, {}, 0, false, next_it));
                    emit.mode(thumb);
                    emit.code().l(skipped);
                } else
                    emit.code().B(static_cast<Cond>(inst.condition),
                        emit.exit(StopReason::None, out.maximum_ticks, target));
                pc = next_pc;
            } else {
                if (inst.condition != 14)
                    emit.conditional_skip(inst.condition,
                        emit.exit(StopReason::None, out.maximum_ticks, next_pc));
                if (inst.link)
                    emit.code().MOV(W14, next_pc | (thumb ? 1U : 0U));
                pc = target;
                if (inst.exchange) {
                    emit.code().EOR(W22, W22, 0x20U);
                    if (!single_step && mixed_timing && next_it == 0 && regions.containing(pc)) {
                        emit.code().BFI(W22, WZR, 10, 6);
                        emit.code().BFI(W22, WZR, 25, 2);
                        thumb = !thumb;
                        emit.mode(thumb);
                    } else {
                        emit.code().B(
                            emit.exit(StopReason::None, out.maximum_ticks, pc));
                        break;
                    }
                }
            }
        } else if (inst.kind == arm::InstructionKind::CompareBranch) {
            const auto target = pc + inst.pc_offset + inst.immediate;
            const bool not_taken = edge == TracePath::Edge::NotTaken;
            auto& mismatch = emit.exit(StopReason::None, out.maximum_ticks,
                not_taken ? target : next_pc);
            if ((inst.opcode == 0) != not_taken)
                emit.code().CBNZ(WReg { static_cast<int>(inst.rn) }, mismatch);
            else
                emit.code().CBZ(WReg { static_cast<int>(inst.rn) }, mismatch);
            pc = not_taken ? next_pc : target;
        } else if (inst.kind == arm::InstructionKind::Svc) {
            if (inst.condition == 14) {
                out.ends_with_stop = true;
                emit.code().B(emit.exit(StopReason::Svc, out.maximum_ticks, pc,
                    word, inst.immediate));
                break;
            }
            emit.code().B(static_cast<Cond>(inst.condition),
                emit.exit(StopReason::Svc, out.maximum_ticks, pc, word,
                    inst.immediate));
            pc = next_pc;
        } else {
            Label skip = emit.label();
            if (!unsupported) {
                if (!fast_indirect)
                    emit.conditional_skip(inst.condition, skip);
                switch (inst.kind) {
                case arm::InstructionKind::FloatingSystem:
                    emit.floating_system(
                        std::get<arm::FloatingSystemOperands>(inst.vector),
                        source.floating_exception_profile(),
                        comparison_flags && inst.condition == 14);
                    break;
                case arm::InstructionKind::ClearExclusive:
                case arm::InstructionKind::Swap:
                case arm::InstructionKind::ExclusiveTransfer:
                    ExclusiveEmitter { emit.code() }.emit(inst, cost,
                        emit.exit(static_cast<StopReason>(exclusive_exit),
                            before, pc, word, 0, false, it));
                    break;
                case arm::InstructionKind::SystemControl:
                    SystemEmitter { emit.code() }.emit(inst);
                    if (arm::program_status_writes_endianness(inst))
                        emit.code().B(emit.exit(StopReason::None,
                            out.maximum_ticks, next_pc, { }, 0, false,
                            next_it, false));
                    if (inst.system ==
                        arm::SystemOperation::InstructionSynchronizationBarrier)
                        emit.code().B(emit.exit(StopReason::None,
                            out.maximum_ticks, next_pc));
                    break;
                case arm::InstructionKind::VectorTransfer:
                    emit.vector_transfer(
                        inst, pc, *word, before, cost, it, big_endian);
                    break;
                case arm::InstructionKind::Multiply:
                    emit.integer().multiply(inst, preserve_integer_nzcv);
                    break;
                case arm::InstructionKind::MultipleTransfer:
                    emit.multiple(
                        inst, pc, *word, before, cost, it, big_endian);
                    break;
                case arm::InstructionKind::TableBranch:
                case arm::InstructionKind::Transfer:
                case arm::InstructionKind::DualTransfer:
                    emit.transfer(inst, pc, *word, before, cost, it);
                    break;
                case arm::InstructionKind::WideImmediate:
                    emit.integer().wide_immediate(inst);
                    break;
                case arm::InstructionKind::PackHalfword:
                    emit.integer().pack_halfword(inst);
                    break;
                case arm::InstructionKind::ParallelArithmetic:
                    emit.integer().parallel_arithmetic(inst);
                    break;
                case arm::InstructionKind::SaturatingArithmetic:
                    emit.integer().saturating_arithmetic(inst, preserve_integer_nzcv);
                    break;
                case arm::InstructionKind::ParallelSaturating:
                    emit.parallel_saturating(inst);
                    break;
                case arm::InstructionKind::IntegerTransform:
                    emit.integer().transform(inst);
                    break;
                case arm::InstructionKind::IntegerDivide:
                    emit.integer().divide(inst);
                    break;
                case arm::InstructionKind::FloatingArithmetic:
                    emit.arithmetic(
                        std::get<arm::FloatingArithmeticOperands>(inst.vector));
                    break;
                case arm::InstructionKind::FloatingImmediate:
                    FloatingEmitter { emit.code(), emit.vectors() }.immediate(
                        std::get<arm::FloatingImmediateOperands>(inst.vector), inst.condition == 14);
                    break;
                case arm::InstructionKind::FloatingComparison: {
                    const bool preserve_apsr = single_step || straddles ||
                        closes_natural_cycle ||
                        !window.flags_dead(0xfU, next_pc, next_it,
                            limit - n - 1U, maximum_ticks - out.maximum_ticks,
                            arm::floating_comparison_controls);
                    emit.comparison(
                        std::get<arm::FloatingComparisonOperands>(inst.vector),
                        preserve_apsr);
                    // Only an adjacent unconditional VMRS can inherit these
                    // hardware flags. Other instructions revoke the shortcut.
                    comparison_flags_live = !preserve_apsr && inst.condition == 14;
                    break;
                }
                case arm::InstructionKind::FloatingConversion:
                    emit.conversion(
                        std::get<arm::FloatingConversionOperands>(inst.vector));
                    break;
                case arm::InstructionKind::VectorCoreMove:
                    SimdEmitter { emit.code(), emit.vectors() }.core_move(
                        std::get<arm::VectorCoreMoveOperands>(inst.vector));
                    break;
                case arm::InstructionKind::VectorDuplicate:
                    SimdEmitter { emit.code(), emit.vectors() }.duplicate(
                        std::get<arm::VectorDuplicateOperands>(inst.vector));
                    break;
                case arm::InstructionKind::VectorImmediate:
                    SimdEmitter { emit.code(), emit.vectors() }.immediate(
                        std::get<arm::VectorImmediateOperands>(inst.vector));
                    break;
                case arm::InstructionKind::VectorFloatingConversion:
                    emit.vector_conversion(
                        std::get<arm::VectorFloatingConversionOperands>(inst.vector));
                    break;
                case arm::InstructionKind::VectorFloatingArithmetic:
                    emit.vector_arithmetic(
                        std::get<arm::VectorFloatingArithmeticOperands>(inst.vector));
                    break;
                case arm::InstructionKind::VectorIntegerArithmetic:
                    SimdEmitter { emit.code(), emit.vectors() }.integer(
                        std::get<arm::VectorIntegerOperands>(inst.vector));
                    break;
                case arm::InstructionKind::VectorBitwise:
                    SimdEmitter { emit.code(), emit.vectors() }.bitwise(
                        std::get<arm::VectorBitwiseOperands>(inst.vector));
                    break;
                case arm::InstructionKind::VectorExtract:
                    SimdEmitter { emit.code(), emit.vectors() }.extract(
                        std::get<arm::VectorExtractOperands>(inst.vector));
                    break;
                case arm::InstructionKind::VectorShiftImmediate:
                    SimdEmitter { emit.code(), emit.vectors() }.shift(
                        std::get<arm::VectorShiftImmediateOperands>(inst.vector));
                    break;
                case arm::InstructionKind::VectorReverse:
                    SimdEmitter { emit.code(), emit.vectors() }.reverse(
                        std::get<arm::VectorReverseOperands>(inst.vector));
                    break;
                case arm::InstructionKind::DataProcessing:
                    if (writes_pc) {
                        if (!fast_indirect)
                            emit.alu_branch(
                                inst, pc, out.maximum_ticks, alu_interworks);
                    } else if (!emit.address_registers().update(inst))
                        emit.integer().alu(inst, pc, logical_flags);
                    break;
                default:
                    break;
                }
                if (inst.condition != 14 && !fast_indirect)
                    emit.code().l(skip);
            }
            pc = next_pc;
            if (DynamicBackedge::ends_trace(inst) && edge != TracePath::Edge::NotTaken) {
                dynamic_end = true;
            }
            if ((inst.kind == arm::InstructionKind::ExclusiveTransfer ||
                 inst.kind == arm::InstructionKind::Swap ||
                 inst.kind == arm::InstructionKind::ClearExclusive) && inst.condition == 14)
                break;
            // ISB ends the instruction view even when conditional. A false
            // condition follows the normal retirement path without a barrier.
            if (inst.kind == arm::InstructionKind::SystemControl &&
                inst.system ==
                    arm::SystemOperation::InstructionSynchronizationBarrier)
                break;
        }
        emit.invalidate_written_registers(inst);
        it = next_it;
        if (straddles)
            break;
        if (dynamic_end) {
            if (!single_step && expansion == CycleExpansion::Hot) {
                if (cycle_length == 0)
                    cycle_length = n + 1;
                // An invariant target is checked once per group, so copies
                // have the same code cost as a natural branch cycle.
                const auto maximum_copies = fast_indirect && emit.invariant_indirect()
                    ? CycleTier::maximum_copies : CycleTier::guarded_copies;
                const auto copies =
                    std::min(maximum_copies, limit / cycle_length);
                if (++cycles < copies &&
                    (fast_indirect || emit.continue_cycle(pc))) {
                    window.repeat_cycle();
                    pc = start;
                    it = start_it;
                    thumb = start_thumb;
                    continue;
                }
            }
            if (fast_indirect)
                out.closed = true;
            break;
        }
        if (!single_step && pc == start && it == start_it && thumb == start_thumb) {
            ++cycles;
            if (cycle_length == 0) {
                cycle_length = n + 1;
                original_natural_copies = std::min(
                    CycleTier::natural_copies(expansion), limit / cycle_length);
                natural_copies = windows ? original_natural_copies
                    : emit.expansion_copies(original_natural_copies);
            } else if (cycles == 2 && !windows)
                natural_copies = emit.expansion_copies(original_natural_copies);
            const auto copies =
                std::min(natural_copies, limit / cycle_length);
            if (cycles == 2 && formation)
                if (auto completed = formation->try_complete(
                        out, cycle_length, copies, maximum_ticks)) {
                    // No code has been published. Unbound local fixups own
                    // only offsets, so the unused prefix can be discarded.
                    out = std::move(*completed);
                    return out;
                }
            if (cycles >= copies) {
                out.closed = true;
                break;
            }
            window.repeat_cycle();
        }
    }
    emit.finish(pc, expansion);
    return out;
}
static CompiledTrace compile_hot(InstructionSource& source,
    std::span<const InstructionRegion> permitted_regions, std::uint32_t pc,
    std::uint64_t maximum_ticks, bool big_endian, bool thumb, unsigned it,
    const TracePath& path = TracePath {})
{
    const auto limit = path ? path.steps() : maximum_trace_instructions;
    const CodeRegions regions = permitted_regions.empty()
        ? CodeRegions { source.instruction_region(pc) } : CodeRegions { permitted_regions };
    if (!regions.containing(pc))
        return compile_trace(source, permitted_regions, pc, false, maximum_ticks, big_endian,
            thumb, it, CycleExpansion::Hot, {}, nullptr, limit, path);
    alignas(std::max_align_t) std::array<std::byte, 12U * 1024U> scratch;
    std::pmr::monotonic_buffer_resource temporary {
        scratch.data(), scratch.size(), std::pmr::new_delete_resource() };
    InstructionWindow window(source, regions, thumb, &temporary, true);
    auto count = path ? std::optional<InvariantShiftCount> {}
                      : window.invariant_shift_count(
                            pc, it, limit, maximum_ticks);
    if (!count) {
        window.repeat_cycle();
        auto windows = window.address_windows(pc, it,
            limit, maximum_ticks, path);
        if (!windows.empty()) {
            // Both guarded bodies inspect the same recorded path. Keep its
            // immutable local bounds in this compilation's temporary arena.
            std::optional<AddressSegments> segments;
            if (path) {
                window.repeat_cycle();
                segments.emplace(window.address_segments(limit, maximum_ticks, path));
            }
            const auto lower = [&](const AddressWindows* selected, unsigned instructions,
                                   const AddressWindows* promotion) {
                const auto* shared = segments && (!selected || instructions == limit)
                    ? &*segments : nullptr;
                return compile_trace(source, permitted_regions, pc, false, maximum_ticks,
                    big_endian, thumb, it, CycleExpansion::Hot, {}, selected,
                    instructions, path, shared, promotion);
            };
            WindowCompilation builder { windows, path, lower };
            auto slow = compile_trace(source, permitted_regions, pc, false, maximum_ticks,
                big_endian, thumb, it, CycleExpansion::Hot, {}, nullptr,
                limit, path, segments ? &*segments : nullptr, nullptr,
                !path && windows.advances() ? &builder : nullptr);
            return builder.select(std::move(slow));
        }
    }
    if (count && count->carry_kinds != 0) {
        std::array<CompiledTrace, 4> variants;
        const auto variant = [&](ShiftCountRange range) {
            return compile_trace(source, permitted_regions, pc, false, maximum_ticks,
                big_endian, thumb, it, CycleExpansion::Hot,
                RegisterShiftRange { count->reg, range, count->carry_kinds });
        };
        variants[0] = variant(ShiftCountRange::Zero);
        variants[1] = variant(ShiftCountRange::Small);
        // ROR has one nonzero-count rule. ASR and ROR also treat all counts
        // at least one word alike. Inspect every use of the selected count,
        // including shifts whose flags are dead, before reusing a body.
        variants[2] = count->kinds == (1U << static_cast<unsigned>(arm::ShiftKind::Ror))
            ? variants[1] : variant(ShiftCountRange::Word);
        variants[3] = (count->kinds & 3U) == 0
            ? variants[2] : variant(ShiftCountRange::Large);
        if (auto selected = GuardedShiftTrace::select(count->reg, std::move(variants)))
            return std::move(*selected);
        // Keep the existing compact value-only specialization if a refined
        // publication cannot fit its bounded code allowance.
        window.repeat_cycle();
        count = window.invariant_shift_count(
            pc, it, limit, maximum_ticks, false);
    }
    if (count) {
        auto below = compile_trace(source, permitted_regions, pc, false, maximum_ticks, big_endian,
            thumb, it, CycleExpansion::Hot,
            RegisterShiftRange { count->reg, ShiftCountRange::BelowWord });
        auto above = compile_trace(source, permitted_regions, pc, false, maximum_ticks, big_endian,
            thumb, it, CycleExpansion::Hot,
            RegisterShiftRange { count->reg, ShiftCountRange::AtLeastWord });
        if (auto selected = GuardedShiftTrace::select(count->reg, std::move(below), std::move(above)))
            return std::move(*selected);
    }
    return compile_trace(source, permitted_regions, pc, false, maximum_ticks, big_endian,
        thumb, it, CycleExpansion::Hot, {}, nullptr, limit, path);
}
CompiledTrace compile(InstructionSource& source, std::uint32_t pc,
    bool single_step, std::uint64_t maximum_ticks, bool big_endian, bool thumb,
    unsigned it, CycleExpansion expansion,
    std::span<const InstructionRegion> permitted_regions,
    std::span<const TraceLocation> locations)
{
    const TracePath path { locations };
    if (path && path[0] != TraceLocation { pc, thumb, it })
        throw std::invalid_argument("instruction path entry mismatch");
    if (path && !single_step && expansion == CycleExpansion::Hot)
        return compile_hot(source, permitted_regions, pc, maximum_ticks, big_endian, thumb, it, path);
    if (path)
        return compile_trace(source, permitted_regions, pc, single_step, maximum_ticks,
            big_endian, thumb, it, expansion, {}, nullptr, path.steps(), path);
    if (!single_step && expansion == CycleExpansion::Hot)
        return compile_hot(source, permitted_regions, pc, maximum_ticks, big_endian, thumb, it);
    return compile_trace(source, permitted_regions, pc, single_step, maximum_ticks, big_endian,
        thumb, it, expansion);
}
}
