/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
namespace ilemu::execution {
// ARMv6K adds ARM-state hints without the ARMv6T2 instruction extensions.
// Keep existing profile values stable in native code cache keys.
enum class ArmInstructionProfile { Armv6, Armv6T2, Armv6K };
constexpr bool has_armv6t2_extensions(ArmInstructionProfile profile) noexcept
{
    return profile == ArmInstructionProfile::Armv6T2;
}
// Optional ARMv7-A integer division capability, independent of Thumb-2.
// Application-profile division by zero returns zero without trapping.
enum class IntegerDivideProfile { None, ThumbOnly, ArmAndThumb };
// ARM-state ALU writes preserve the ISA through ARMv6; ARMv7 interworks.
// Thumb ALU writes always preserve the ISA, independently of this policy.
enum class AluPcWriteProfile { Branch, Interworking };
// VFPv2 and VFPv3-D16 expose D0..D15; full VFPv3 exposes D0..D31.
// Both banks contain the same thirty-two single-precision S registers.
enum class VfpRegisterProfile { D16, D32 };
// Instruction revisions are independent of the D16/D32 register bank.
// VFPv3 and later add scalar floating-point immediate moves.
enum class VfpInstructionProfile { Vfpv2, Vfpv3 };
// VFPv3/v4 exception enables are RAZ/WI. VFPv2 and the U variants
// expose trap controls independently of the size of the register bank.
enum class FloatingExceptionProfile { Untrapped, TrapEnables };
// Strict ARMv7 rejects unpredictable SP operands. The compatibility policy
// executes SP as an ordinary arithmetic or move/shift register. CPU adapters select it
// independently of firmware, guest addresses and backend implementation.
enum class ThumbArithmeticProfile { Architectural, GeneralPurposeStackPointer };
// Some cores execute architecturally unpredictable SP index operands as a
// general-purpose register. This does not relax PC, destination or writeback
// restrictions, and is independent of arithmetic register policy.
enum class ThumbMemoryProfile { Architectural, StackPointerIndex };
// Advanced SIMD is optional independently of VFP revision and register bank.
enum class AdvancedSimdProfile { None, Neon };
}
