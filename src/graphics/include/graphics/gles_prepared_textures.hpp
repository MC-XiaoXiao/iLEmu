// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "graphics/gles_resources.hpp"
#include "graphics/surface_cpu_readback.hpp"

namespace ilemu {
class SurfaceTransportLease;
struct GlesProgramDraw;

// Frozen inputs owned by a single draw packet. Only capture() runs on the
// worker; complete() consumes any published pixels at a serial core boundary.
class GlesPreparedTextures {
public:
    [[nodiscard]] static std::size_t payload_bytes(
        const GlesResourceStore& source, std::span<const std::uint32_t> names,
        std::size_t limit, const GlesProgramDraw* draw = nullptr);
    GlesPreparedTextures() = default;
    GlesPreparedTextures(const GlesResourceStore& source,
        std::span<const std::uint32_t> names, const SurfaceStore& surfaces,
        const GlesProgramDraw* draw = nullptr);
    [[nodiscard]] bool needs_capture() const { return !sources_.empty(); }
    // True when every captured texture is eligible for GPU-to-GPU image
    // sharing so the draw does not need a serial CPU readback round-trip.
    [[nodiscard]] bool can_share_all(const GlesProgramDraw& draw) const;
    [[nodiscard]] bool capture(const std::shared_ptr<GlesRenderer>& renderer,
        GlesProgramDraw* shared_draw = nullptr, class ProgramSampleCache* cache = nullptr,
        class GlesPrivateTargetReuse* fused = nullptr, HostSurfaceKey destination = {});
    // A FIFO draw may capture these inputs without a CPU revision commit.
    [[nodiscard]] bool gpu_inputs_only(const GlesProgramDraw& draw) const;
    void record_reads(const std::shared_ptr<const GlesWorkCompletion>& completion) const;
    void complete(GlesResourceStore& revisions);
    // Worker-side completion for fused GPU draws when an unexpected concurrent
    // CPU write forced a texture back onto the CPU readback path.
    void complete_worker_fallback();
    [[nodiscard]] const GlesResourceStore& resources() const
    {
        return textures_;
    }

private:
    struct Source {
        std::uint32_t name, level;
        std::uint64_t revision;
        std::shared_ptr<GlesTextureTarget> native_lifetime;
        std::shared_ptr<SurfaceTransportLease> transport;
        SurfaceCpuReadback readback;
        bool sampled { };
    };
    GlesResourceStore textures_;
    std::vector<Source> sources_;
    bool completed_ { };
};
} // namespace ilemu
