// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Rasterize guest GLES primitives and texture blends in software.

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "graphics/gles_abi.hpp"
#include "graphics/gles_program_interface_profile.hpp"

namespace ilemu {

class DisplayState;
class GlesResourceStore;
struct DisplayFrame;

struct GlesRasterVertex {
    std::array<float, 4> position { 0.0F, 0.0F, 0.0F, 1.0F };
    std::array<float, 4> color { 1.0F, 1.0F, 1.0F, 1.0F };
    std::array<std::array<float, 2>, gles_abi::texture_unit_count> texture { };
    std::array<std::array<float, 2>, gles_abi::texture_unit_count>
        projected_texture { };
};

struct GlesTextureEnvironment {
    std::uint32_t mode { gles_abi::modulate };
    std::array<float, 4> color { };
    std::uint32_t combine_rgb { gles_abi::modulate };
    std::uint32_t combine_alpha { gles_abi::modulate };
    std::array<std::uint32_t, 3> rgb_sources { gles_abi::texture_source,
        gles_abi::previous, gles_abi::constant };
    std::array<std::uint32_t, 3> alpha_sources { gles_abi::texture_source,
        gles_abi::previous, gles_abi::constant };
    std::array<std::uint32_t, 3> rgb_operands { gles_abi::source_color,
        gles_abi::source_color, gles_abi::source_alpha };
    std::array<std::uint32_t, 3> alpha_operands { gles_abi::source_alpha,
        gles_abi::source_alpha, gles_abi::source_alpha };
    float rgb_scale { 1.0F };
    float alpha_scale { 1.0F };
    float lod_bias { };
};

struct GlesRasterTextureUnit {
    std::uint32_t texture { };
    GlesTextureEnvironment environment;
    std::uint32_t base_format { gles_abi::rgba };
    bool enabled { };
    bool rectangle { };
    bool projected { };
    bool samples_render_target { };
    bool framebuffer_fetch { };
};

struct GlesRasterFilter {
    GlesFilterProfile::Operation operation {
        GlesFilterProfile::Operation::None
    };
    std::size_t texture_unit { };
    std::size_t tap_count { };
    // xy: texture-coordinate offset; z: weight; w: reserved.
    std::array<std::array<float, 4>, GlesFilterProfile::maximum_taps> taps { };
    std::array<std::array<float, 4>, 4> color_columns { };
};

struct GlesDepthClear {
    std::uint64_t generation { };
    float value { 1.0F };
    std::optional<std::array<std::int32_t, 4>> scissor;
};

struct GlesStencilClear {
    std::uint64_t generation;
    std::uint32_t value, mask;
    std::optional<std::array<std::int32_t, 4>> scissor;
};

// The short command tail is immutable while a draw owns it. On overflow
// materialize old clears as disjoint pixel runs, independently per stencil
// bit. A run retains its generation so replay never overwrites newer draws.
template<class Record>
class GlesClearHistory {
public:
    static constexpr std::size_t capacity = 32;
    GlesClearHistory(std::uint32_t width, std::uint32_t height)
        : width_ { width }, height_ { height } { }
    void append(Record record);
    void replay(std::uint64_t after, const std::function<void(const Record&)>& apply) const;
    std::size_t size() const { return recent_.size(); }
    const Record& front() const { return recent_.front(); }
    const Record& back() const { return recent_.back(); }
    std::size_t bytes() const
    {
        return recent_.capacity() * sizeof(Record) + (runs_ ? runs_->size() * 64U : 0U) +
            (dense_ ? dense_->size() * sizeof(std::uint16_t) : 0U) +
            (depth_ ? depth_->indices.size() * sizeof(std::uint16_t) +
                depth_->upper.size() + depth_->high.size() +
                depth_->values.capacity() * sizeof(Pixel) : 0U);
    }

private:
    struct Pixel {
        std::uint64_t generation {};
        decltype(Record::value) value {};
    };
    struct DenseDepth {
        // A 2048-square checkpoint normally costs 8 MiB. Allocate high
        // bits only when the palette actually outgrows a 16-bit index.
        std::vector<std::uint16_t> indices;
        std::vector<std::uint8_t> upper, high;
        std::vector<Pixel> values;
        std::uint32_t index(std::size_t pos) const
        {
            return indices[pos] | (upper.empty() ? 0U : std::uint32_t { upper[pos] } << 16U) |
                (high.empty() ? 0U : std::uint32_t { high[pos] } << 24U);
        }
        void fill(std::size_t start, std::size_t count, std::uint32_t value);
    };
    std::shared_ptr<DenseDepth> depth_;
    using Runs = std::map<std::uint64_t, Pixel>;
    void materialize(const Record& record);
    std::uint32_t width_, height_;
    std::vector<Record> recent_;
    std::shared_ptr<Runs> runs_;
    bool transposed_ {};
    // Stencil is clear-only. A dense checkpoint holds the touched bits and
    // their values when sparse intervals would exceed the node budget.
    std::shared_ptr<std::vector<std::uint16_t>> dense_;
    std::uint64_t checkpoint_ {};
};

// Worker-owned until the fork barrier completes. A child gets a new
// storage identity sharing only an immutable copy of the last depth image.
struct GlesDepthStorage {
    struct Snapshot {
        static constexpr std::size_t budget = 64U * 1024U * 1024U;
        explicit Snapshot(std::size_t count);
        ~Snapshot();
        Snapshot(const Snapshot&) = delete;
        Snapshot& operator=(const Snapshot&) = delete;
        std::uint64_t generation {};
        // Guest row order. Preserve floating-point depth exactly on D32F
        // and reference round trips, packed UNORM depth on EGL round trips.
        bool floating {};
        std::vector<std::uint32_t> pixels;
        float value(std::size_t index) const;
        std::uint32_t normalized(std::size_t index) const;
        static std::size_t retained_bytes();
    };

