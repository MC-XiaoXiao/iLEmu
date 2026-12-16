// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "graphics/gles_rasterizer.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <vector>

namespace ilemu {
struct DisplayFrame;
struct HostSurfaceKey;
struct GlesWorkResult;
class GlesWorkCompletion;
class GlesRenderer;
class SurfaceStore;

// Immutable fixed-pipeline input for a CPU frame or an owned native target.
// Native targets require their private owner or shared transport lifetime and
// a caller-owned store gate. Native sources retain their owners and publish
// read dependencies before the core yields.
class GlesFrameDraw final {
public:
    GlesFrameDraw(GlesFrameDraw&&) noexcept = default;
    GlesFrameDraw& operator=(GlesFrameDraw&&) noexcept = default;

    [[nodiscard]] static bool can_snapshot(const DisplayFrame& frame);
    [[nodiscard]] static std::optional<GlesFrameDraw> prepare(
        const DisplayFrame& frame, HostSurfaceKey target,
        std::vector<GlesRasterVertex>&& vertices, std::uint32_t mode,
        const GlesRasterState& raster, const SurfaceStore& surfaces,
        std::size_t& bytes, bool native_target,
        std::shared_ptr<void> native_lifetime = { });
    [[nodiscard]] bool capacity() const;
    // Retry returns the accepted ticket, never another draw submission.
    [[nodiscard]] std::shared_ptr<GlesWorkResult> enqueue(
        std::shared_ptr<GlesRenderer> renderer,
        std::shared_ptr<const GlesWorkCompletion> predecessor);
    // Core-only completion releases the temporary native owner reference
    // before a later writable-target lookup decides whether fork needs COW.
    [[nodiscard]] bool complete();
    void recycle_vertices(std::vector<GlesRasterVertex>& scratch, std::size_t limit);

private:
    struct State;
    explicit GlesFrameDraw(std::shared_ptr<State> state);
    std::shared_ptr<State> state_;
    std::shared_ptr<GlesWorkResult> result_;
};
} // namespace ilemu
