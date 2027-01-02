// SPDX-License-Identifier: GPL-3.0-or-later
#include "arm_interpreter/interpreter.hpp"
#include "execution/cooperation.hpp"

#include <cassert>

using namespace ilemu;
using namespace ilemu::execution;

namespace {
struct Lease final : InstructionLease {
    std::optional<LeasedCodeView> cached_continuation(
        std::uint32_t) noexcept override
    {
        return LeasedCodeView { { }, { }, { 0, 4096 }, true };
    }
};

struct Source final : InstructionSource {
    std::array<std::uint16_t, 2048> code { };
    std::shared_ptr<const CodeIdentity> key = std::make_shared<CodeIdentity>();
    ArmInstructionProfile architecture = ArmInstructionProfile::Armv6T2;
    VfpInstructionProfile vfp = VfpInstructionProfile::Vfpv3;
    AdvancedSimdProfile simd = AdvancedSimdProfile::Neon;
    mutable unsigned queries = 0;
    unsigned leases = 0;
    StopRequests* cancel = nullptr;
    GuestCooperationSignal* signal = nullptr;

    std::shared_ptr<const CodeIdentity>
    instruction_model_identity() const noexcept override
    {
        return key;
    }
    ArmInstructionProfile arm_instruction_profile() const noexcept override
    {
        ++queries;
        return architecture;
    }
    VfpInstructionProfile vfp_instruction_profile() const noexcept override
    {
        return vfp;
    }
    AdvancedSimdProfile advanced_simd_profile() const noexcept override
    {
        return simd;
    }
    std::unique_ptr<InstructionLease> acquire_code_lease() override
    {
        ++leases;
        return std::make_unique<Lease>();
    }
    std::optional<std::uint16_t> fetch16(std::uint32_t pc) override
    {
        if (pc / 2 >= code.size())
            return { };
        return code[pc / 2];
    }
    std::optional<std::uint32_t> fetch32(std::uint32_t pc) override
    {
        if (cancel)
            cancel->request(StopReason::Cancelled);
        if (signal)
            signal->notify();
        return code.at(pc / 2) | (std::uint32_t { code.at(pc / 2 + 1) } << 16);
    }
    std::uint64_t ticks_for_instruction(
        std::uint32_t, std::uint32_t) const override
    {
        assert(false && "page assists must not query timing");
        return 0;
    }
};
}

int main()
{
    ArmInterpreter interpreter;
    CpuThreadState state;
    Source source;
    StopRequests stops;
    using Clock = std::chrono::steady_clock;
    const auto run = [&](unsigned end, unsigned cpsr = 0x10U,
                         unsigned pc = 0U) {
        state.registers[15] = pc;
        state.cpsr = cpsr;
        return interpreter.run_page(
            state, source, { 0, end }, Clock::time_point::max(), stops);
    };

    source.code = { 0x0001, 0xe280, 0xfffd, 0xeaff }; // add r0, #1 / b 0
    const auto loop = run(4096);
    assert(loop.reason == StopReason::None &&
           loop.low_address_assisted_instructions == 128);
    assert(loop.ticks_consumed == 0 && source.leases == 4 &&
           state.registers[0] == 64);
    source.code[0] = 2;
    assert(run(4).pc == 4 && state.registers[0] == 66);
    assert(source.queries == 1);

    source.code = { 0x2000, 0xbf08, 0x2107 }; // movs r0,#0 / it eq / movs r1,#7
    assert(run(6, 0x30).pc == 6 && state.registers[1] == 7);
    assert((state.cpsr & 0x40000000U) != 0); // MOV in IT preserves Z
    source.code[0] = 0x2001;
    state.registers[1] = 9;
    assert(run(6, 0x30).pc == 6 && state.registers[1] == 9);
    assert(run(6, 0x30, 4).pc == 6 &&
           state.registers[1] == 7); // same PC outside IT

    source.code = { 0xf241, 0x2234 }; // movw r2,#0x1234
    assert(run(4, 0x30).pc == 4 && state.registers[2] == 0x1234);
    source.code[1] = 0x2256;
    assert(run(4, 0x30).pc == 4 && state.registers[2] == 0x1256);
    source.architecture = ArmInstructionProfile::Armv6K;
    source.key = std::make_shared<CodeIdentity>();
    assert(run(4, 0x30).reason == StopReason::UnsupportedInstruction);
    assert(source.queries == 2);
    source.code = { 0xf000, 0xf800 }; // ARMv6 paired BL
    assert(run(4, 0x30).pc == 4 && state.registers[14] == 5 && (state.cpsr & 32));
    source.code[1] = 0xe800; // paired BLX
    assert(run(4, 0x30).pc == 4 && state.registers[14] == 5 && !(state.cpsr & 32));
    source.code = { 0xbf08 };
    assert(run(2, 0x30).reason == StopReason::UnsupportedInstruction);
    source.code = { 0xf241, 0x2256 };
    source.key.reset();
    source.architecture = ArmInstructionProfile::Armv6T2;
    assert(run(4, 0x30).pc == 4);
    source.architecture = ArmInstructionProfile::Armv6K;
    assert(run(4, 0x30).reason == StopReason::UnsupportedInstruction);

    source.architecture = ArmInstructionProfile::Armv6T2;
    source.code = { 0x0a00, 0xeeb7 }; // vmov.f32 s0, #1.0
    assert(run(4).pc == 4 && state.extension_registers[0] == 0x3f800000);
    state.fpscr = 1U << 16; // Vector length is checked even on a decode hit.
    assert(run(4).reason == StopReason::UnsupportedInstruction);
    state.fpscr = 0;
    source.vfp = VfpInstructionProfile::Vfpv2;
    assert(run(4).reason == StopReason::UnsupportedInstruction);
    source.code = { 0x0802, 0xf221 }; // vadd.i32 d0, d1, d2
    state.extension_registers[2] = 12;
    state.extension_registers[4] = 30;
    assert(run(4).pc == 4 && state.extension_registers[0] == 42);
    source.simd = AdvancedSimdProfile::None;
    assert(run(4).reason == StopReason::UnsupportedInstruction);
    source.code = { 0x002a, 0xef00 };
    const auto svc = run(4);
    assert(svc.reason == StopReason::Svc && svc.svc == 42 &&
           svc.low_address_assisted_instructions == 1 &&
           svc.ticks_consumed == 0);

    source.code = { 0x0001, 0xe280, 0xfffd, 0xeaff };
    state.registers[15] = 0;
    assert(interpreter
               .run_page(
                   state, source, { 0, 4096 }, Clock::time_point::min(), stops)
               .reason == StopReason::HostDeadline);
    interpreter.request_stop(StopReason::GuestPreemption);
    assert(run(4096).reason == StopReason::GuestPreemption &&
           state.registers[15] == 0);
    source.cancel = &stops;
    const auto cancelled = run(4096);
    assert(cancelled.reason == StopReason::Cancelled &&
           cancelled.low_address_assisted_instructions == 1);
    source.cancel = nullptr;
    GuestCooperationSignal signal;
    GuestCooperationScope scope(&signal, signal.generation());
    source.signal = &signal;
    const auto yield = run(4096);
    assert(yield.reason == StopReason::HostDeadline &&
           yield.low_address_assisted_instructions == 1);
    assert(run(4096).low_address_assisted_instructions == 0);
}