    // A physical allocation owns its writer. The logical image observes it
    // weakly, so neither fork nor a queued snapshot retains a renderer.
    struct Writer {
        const void* backend {};
        std::function<bool()> save;
    };
    GlesDepthStorage() = default;
    GlesDepthStorage(const GlesDepthStorage& parent);
    bool synchronize(const void* reader = nullptr) const;
    void publish(std::shared_ptr<const Snapshot> image);
    std::uint64_t written(const std::shared_ptr<Writer>& source);
    std::shared_ptr<const Snapshot> snapshot;
    std::weak_ptr<Writer> writer;
    std::uint64_t revision {};
    // Only the byte count crosses from the worker to draw admission.
    std::atomic_size_t snapshot_bytes {};
};

struct GlesRasterDepth {
    std::shared_ptr<GlesDepthStorage> attachment;
    std::shared_ptr<const GlesClearHistory<GlesDepthClear>> clears;
    float range_near { };
    float range_far { 1.0F };
    bool test { };
    bool write { true };
    std::uint32_t function { 0x0201U };
};

struct GlesAlphaTest {
    std::uint32_t function { gles_abi::always };
    float reference { };
};

struct GlesRasterState {
    GlesRasterFilter filter;
    GlesRasterDepth depth;
    // Separates per-context texture namespaces from a shared render target.
    std::uint64_t resource_owner { };
    std::int32_t viewport_x { };
    std::int32_t viewport_y { };
    std::uint32_t viewport_width { };
    std::uint32_t viewport_height { };
    const GlesResourceStore* resources { };
    std::array<GlesRasterTextureUnit, gles_abi::texture_unit_count>
        texture_units { };
    bool blend_enabled { };
    bool scissor_enabled { };
    std::array<std::int32_t, 4> scissor_box { };
    std::array<bool, 4> color_mask { true, true, true, true };
    std::optional<std::array<std::uint32_t, 2>> blend_alpha;
    float polygon_factor { };
    float polygon_units { };
    std::uint32_t blend_source { };
    std::uint32_t blend_destination { };
    std::uint32_t blend_equation_rgb { gles_abi::func_add };
    std::uint32_t blend_equation_alpha { gles_abi::func_add };
    std::array<float, 4> blend_constant { };
    std::uint32_t cull_mode { gles_abi::back };
    std::uint32_t front_face { gles_abi::counter_clockwise };
    float line_width { 1.0F };
    bool cull_enabled { };
    bool render_target_inverted_vertical { };
    // Local GLES framebuffer textures are consumed by the firmware as
    // premultiplied source-over images. Keep this target-local so imported
    // CoreSurface scanout layers retain their existing alpha semantics.
    bool render_target_premultiplied { };
    GlesFragmentOperation fragment_operation {
        GlesFragmentOperation::TextureEnvironment
    };
    std::size_t fragment_operation_texture_unit { };
    GlesAlphaTest alpha_test;
};

[[nodiscard]] std::uint32_t premultiply_argb(std::uint32_t pixel);

void clear_gles_frame(DisplayFrame& frame, std::uint32_t color,
    const std::array<bool, 4>& color_mask,
    const std::optional<std::array<std::int32_t, 4>>& scissor, bool inverted);

class GlesSoftwareRasterizer {
public:
    static bool draw(DisplayFrame& frame,
        std::span<const GlesRasterVertex> vertices, std::uint32_t mode,
        const GlesRasterState& state, std::span<float> depth_buffer = { });
    static bool draw(DisplayState& display,
        std::span<const GlesRasterVertex> vertices, std::uint32_t mode,
        const GlesRasterState& state);
};

} // namespace ilemu
