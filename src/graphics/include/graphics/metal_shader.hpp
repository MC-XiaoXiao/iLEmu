// SPDX-License-Identifier: MPL-2.0

#pragma once
#include "graphics/metal_types.hpp"
#include <span>
#include <string>
#include <string_view>

namespace ilemu {
enum class MetalResource {
    Buffer,
    Texture,
    Sampler,
    StorageTexture,
    InputAttachment
};
struct MetalBinding {
    MetalStage stage;
    MetalResource resource;
    uint32_t index, binding;
    bool writable;
    std::optional<MetalSampler> constant_sampler { };
};
enum class MetalScalar {
    Void,
    Float,
    Int,
    UInt,
    Bool,
    Struct,
    Texture,
    Sampler,
    StorageTexture
};
struct MetalType {
    MetalScalar scalar { };
    uint32_t lanes { 1 }, columns { 1 }, structure { }, array { };
    auto operator<=>(const MetalType&) const = default;
};
struct MetalVarying {
    uint32_t location;
    MetalType type;
    std::string semantic { };
};
struct MetalIR;
struct MetalFunction {
    std::string name;
    MetalStage stage { };
    std::shared_ptr<const MetalIR> ir;
    std::vector<uint32_t> spirv;
    std::vector<MetalBinding> bindings;
    std::vector<MetalVarying> inputs, outputs;
};
struct MetalLibrary {
    std::vector<MetalFunction> functions;
    // A metallib is an archive of independent AIR modules. Keep the
    // validated index and specialize only requested entry points.
    struct Archive;
    std::shared_ptr<Archive> archive;
    const MetalFunction& function(std::string_view name) const;
};
struct MetalVertexAttribute {
    uint32_t location, buffer, offset, stride;
    bool per_instance { };
    // MTLVertexFormat of the source bytes. Zero means tightly typed
    // input matching the shader, for clients without a descriptor.
    uint32_t format { };
};
enum class MetalBlendFactor {
    Zero,
    One,
    SourceColor,
    OneMinusSourceColor,
    SourceAlpha,
    OneMinusSourceAlpha,
    DestinationColor,
    OneMinusDestinationColor,
    DestinationAlpha,
    OneMinusDestinationAlpha,
    SourceAlphaSaturated,
    BlendColor,
    OneMinusBlendColor,
    BlendAlpha,
    OneMinusBlendAlpha
};
enum class MetalBlendOp { Add, Subtract, ReverseSubtract, Min, Max };
struct MetalBlendState {
    MetalBlendFactor source_rgb { MetalBlendFactor::SourceAlpha };
    MetalBlendFactor destination_rgb { MetalBlendFactor::OneMinusSourceAlpha };
    MetalBlendFactor source_alpha { MetalBlendFactor::One };
    MetalBlendFactor destination_alpha {
        MetalBlendFactor::OneMinusSourceAlpha
    };
    MetalBlendOp rgb_op { }, alpha_op { };
    uint32_t write_mask { 15 };
};
struct MetalRenderPipeline {
    MetalFunction vertex, fragment;
    std::vector<MetalVertexAttribute> attributes { };
    bool alpha_blend { };
    MetalBlendState blend { };
};
struct MetalComputePipeline {
    MetalFunction kernel;
};
// Compilation and linking report invalid or unsupported input via
// std::runtime_error.
class MetalShaderTranslator {
public:
    MetalLibrary compile_msl(std::string_view source) const;
    MetalLibrary parse_metallib(std::span<const uint8_t> bytes) const;
    MetalRenderPipeline link_render_pipeline(
        const MetalFunction&, const MetalFunction&) const;
    MetalComputePipeline link_compute_pipeline(const MetalFunction&) const;
};
}
