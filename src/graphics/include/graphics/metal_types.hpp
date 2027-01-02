// SPDX-License-Identifier: MPL-2.0

#pragma once
#include <array>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace ilemu {
class HostSurface;
using MetalHandle = uint64_t;
enum class MetalStage { Vertex, Fragment, Compute };
enum class MetalFormat {
    BGRA8Unorm,
    BGRA8Unorm_sRGB,
    RGBA8Unorm,
    RGBA8Unorm_sRGB,
    R8Unorm,
    RG8Unorm,
    RGBA16Float,
    RGBA32Float,
    Depth32Float,
    Stencil8,
    Depth32Float_Stencil8,
    A8Unorm,
    B5G6R5Unorm,
    A1BGR5Unorm,
    ABGR4Unorm,
    BGR5A1Unorm
};
enum class MetalCompare {
    Never,
    Less,
    Equal,
    LessEqual,
    Greater,
    NotEqual,
    GreaterEqual,
    Always
};
enum class MetalStencilOp {
    Keep,
    Zero,
    Replace,
    IncrementClamp,
    DecrementClamp,
    Invert,
    IncrementWrap,
    DecrementWrap
};
struct MetalStencilFace {
    MetalCompare compare { MetalCompare::Always };
    MetalStencilOp fail { }, depth_fail { }, pass { };
    uint32_t read_mask { ~0u }, write_mask { ~0u };
};
struct MetalDepthStencilState {
    MetalCompare depth_compare { MetalCompare::Always };
    bool depth_write { }, stencil_test { };
    MetalStencilFace front, back;
};
enum class MetalAddress { Clamp, Repeat, Mirror, Zero };
struct MetalSampler {
    bool linear_min { }, linear_mag { }, linear_mip { };
    MetalAddress s { }, t { };
    float max_lod { 0 };
    bool pixel_coordinates { };
};
struct MetalTexture {
    uint32_t width { }, height { };
    MetalFormat format { };
    uint32_t levels { 1 };
    bool storage { };
    struct Linear {
        MetalHandle buffer;
        uint64_t offset;
        uint32_t pitch;
    };
    std::optional<Linear> linear { };
};
struct MetalRegion {
    uint32_t x { }, y { }, width { }, height { }, level { };
};
struct MetalSize {
    uint32_t x { 1 }, y { 1 }, z { 1 };
    bool operator==(const MetalSize&) const = default;
};
enum class MetalLoad { DontCare, Load, Clear };
enum class MetalStore { DontCare, Store };
struct MetalAttachment {
    MetalHandle texture { };
    MetalLoad load { MetalLoad::Load };
    MetalStore store { MetalStore::Store };
    std::array<float, 4> clear { };
    float clear_depth { 1 };
    uint32_t clear_stencil { };
};
enum class MetalPrimitive { Point, Line, LineStrip, Triangle, TriangleStrip };
enum class MetalCull { None, Front, Back };
enum class MetalWinding { Clockwise, CounterClockwise };
enum class MetalTriangleFill { Fill, Lines };
struct MetalDepthBias {
    float bias { }, slope_scale { }, clamp { };
};
struct MetalViewport {
    float x { }, y { }, width { }, height { }, near_z { }, far_z { 1 };
};
struct MetalScissor {
    uint32_t x { }, y { }, width { }, height { };
};
struct MetalBufferBinding {
    MetalHandle buffer { };
    uint64_t offset { };
    std::vector<uint8_t> bytes { };
};
struct MetalBindings {
    std::array<MetalBufferBinding, 31> buffers { };
    std::array<MetalHandle, 128> textures { };
    std::array<MetalHandle, 16> samplers { };
    void set_buffer(uint32_t slot, MetalHandle buffer, uint64_t offset = 0)
    {
        buffers.at(slot) = { buffer, offset };
    }
    void set_bytes(uint32_t slot, std::span<const uint8_t> data)
    {
        buffers.at(slot) = { 0, 0, { data.begin(), data.end() } };
    }
};
// Each draw/dispatch captures the current encoder state, including inline
// bytes.
struct MetalDraw {
    MetalHandle pipeline { }, depth_stencil { };
    MetalBindings vertex, fragment;
    MetalPrimitive primitive { MetalPrimitive::Triangle };
    MetalCull cull { };
    MetalWinding winding { };
    MetalTriangleFill fill { };
    MetalDepthBias depth_bias;
    std::optional<MetalViewport> viewport;
    std::optional<MetalScissor> scissor;
    std::array<float, 4> blend_color { };
    uint32_t stencil_reference { }, first { }, count { }, instances { 1 },
        base_instance { };
    MetalHandle index_buffer { };
    uint64_t index_offset { };
    bool index32 { };
    int32_t base_vertex { };
    void set_vertex_bytes(uint32_t slot, std::span<const uint8_t> data)
    {
        vertex.set_bytes(slot, data);
    }
    void set_fragment_bytes(uint32_t slot, std::span<const uint8_t> data)
    {
        fragment.set_bytes(slot, data);
    }
};
struct MetalRenderPass {
    std::vector<MetalAttachment> colors;
    std::optional<MetalAttachment> depth_stencil;
    std::vector<MetalDraw> draws;
    void draw_primitives(MetalDraw draw)
    {
        draw.index_buffer = 0;
        draws.push_back(std::move(draw));
    }
    void draw_indexed_primitives(
        MetalDraw draw, MetalHandle indices, uint64_t offset, bool index32)
    {
        draw.index_buffer = indices;
        draw.index_offset = offset;
        draw.index32 = index32;
        draws.push_back(std::move(draw));
    }
};
struct MetalDispatch {
    MetalHandle pipeline { };
    MetalBindings bindings;
    MetalSize groups, threads_per_group;
};
struct MetalCopyBuffer {
    MetalHandle src { }, dst { };
    uint64_t src_offset { }, dst_offset { }, size { };
};
struct MetalFillBuffer {
    MetalHandle buffer { };
    uint64_t offset { }, size { };
    uint8_t value { };
};
struct MetalBufferTextureCopy {
    MetalHandle buffer { }, texture { };
    uint64_t offset { };
    uint32_t bytes_per_row { };
    MetalRegion region;
    bool to_texture { };
};
struct MetalCopyTexture {
    MetalHandle src { }, dst { };
    MetalRegion region;
    uint32_t x { }, y { }, level { };
};
struct MetalMipmaps {
    MetalHandle texture { };
};
struct MetalPresent {
    MetalHandle texture { };
};
using MetalCommand = std::variant<MetalRenderPass, MetalDispatch,
    MetalCopyBuffer, MetalFillBuffer, MetalBufferTextureCopy, MetalCopyTexture,
    MetalMipmaps, MetalPresent>;
