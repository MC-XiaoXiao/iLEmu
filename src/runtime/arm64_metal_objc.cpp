// SPDX-License-Identifier: MPL-2.0
#include "arm64_metal_internal.hpp"
#include <algorithm>

namespace ilemu {
using namespace metal_runtime;
namespace {
    constexpr Name protocols[] = { "MTLDevice", "MTLCommandQueue",
        "MTLCommandBuffer", "MTLRenderCommandEncoder", "MTLBlitCommandEncoder",
        "MTLComputeCommandEncoder", "MTLBuffer", "MTLTexture", "MTLLibrary",
        "MTLFunction", "MTLRenderPipelineState", "MTLComputePipelineState",
        "MTLSamplerState", "MTLDepthStencilState" };
    static_assert(std::size(protocols) == Count);

    MTLDeviceLimits device_limits(const MetalCapabilities& caps)
    {
        MTLDeviceLimits limits { };
        limits.color_attachments = std::min(caps.max_color_attachments, 8u);
        limits.vertex_attributes = 31;
        limits.vertex = limits.fragment =
            limits.compute = { caps.max_buffer_bindings,
                caps.max_texture_bindings, caps.max_sampler_bindings, 4096 };
        limits.interpolants = 16;
        limits.interpolated_components = 4 * limits.interpolants;
        limits.threads_per_group = caps.max_threads_per_group;
        limits.local_memory_slots = 31;
        limits.threadgroup_memory = 16 * 1024;
        limits.threadgroup_alignment = 16;
        limits.line_width = limits.point_size = 1;
        limits.buffer_length = 256u << 20;
        limits.constant_alignment = std::max(16u, caps.buffer_alignment);
        limits.no_copy_alignment = AddressSpace64::user_page_size;
        limits.width_2d = limits.height_2d = caps.max_texture_size;
        limits.layers = 1;
        // Linear texture uploads are staged. Only IOSurface rows must
        // also meet the display allocator's pitch requirement.
        limits.linear_alignment = limits.device_alignment =
            limits.readonly_device_alignment = 4;
        limits.surface_alignment = limits.readonly_surface_alignment = 64;
        limits.framebuffer_bits = 128 * limits.color_attachments;
        return limits;
    }
}
std::span<const Method> metal_runtime::methods()
{
    // Public method encodings are fallbacks for optional methods absent
    // from the guest protocol and for inherited protocol requirements.
    static const auto table = [] {
        std::vector<Method> m;
        for (unsigned i = 0; i < Count; ++i) {
            auto k = static_cast<Kind>(i);
            m.push_back({ k, "dealloc", "v@:" });
            if (k != Device)
                m.push_back({ k, "device", "@@:" });
            m.push_back({ k, "label", "@@:" });
            m.push_back({ k, "setLabel:", "v@:@" });
        }
        for (auto k : { Render, Compute, Blit })
            m.push_back({ k, "endEncoding", "v@:" });
        m.insert(m.end(),
            {
                { Device, "name", "@@:" },
                { Device, "compilerPropagatesThreadPriority:", "v@:B" },
                { Device, "limits", "r^v@:" },
                { Device, "maxColorAttachments", "Q@:" },
                { Device, "maxFragmentTextures", "Q@:" },
                { Device, "maxFragmentSamplers", "Q@:" },
                { Device, "maxTextureWidth2D", "Q@:" },
                { Device, "maxTextureHeight2D", "Q@:" },
                { Device, "minConstantBufferAlignmentBytes", "Q@:" },
                { Device, "linearTextureAlignmentBytes", "Q@:" },
                { Device, "iosurfaceTextureAlignmentBytes", "Q@:" },
                { Device, "iosurfaceReadOnlyTextureAlignmentBytes", "Q@:" },
                { Device, "deviceLinearTextureAlignmentBytes", "Q@:" },
                { Device, "deviceLinearReadOnlyTextureAlignmentBytes", "Q@:" },
                { Device, "supportsFeatureSet:", "B@:Q" },
                { Device, "deviceOrFeatureProfileSupportsFeatureSet:", "B@:Q" },
                { Device, "newCommandQueue", "@@:" },
                { Device, "newCommandQueueWithMaxCommandBufferCount:", "@@:Q" },
                { Device, "newBufferWithLength:options:", "@@:QQ" },
                { Device, "newBufferWithBytes:length:options:", "@@:^vQQ" },
                { Device,
                    "newBufferWithBytesNoCopy:length:options:deallocator:",
                    "@@:^vQQ@?" },
                { Device, "newTextureWithDescriptor:", "@@:@" },
                { Device,
                    "newTextureWithDescriptor:iosurface:plane:", "@@:@^vQ" },
                { Device, "newSamplerStateWithDescriptor:", "@@:@" },
                { Device, "newDepthStencilStateWithDescriptor:", "@@:@" },
                { Device, "newDefaultLibrary", "@@:" },
                { Device, "newLibraryWithFile:error:", "@@:@^@" },
                { Device, "newLibraryWithData:error:", "@@:@^@" },
                { Device, "newLibraryWithSource:options:error:", "@@:@@^@" },
                { Device,
                    "newRenderPipelineStateWithDescriptor:error:", "@@:@^@" },
                { Device,
                    "newComputePipelineStateWithFunction:error:", "@@:@^@" },
                { Library, "newFunctionWithName:", "@@:@" },
                { Function, "name", "@@:" },
                { Function, "functionType", "Q@:" },
                { ComputeState, "maxTotalThreadsPerThreadgroup", "Q@:" },
                { Buffer, "contents", "^v@:" },
                { Buffer, "length", "Q@:" },
                { Buffer, "newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:",
                    "@@:@QQQ" },
                { Buffer,
                    "newTextureWithDescriptor:offset:bytesPerRow:", "@@:@QQ" },
                { Buffer, "setPurgeableState:", "Q@:Q" },
                { Texture, "setPurgeableState:", "Q@:Q" },
                { Texture, "pixelFormat", "Q@:" },
                { Texture, "width", "Q@:" },
                { Texture, "height", "Q@:" },
                { Texture, "depth", "Q@:" },
                { Texture, "arrayLength", "Q@:" },
                { Texture, "sampleCount", "Q@:" },
                { Texture, "textureType", "Q@:" },
                { Texture, "mipmapLevelCount", "Q@:" },
                { Texture, "iosurface", "^v@:" },
                { Texture, "buffer", "@@:" },
                { Texture, "bufferOffset", "Q@:" },
                { Texture, "bufferBytesPerRow", "Q@:" },
                { Texture, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:",
                    "v@:{MTLRegion={MTLOrigin=QQQ}{MTLSize=QQQ}}Q^vQ" },
                { Texture,
                    "replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:"
                    "bytesPerImage:",
                    "v@:{MTLRegion={MTLOrigin=QQQ}{MTLSize=QQQ}}QQ^vQQ" },
                { Texture, "getBytes:bytesPerRow:fromRegion:mipmapLevel:",
                    "v@:^vQ{MTLRegion={MTLOrigin=QQQ}{MTLSize=QQQ}}Q" },
                { Texture,
                    "getBytes:bytesPerRow:bytesPerImage:fromRegion:mipmapLevel:"
                    "slice:",
                    "v@:^vQQ{MTLRegion={MTLOrigin=QQQ}{MTLSize=QQQ}}QQ" },
                { Queue, "commandBuffer", "@@:" },
                { Queue, "setBackgroundGPUPriority:", "B@:Q" },
                { Queue, "setGPUPriority:", "B@:Q" },
                { Queue, "setCompletionQueue:", "v@:@" },
                { Queue, "setSubmissionQueue:", "v@:@" },
                { Queue, "commandBufferWithUnretainedReferences", "@@:" },
                { Queue, "insertDebugCaptureBoundary", "v@:" },
                { Commands, "commandQueue", "@@:" },
                { Commands, "renderCommandEncoderWithDescriptor:", "@@:@" },
                { Commands, "blitCommandEncoder", "@@:" },
                { Commands, "computeCommandEncoder", "@@:" },
                { Commands, "enqueue", "v@:" },
                { Commands, "commit", "v@:" },
                { Commands, "waitUntilScheduled", "v@:" },
                { Commands, "waitUntilCompleted", "v@:" },
                { Commands, "status", "Q@:" },
                { Commands, "error", "@@:" },
                { Commands, "presentDrawable:", "v@:@" },
                { Commands, "presentDrawable:atTime:", "v@:@d" },
                { Commands, "addScheduledHandler:", "v@:@?" },
                { Commands, "addCompletedHandler:", "v@:@?" },
                { Render, "setRenderPipelineState:", "v@:@" },
                { Render, "setDepthStencilState:", "v@:@" },
                { Render, "setViewport:", "v@:{MTLViewport=dddddd}" },
                { Render, "setScissorRect:", "v@:{MTLScissorRect=QQQQ}" },
                { Render, "setCullMode:", "v@:Q" },
                { Render, "setDepthBias:slopeScale:clamp:", "v@:fff" },
                { Render, "setTriangleFillMode:", "v@:Q" },
                { Render, "setFrontFacingWinding:", "v@:Q" },
                { Render, "setStencilReferenceValue:", "v@:I" },
                { Render, "setBlendColorRed:green:blue:alpha:", "v@:ffff" },
                { Render, "drawPrimitives:vertexStart:vertexCount:", "v@:QQQ" },
                { Render,
                    "drawPrimitives:vertexStart:vertexCount:instanceCount:",
                    "v@:QQQQ" },
                { Render,
                    "drawPrimitives:vertexStart:vertexCount:instanceCount:"
                    "baseInstance:",
                    "v@:QQQQQ" },
                { Render,
                    "drawIndexedPrimitives:indexCount:indexType:indexBuffer:"
                    "indexBufferOffset:",
                    "v@:QQQ@Q" },
                { Render,
                    "drawIndexedPrimitives:indexCount:indexType:indexBuffer:"
                    "indexBufferOffset:instanceCount:",
                    "v@:QQQ@QQ" },
                { Render,
                    "drawIndexedPrimitives:indexCount:indexType:indexBuffer:"
                    "indexBufferOffset:instanceCount:baseVertex:baseInstance:",
                    "v@:QQQ@QQqQ" },
                { Compute, "setComputePipelineState:", "v@:@" },
                { Compute, "setThreadgroupMemoryLength:atIndex:", "v@:QQ" },
                { Compute, "dispatchThreadgroups:threadsPerThreadgroup:",
                    "v@:{MTLSize=QQQ}{MTLSize=QQQ}" },
                { Blit, "fillBuffer:range:value:", "v@:@{_NSRange=QQ}C" },
                { Blit, "generateMipmapsForTexture:", "v@:@" },
                { Blit, "synchronizeResource:", "v@:@" },
                { Blit,
                    "copyFromBuffer:sourceOffset:toBuffer:destinationOffset:"
                    "size:",
                    "v@:@Q@QQ" },
                { Blit,
                    "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:"
                    "sourceSize:toTexture:destinationSlice:destinationLevel:"
                    "destinationOrigin:",
                    "v@:@QQ{MTLOrigin=QQQ}{MTLSize=QQQ}@QQ{MTLOrigin=QQQ}" },
                { Blit,
                    "copyFromBuffer:sourceOffset:sourceBytesPerRow:"
                    "sourceBytesPerImage:sourceSize:toTexture:destinationSlice:"
                    "destinationLevel:destinationOrigin:",
                    "v@:@QQQ{MTLSize=QQQ}@QQ{MTLOrigin=QQQ}" },
                { Blit,
                    "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:"
                    "sourceSize:toBuffer:destinationOffset:"
                    "destinationBytesPerRow:destinationBytesPerImage:",
                    "v@:@QQ{MTLOrigin=QQQ}{MTLSize=QQQ}@QQQ" },
                { Render, "setVertexBuffer:offset:atIndex:", "v@:@QQ" },
                { Render, "setVertexBytes:length:atIndex:", "v@:^vQQ" },
                { Render, "setVertexBufferOffset:atIndex:", "v@:QQ" },
                { Render, "setVertexTexture:atIndex:", "v@:@Q" },
                { Render, "setVertexSamplerState:atIndex:", "v@:@Q" },
                { Render, "setVertexBuffers:offsets:withRange:",
                    "v@:^@^Q{_NSRange=QQ}" },
                { Render,
                    "setVertexTextures:withRange:", "v@:^@{_NSRange=QQ}" },
                { Render,
                    "setVertexSamplerStates:withRange:", "v@:^@{_NSRange=QQ}" },
                { Render, "setFragmentBuffer:offset:atIndex:", "v@:@QQ" },
                { Render, "setFragmentBytes:length:atIndex:", "v@:^vQQ" },
                { Render, "setFragmentBufferOffset:atIndex:", "v@:QQ" },
                { Render, "setFragmentTexture:atIndex:", "v@:@Q" },
                { Render, "setFragmentTexture:atTextureIndex:samplerState:atSamplerIndex:",
                    "v@:@Q@Q" },
                { Render, "setFragmentSamplerState:atIndex:", "v@:@Q" },
                { Render, "setFragmentBuffers:offsets:withRange:",
                    "v@:^@^Q{_NSRange=QQ}" },
                { Render,
                    "setFragmentTextures:withRange:", "v@:^@{_NSRange=QQ}" },
                { Render, "setFragmentSamplerStates:withRange:",
                    "v@:^@{_NSRange=QQ}" },
                { Compute, "setBuffer:offset:atIndex:", "v@:@QQ" },
                { Compute, "setBytes:length:atIndex:", "v@:^vQQ" },
                { Compute, "setBufferOffset:atIndex:", "v@:QQ" },
                { Compute, "setTexture:atIndex:", "v@:@Q" },
                { Compute, "setSamplerState:atIndex:", "v@:@Q" },
                { Compute,
                    "setBuffers:offsets:withRange:", "v@:^@^Q{_NSRange=QQ}" },
                { Compute, "setTextures:withRange:", "v@:^@{_NSRange=QQ}" },
                { Compute,
                    "setSamplerStates:withRange:", "v@:^@{_NSRange=QQ}" },
            });
        return m;
    }();
    return table;
}

Task Arm64MetalBridge::Impl::sel(Frame& f, Name name)
{
    if (auto it = selectors.find(name); it != selectors.end())
        co_return it->second;
    auto value = co_await call(f, fn.register_name, intern(name));
    check(value);
    selectors.emplace(name, value);
    co_return value;
}
Task Arm64MetalBridge::Impl::send(Frame& f, Word receiver, Name name, Word a,
    Word b, Word c, std::optional<double> time)
{
    if (!receiver)
        co_return 0;
    auto selector = co_await sel(f, name);
    if (time)
        f.state.v[0][0] = std::bit_cast<Word>(*time);
    co_return co_await call(f, fn.send, receiver, selector, a, b, c);
}
Task Arm64MetalBridge::Impl::string(Frame& f, Name text)
{
    auto klass = co_await call(f, fn.get_class, intern("NSString"));
    co_return co_await send(f, klass, "stringWithUTF8String:", intern(text));
}
Task Arm64MetalBridge::Impl::error(Frame& f)
{
    auto domain = co_await string(f, "MTLCommandBufferErrorDomain");
    auto klass = co_await call(f, fn.get_class, intern("NSError"));
    co_return co_await send(
        f, klass, "errorWithDomain:code:userInfo:", domain, 1);
}
Task Arm64MetalBridge::Impl::initialize(Frame& f)
{
    nsobject = co_await call(f, fn.get_class, intern("NSObject"));
    check(nsobject);
    for (unsigned k = 0; k < Count; ++k) {
        auto name = intern(std::string("ILEMU_") + std::string(protocols[k]));
        auto& cls = classes[k];
        cls = co_await call(f, fn.get_class, name);
        if (cls)
            continue;
        cls = co_await call(f, fn.allocate_class, nsobject, name);
        check(cls);
        auto protocol = co_await call(f, fn.get_protocol, intern(protocols[k]));
        if (protocol)
            co_await call(f, fn.add_protocol, cls, protocol);
        size_t index = 0;
        for (auto method : methods()) {
            auto imp = gate + 12 + 4 * index++;
            if (method.kind != k)
                continue;
            auto selector = co_await sel(f, method.name);
            Word types = 0;
            if (protocol && fn.method_description) {
                // objc_method_description is a two-word aggregate in x0,x1.
                if (co_await call(
                        f, fn.method_description, protocol, selector, 1, 1))
                    types = f.state.x[1];
            }
            if (!types)
                types = intern(method.types);
            auto added =
                co_await call(f, fn.add_method, cls, selector, imp, types);
            check(added & 255);
        }
        co_await call(f, fn.register_class, cls);
    }
    registered = true;
    co_return 0;
}

Task Arm64MetalBridge::Impl::entry(Frame& f, bool copy)
{
    if (!denied && !host) {
        try {
            if (!renderer)
                renderer = shared_gles_renderer();
            if (renderer)
                host = renderer->metal_device();
        } catch (const std::exception&) {
            host.reset();
        }
    }
    if (host && !denied && !device) {
        if (initializing)
            co_return 0;
        initializing = f.thread;
        if (!registered)
            co_await initialize(f);
        device = co_await instance(f, make_object(Device));
        initializing.reset();
    }
    Word result = denied ? 0 : device;
    if (!copy)
        co_return result ? co_await call(f, fn.retain, result) : 0;
    auto array = co_await call(f, fn.get_class, intern("NSArray"));
    auto allocated = co_await send(f, array, "alloc");
    if (!result)
        co_return co_await send(f, allocated, "init");
    f.state.sp -= 16;
    write(memory, f.state.sp, result);
    co_return co_await send(
        f, allocated, "initWithObjects:count:", f.state.sp, 1);
}

Task Arm64MetalBridge::Impl::instance(Frame& f, Obj obj, bool owned)
{
    auto id = co_await call(f, fn.create_instance, classes[obj->kind]);
    check(id);
    objects.emplace(id, obj);
    if (obj->owner)
        co_await call(f, fn.retain, obj->owner);
    if (!owned)
        co_await send(f, id, "autorelease");
    co_return id;
}
Task Arm64MetalBridge::Impl::invoke(
    Frame& f, Word block, Word first, Word second)
{
    auto header = read<Block>(memory, block);
    co_await call(f, header.invoke, block, first, second);
    co_return 0;
}
Task Arm64MetalBridge::Impl::dealloc(Frame& f, Word id, Obj obj)
{
    objects.erase(id);
    if (obj) {
        if (obj->submission)
            co_await cleanup(f, *obj->submission);
        if (obj->deallocator)
            co_await invoke(f, obj->deallocator, obj->contents, obj->length);
        for (Word retained : { obj->owner, obj->label, obj->deallocator,
                 obj->submission_queue, obj->completion_queue,
                 obj->iosurface, obj->submission ? obj->submission->error : 0 })
            if (retained)
                co_await call(f, fn.release, retained);
    }
    auto selector = co_await sel(f, "dealloc");
    f.state.sp -= 16;
    write(memory, f.state.sp, std::array<Word, 2> { id, nsobject });
    co_await call(f, fn.send_super, f.state.sp, selector);
    co_return 0;
}

Task Arm64MetalBridge::Impl::run(Frame& f, size_t slot)
{
    if (slot < 3)
        co_return co_await entry(f, slot == 2);
    auto [kind, name, types] = methods()[slot - 3];
    const auto& x = f.original.x;
    auto id = x[0];
    if (name == "dealloc") {
        if (id == device)
            device = 0;
        co_return co_await dealloc(
            f, id, objects.contains(id) ? objects.at(id) : nullptr);
    }
    auto o = lookup(id, kind);
    if (name == "device")
        co_return device;
    if (name == "label")
        co_return o->label;
    if (name == "setLabel:") {
        auto label = co_await send(f, x[2], "copy");
        auto old = std::exchange(o->label, label);
        if (old)
            co_await call(f, fn.release, old);
        co_return 0;
    }
    if (name == "name")
        co_return co_await string(
            f, kind == Device ? renderer->name() : Name(o->function.name));
    if (name == "functionType")
        co_return 1 + static_cast<unsigned>(o->function.stage);
    if (kind == Device && !name.starts_with("new")) {
        // Compilation runs synchronously on the invoking thread.
        if (name == "compilerPropagatesThreadPriority:")
            co_return 0;
        const auto limits = device_limits(host->capabilities());
        if (name == "limits") {
            if (!limits_address) {
                constexpr auto page = AddressSpace64::user_page_size;
                const auto ptr =
                    memory
                        .allocate(page,
                            MemoryPermission::Read | MemoryPermission::Write)
                        .value_or(0);
                write(memory, ptr, limits);
                check(memory.protect(ptr, page, MemoryPermission::Read));
                limits_address = ptr;
            }
            co_return limits_address;
        }
        if (name == "maxColorAttachments")
            co_return limits.color_attachments;
        if (name == "maxFragmentTextures")
            co_return limits.fragment.textures;
        if (name == "maxFragmentSamplers")
            co_return limits.fragment.samplers;
        if (name == "maxTextureWidth2D" || name == "maxTextureHeight2D")
            co_return limits.width_2d;
        if (name == "minConstantBufferAlignmentBytes")
            co_return limits.constant_alignment;
        if (name == "linearTextureAlignmentBytes")
            co_return limits.linear_alignment;
        if (name == "iosurfaceTextureAlignmentBytes" ||
            name == "iosurfaceReadOnlyTextureAlignmentBytes")
            co_return limits.surface_alignment;
        if (name == "deviceLinearTextureAlignmentBytes" ||
            name == "deviceLinearReadOnlyTextureAlignmentBytes")
            co_return limits.device_alignment;
    }
    if (name == "setPurgeableState:") {
        if (x[2] < 2 || x[2] > 4)
            co_return o->purgeable;
        co_return std::exchange(o->purgeable, x[2]);
    }
    if (kind == Queue && name.starts_with("set")) {
        // The host queue has a fixed priority. Report unsupported requests
        // instead of claiming that a command buffer was reprioritized.
        if (name.ends_with("GPUPriority:"))
            co_return 0;
        auto& queue = name == "setSubmissionQueue:" ? o->submission_queue
                                                    : o->completion_queue;
        if (x[2])
            co_await call(f, fn.retain, x[2]);
        if (auto old = std::exchange(queue, x[2]))
            co_await call(f, fn.release, old);
        co_return 0;
    }
    if (name == "supportsFeatureSet:" ||
        name == "deviceOrFeatureProfileSupportsFeatureSet:")
        co_return !denied && x[2] == 0 && host->capabilities().supports_compute;
    // A capture boundary has no effect outside an active GPU capture.
    if (name == "insertDebugCaptureBoundary")
        co_return 0;
    if (kind == ComputeState)
        co_return host->capabilities().max_threads_per_group;
    if (kind == Buffer && !name.starts_with("new"))
        co_return name == "contents" ? o->contents : o->length;
    if (kind == Texture) {
        if (name == "width")
            co_return o->texture.width;
        if (name == "height")
            co_return o->texture.height;
        if (name == "pixelFormat")
            co_return o->format;
        if (name == "mipmapLevelCount")
            co_return o->texture.levels;
        if (name == "textureType")
            co_return 2;
        if (name == "iosurface")
            co_return o->iosurface;
        if (name == "buffer")
            co_return o->texture.linear ? o->owner : 0;
        if (name == "bufferOffset")
            co_return o->texture.linear ? o->texture.linear->offset : 0;
        if (name == "bufferBytesPerRow")
            co_return o->texture.linear ? o->texture.linear->pitch : 0;
        if (name.find(':') == Name::npos)
            co_return 1;
        if (!denied)
            transfer(f.original, name, *o);
        co_return 0;
    }
    if (kind == Commands)
        co_return co_await command(f, name, o);
    if (o->encoder) {
        try {
            co_return co_await encode(f, name, o);
        } catch (const std::exception&) {
            lookup(o->owner, Commands)->submission->invalid = true;
            co_return 0;
        }
    }
    Word out = name.ends_with("error:")
                   ? x[name.starts_with("newLibraryWithSource") ? 4 : 3]
                   : 0;
    if (out)
        write(memory, out, Word { });
    try {
        check(!denied);
        co_return co_await make(f, name, o);
    } catch (const std::exception&) {
    }
    if (out) {
        auto e = co_await error(f);
        write(memory, out, e);
    }
    co_return 0;
}
}
