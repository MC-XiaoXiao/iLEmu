/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "execution/run.hpp"
#include "compiler/cycle_tier.hpp"
#include <tuple>
namespace ilemu::execution::arm64 {
using TranslationKey = std::tuple<std::uint32_t, bool, bool, bool, unsigned, bool,
    std::uint64_t, ThumbArithmeticProfile, VfpRegisterProfile,
    ArmInstructionProfile, FloatingExceptionProfile, AluPcWriteProfile,
    VfpInstructionProfile, IntegerDivideProfile, ThumbMemoryProfile,
    AdvancedSimdProfile, bool>;
struct CompilationKey {
    CompilationIdentity identity;
    TranslationKey entry;
    CycleExpansion expansion;
    std::uint64_t region_begin, region_end;
    auto operator<=>(const CompilationKey&) const = default;
};
}
