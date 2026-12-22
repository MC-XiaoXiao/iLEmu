// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Describe guest ARM core capabilities and unpredictable-instruction
// policies.

#pragma once

#include <cstdint>
#include <memory>
#include "execution/instruction_profile.hpp"

namespace ilemu::execution { struct CodeIdentity; }

namespace ilemu {

inline constexpr std::uint32_t arm_mach_cpu_type = 12U;
inline constexpr std::uint32_t arm64_mach_cpu_type = 0x01000000U | arm_mach_cpu_type;

enum class ArmArchitectureVersion : std::uint8_t {
    Armv6K,
    Armv7,
    Armv8,
};

[[nodiscard]] constexpr std::uint32_t mach_cpu_type_for_architecture(
    ArmArchitectureVersion version) noexcept
{
    return version == ArmArchitectureVersion::Armv8 ? arm64_mach_cpu_type
                                                   : arm_mach_cpu_type;
}

enum class ArmCpuModelKind : std::uint8_t {
    Arm1176JzfS,
    CortexA8,
    CortexA9,
    AppleSwift,
    AppleCyclone,
};

// ARM permits implementation-defined handling for instructions whose result
// is architecturally UNKNOWN. Keep that policy attached to the emulated core,
// independently of a device, firmware build, image, or guest address.
enum class ArmUnpredictableInstructionPolicy : std::uint8_t {
    Strict,
    CortexA8,
    // Accept Thumb-2 SP operands without assuming the A8's NEON write order.
    ThumbStackPointer,
};

[[nodiscard]] constexpr bool permits_thumb_stack_pointer(
    ArmUnpredictableInstructionPolicy policy) noexcept
{
    return policy == ArmUnpredictableInstructionPolicy::CortexA8 ||
           policy == ArmUnpredictableInstructionPolicy::ThumbStackPointer;
}

// Darwin CPUFAMILY values, also published at commpage +0x80 for the
// firmware's memory-routine resolvers (mach/machine.h).
[[nodiscard]] constexpr std::uint32_t darwin_cpu_family_for_model(
    ArmCpuModelKind kind) noexcept
{
    switch (kind) {
    case ArmCpuModelKind::Arm1176JzfS:
        return 0x8ff620d8U; // CPUFAMILY_ARM_11
    case ArmCpuModelKind::CortexA8:
        return 0x0cc90e64U; // CPUFAMILY_ARM_13
    case ArmCpuModelKind::CortexA9:
        return 0x96077ef1U; // CPUFAMILY_ARM_14
    case ArmCpuModelKind::AppleSwift:
        return 0x1e2d6381U; // CPUFAMILY_ARM_SWIFT
    case ArmCpuModelKind::AppleCyclone:
        return 0x37a09642U; // CPUFAMILY_ARM_CYCLONE
    }
    return 0U;
}

[[nodiscard]] constexpr ArmArchitectureVersion arm_architecture_for_model(
    ArmCpuModelKind kind) noexcept
{
    switch (kind) {
    case ArmCpuModelKind::Arm1176JzfS:
        return ArmArchitectureVersion::Armv6K;
    case ArmCpuModelKind::CortexA8:
    case ArmCpuModelKind::CortexA9:
    case ArmCpuModelKind::AppleSwift:
        return ArmArchitectureVersion::Armv7;
    case ArmCpuModelKind::AppleCyclone:
        return ArmArchitectureVersion::Armv8;
    }
    return ArmArchitectureVersion::Armv6K;
}

[[nodiscard]] constexpr std::uint32_t mach_cpu_subtype_for_architecture(
    ArmArchitectureVersion version) noexcept
{
    switch (version) {
    case ArmArchitectureVersion::Armv6K:
        return 6U; // CPU_SUBTYPE_ARM_V6
    case ArmArchitectureVersion::Armv7:
        return 9U; // CPU_SUBTYPE_ARM_V7
    case ArmArchitectureVersion::Armv8:
        return 0U; // CPU_SUBTYPE_ARM64_ALL
    }
    return 6U;
}

[[nodiscard]] constexpr std::uint32_t mach_cpu_subtype_for_model(
    ArmCpuModelKind kind) noexcept
{
    // CPU_SUBTYPE_ARM_V7S is the Mach-O ABI selected by Apple's Swift core.
    if (kind == ArmCpuModelKind::AppleSwift)
        return 11U;
    return mach_cpu_subtype_for_architecture(arm_architecture_for_model(kind));
}

// A device-specific ARM core model. It selects both the decoder architecture
// and a static instruction-issue baseline. Dynarmic queries timing while
// translating a block and embeds the result in its cycle count, so this
// abstraction does not add a virtual call to execution of an already compiled
// block. Cache, TLB, pipeline dependency, and branch-predictor state remain
// intentionally outside the static baseline.
class ArmCpuModel {
public:
    virtual ~ArmCpuModel() = default;
    // Custom models may have dynamic timing; sharing is disabled by default.
    [[nodiscard]] virtual std::shared_ptr<const execution::CodeIdentity>
    compilation_identity() const noexcept { return {}; }

    [[nodiscard]] virtual execution::IntegerDivideProfile
    integer_divide_profile() const noexcept
    {
        return execution::IntegerDivideProfile::None;
    }

    [[nodiscard]] virtual ArmCpuModelKind kind() const noexcept
    {
        switch (architecture_version()) {
        case ArmArchitectureVersion::Armv6K:
            return ArmCpuModelKind::Arm1176JzfS;
        case ArmArchitectureVersion::Armv7:
            return ArmCpuModelKind::CortexA8;
        case ArmArchitectureVersion::Armv8:
            return ArmCpuModelKind::AppleCyclone;
        }
        return ArmCpuModelKind::Arm1176JzfS;
    }

    [[nodiscard]] virtual ArmArchitectureVersion
    architecture_version() const noexcept = 0;
    [[nodiscard]] virtual ArmUnpredictableInstructionPolicy
    unpredictable_instruction_policy() const noexcept = 0;
    [[nodiscard]] virtual std::uint32_t ticks_per_second() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t ticks_for_instruction(bool thumb,
        std::uint32_t address, std::uint32_t instruction) const noexcept = 0;
};

[[nodiscard]] std::unique_ptr<ArmCpuModel> make_arm_cpu_model(
    ArmCpuModelKind kind, std::uint32_t clock_hz);

// Used by CPU-only helpers and tests that do not select a DeviceModel.
[[nodiscard]] const ArmCpuModel& default_arm_cpu_model();

} // namespace ilemu
