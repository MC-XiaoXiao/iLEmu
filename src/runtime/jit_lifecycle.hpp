// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "runtime_reaper.hpp"
#include "foundation/jit_artifact.hpp"

namespace ilemu::runtime_detail {

enum class JitClassTransition { Live, FreshImage, ReplacedImage };

inline JitCodeCacheClass classify_jit_image(const ProcessExecutionPolicy& policy,
    bool critical, bool activating)
{
    if (critical)
        return JitCodeCacheClass::BootCritical;
    if (activating || policy.visible().value_or(false) ||
        policy.role() == DarwinProcessRole::FocalUi || policy.role() == DarwinProcessRole::Ui ||
        policy.type() == DarwinProcessType::InteractiveDaemon)
        return JitCodeCacheClass::Foreground;
    return JitCodeCacheClass::Background;
}

// Coordinator only. Image transitions have joined all image work. Live
// promotions run after the execution window and ordered kernel commit.
inline bool apply_jit_class(Runtime& runtime, JitCodeCacheClass desired,
    JitClassTransition transition, JitCodeCacheGovernor& governor,
    RuntimeReaper& reaper, HostResourceController& resources)
{
    const bool live = transition == JitClassTransition::Live;
    // Boot-critical ownership belongs to the image, not to one frame.
    if (live && runtime.jit_cache_class == JitCodeCacheClass::BootCritical)
        desired = JitCodeCacheClass::BootCritical;
    auto& reservation = runtime.jit_cache_reservation;
    const auto target = governor.shared_capacity(desired);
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
        governor.refresh_actual(*reservation, 0);
        const auto capacity = governor.reclassify(*reservation, desired, true);
        runtime.cpus->set_jit_code_cache_size(*capacity);
    } else {
        if (!live)
            runtime.cpus->clear_cache();
        if (reservation)
            static_cast<void>(governor.reclassify(*reservation, desired, false));
    }
    runtime.jit_cache_class = desired;
    runtime.cpus->set_jit_artifact_retention(
        desired == JitCodeCacheClass::BootCritical ? JitArtifactRetention::BootWorkingSet
        : desired == JitCodeCacheClass::Foreground ? JitArtifactRetention::Normal
                                                   : JitArtifactRetention::Background);
    return resize;
}
} // namespace ilemu::runtime_detail