// Own all encoder snapshots through submission. Metal handles remain
// device-local and must stay live until completion.
class MetalCommandList {
public:
    MetalCommandList() = default;
    MetalCommandList(std::initializer_list<MetalCommand> list)
        : commands_(list)
    {
    }
    void push_back(MetalCommand command)
    {
        commands_.push_back(std::move(command));
    }
    auto begin() const { return commands_.begin(); }
    auto end() const { return commands_.end(); }
    void render(MetalRenderPass pass) { push_back(std::move(pass)); }
    void dispatch_threadgroups(MetalDispatch dispatch)
    {
        push_back(std::move(dispatch));
    }
    void copy_buffer_to_buffer(MetalCopyBuffer copy) { push_back(copy); }
    void copy_buffer_to_texture(MetalBufferTextureCopy copy)
    {
        copy.to_texture = true;
        push_back(copy);
    }
    void copy_texture_to_buffer(MetalBufferTextureCopy copy)
    {
        copy.to_texture = false;
        push_back(copy);
    }
    void copy_texture_to_texture(MetalCopyTexture copy) { push_back(copy); }
    void fill_buffer(MetalFillBuffer fill) { push_back(fill); }
    void generate_mipmaps(MetalHandle texture)
    {
        push_back(MetalMipmaps { texture });
    }
    void present(MetalHandle texture) { push_back(MetalPresent { texture }); }

private:
    std::vector<MetalCommand> commands_;
};
struct MetalCapabilities {
    bool supports_compute { };
    uint32_t max_texture_size { }, max_buffer_bindings { },
        max_texture_bindings { }, max_sampler_bindings { },
        max_threads_per_group { }, max_color_attachments { },
        buffer_alignment { };
};
}
