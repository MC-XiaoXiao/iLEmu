// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "graphics/gles_renderer.hpp"

namespace ilemu {

// Host-only pixels and native provenance. Capturing does not publish a CPU
// cache, acknowledge native damage, or access a guest address space.
struct SurfaceCpuReadback {
    std::shared_ptr<GlesRenderer> renderer;
    std::shared_ptr<HostSurface> surface;
    HostSurface::CpuSnapshot snapshot { };
    GlesRenderer::ReadbackStamp stamp;
    std::optional<HostRectangle> damage;

    [[nodiscard]] bool capture(
        PerfCpuMapReason reason = PerfCpuMapReason::CoreSurface)
    {
        if (!renderer || !surface ||
            !renderer->capture_readback(
                *surface, snapshot, stamp, reason, &damage))
            return false;
        // An absent native target cannot satisfy GPU-newer contents using an
        // older CPU shadow. A live cached image needs no native stamp.
        return snapshot.gpu_generation <= snapshot.cpu_generation ||
               stamp.renderer != 0;
    }
};

} // namespace ilemu
