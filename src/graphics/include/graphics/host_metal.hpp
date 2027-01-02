// SPDX-License-Identifier: MPL-2.0

#pragma once
#include "graphics/metal_shader.hpp"

namespace ilemu {
struct MetalCompletion {
    bool completed { };
    std::string error;
};
class HostMetalDevice : public MetalShaderTranslator {
public:
    virtual ~HostMetalDevice() = default;
    virtual MetalCapabilities capabilities() const = 0;
    virtual MetalHandle create_buffer(
        uint64_t size, std::span<const uint8_t> initial = { }) = 0;
    virtual void destroy_buffer(MetalHandle) = 0;
    virtual void write_buffer(
        MetalHandle, uint64_t, std::span<const uint8_t>) = 0;
    virtual void read_buffer(MetalHandle, uint64_t, std::span<uint8_t>) = 0;
    // Caller serializes mapped access against submission and destruction.
    virtual std::span<uint8_t> contents(MetalHandle) = 0;
    virtual void synchronize_buffer(MetalHandle, bool to_gpu) = 0;
    virtual MetalHandle create_texture(
        MetalTexture, std::shared_ptr<HostSurface> backing = { }) = 0;
    virtual void destroy_texture(MetalHandle) = 0;
    virtual void replace_region(MetalHandle, MetalRegion,
        uint32_t bytes_per_row, std::span<const uint8_t>) = 0;
    virtual void get_bytes(MetalHandle, MetalRegion, uint32_t bytes_per_row,
        std::span<uint8_t>) = 0;
    virtual MetalHandle create_sampler(MetalSampler) = 0;
    virtual void destroy_sampler(MetalHandle) = 0;
    virtual MetalHandle create_depth_stencil_state(MetalDepthStencilState) = 0;
    virtual void destroy_depth_stencil_state(MetalHandle) = 0;
    virtual MetalHandle create_render_pipeline(const MetalRenderPipeline&) = 0;
    virtual void destroy_render_pipeline(MetalHandle) = 0;
    virtual MetalHandle create_compute_pipeline(
        const MetalComputePipeline&) = 0;
    virtual void destroy_compute_pipeline(MetalHandle) = 0;
    virtual MetalCompletion submit(const MetalCommandList&) = 0;
    virtual bool wait_completed(const MetalCompletion& completion)
    {
        return completion.completed;
    }
};
}
