/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "execution/run.hpp"
#include "cycle_tier.hpp"
#include "trace_path.hpp"
#include "trace_metadata.hpp"
#include <cstdint>
#include <span>
#include <vector>
namespace ilemu::execution::arm64 {
struct CompiledTrace : TraceMetadata {
    std::vector<std::uint32_t> words;
};
// An extended region is allowed only while every contributing view is pinned
// and explicitly permits side-effect-free inspection through this source.
CompiledTrace compile(InstructionSource&, std::uint32_t pc, bool single_step,
    std::uint64_t maximum_ticks = UINT64_MAX, bool big_endian = false,
    bool thumb = false, unsigned it = 0,
    CycleExpansion = CycleExpansion::Untracked,
    std::span<const InstructionRegion> permitted_regions = {},
    std::span<const TraceLocation> path = {});
}
