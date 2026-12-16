// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "runtime_reaper.hpp"
#include "foundation/jit_artifact.hpp"

#include <chrono>
#include <utility>

namespace ilemu::runtime_detail {

enum class JitClassTransition { Live, FreshImage, ReplacedImage };

struct JitImagePolicy {
    JitCodeCacheClass retention;
    JitSlabSize slab;
};

struct JitCapabilities {
    bool boot { };
    bool scanout { };
    bool foreground { };
    bool input { };
};

inline JitImagePolicy classify_jit_image(const ProcessExecutionPolicy& policy,
    JitCapabilities capabilities)
{
    const bool display = capabilities.scanout || capabilities.foreground ||
        capabilities.input || policy.role() == DarwinProcessRole::FocalUi ||
        policy.role() == DarwinProcessRole::Ui;
    const auto retention = capabilities.boot || capabilities.scanout
        ? JitCodeCacheClass::BootCritical
        : display || policy.visible().value_or(false)
            ? JitCodeCacheClass::Foreground : JitCodeCacheClass::Background;
    return { retention, display ? JitSlabSize::Large : JitSlabSize::Standard };
}

// A segment change into unused space recycles zero bytes. Only the backend's
// eviction of occupied code after exhausting unused segments qualifies.
// Explicit pressure reclamation advances the baseline separately.
inline bool observe_jit_eviction(Runtime& runtime, std::uint64_t recycled, bool active)
{
    const auto previous = std::exchange(runtime.last_recycled_code_bytes, recycled);
    return active && recycled > previous;
}

// Coordinator only. Image transitions have joined all image work. Live
// promotions run after the execution window and ordered kernel commit.
inline bool apply_jit_class(Runtime& runtime, JitImagePolicy policy,
    JitClassTransition transition, JitCodeCacheGovernor& governor,
    RuntimeReaper& reaper, HostResourceController& resources,
    std::chrono::steady_clock::time_point now, bool eviction = false)
{
    const bool live = transition == JitClassTransition::Live;
    auto desired = policy.retention;
    if (live && runtime.jit_cache_class == JitCodeCacheClass::BootCritical)
        desired = JitCodeCacheClass::BootCritical;
    auto& reservation = runtime.jit_cache_reservation;
    if (!live || policy.slab != JitSlabSize::Large)
        runtime.large_slab_eligible_since.reset();
    if (live) {
        // Do not retire an emitter on a transient activation or a single
        // observation of a newly registered display/input endpoint.
        if (policy.slab == JitSlabSize::Large && !runtime.large_slab_eligible_since)
            runtime.large_slab_eligible_since = now;
        const bool sustained = runtime.large_slab_eligible_since &&
            now - *runtime.large_slab_eligible_since >= std::chrono::milliseconds { 250 };
        policy.slab = sustained || eviction ? JitSlabSize::Large : JitSlabSize::Standard;
    }
    const auto target = governor.shared_capacity(policy.slab);
    // Never shrink a live image when visibility changes.
    const bool resize = reservation && target &&
        (live ? *target > reservation->shared_slab_bytes()
              : *target != reservation->shared_slab_bytes());
    if (live && !resize && runtime.jit_cache_class == desired)
        return false;
    if (resize) {
        if (live)
            runtime.quiesce_jit_work(resources);
        // Even zero used bytes can conceal a constructed emitter.
        auto retired = runtime.cpus->retire_jit_code_cache();
        if (retired) {
            const auto bytes = retired->code_cache_used();
            reaper.retire_jit_code_cache(std::move(retired), bytes);
        }
        runtime.last_recycled_code_bytes = 0;
        governor.refresh_actual(*reservation, 0);
        const auto capacity = governor.reclassify(*reservation, desired, policy.slab);
        runtime.cpus->set_jit_code_cache_size(*capacity);
    } else {
        if (!live) {
            runtime.cpus->clear_cache();
            // A reused emitter can retain cumulative statistics across exec.
            runtime.last_recycled_code_bytes = runtime.cpus->jit_recycled_code_bytes();
        }
        if (reservation)
            static_cast<void>(governor.reclassify(*reservation, desired, std::nullopt));
    }
    runtime.jit_cache_class = desired;
    runtime.cpus->set_jit_artifact_retention(
        desired == JitCodeCacheClass::BootCritical ? JitArtifactRetention::BootWorkingSet
        : desired == JitCodeCacheClass::Foreground ? JitArtifactRetention::Normal
                                                   : JitArtifactRetention::Background);
    return resize;
}
} // namespace ilemu::runtime_detail
