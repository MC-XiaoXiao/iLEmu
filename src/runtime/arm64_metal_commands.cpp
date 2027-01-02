// SPDX-License-Identifier: MPL-2.0
#include "arm64_metal_internal.hpp"
#include "foundation/output.hpp"
#include <algorithm>
#include <bit>

namespace ilemu {
using namespace metal_runtime;
namespace {
    MetalSize size(MTLSize value)
    {
        return { narrow(value.width), narrow(value.height),
            narrow(value.depth) };
    }
    MetalRegion region(MTLOrigin origin, MTLSize extent, Word level)
    {
        check(!origin.z && extent.depth == 1);
        return { narrow(origin.x), narrow(origin.y), narrow(extent.width),
            narrow(extent.height), narrow(level) };
    }
}

Task Arm64MetalBridge::Impl::pin(Frame& f, Submission& s, Word id, Kind kind)
{
    if (!id)
        co_return 0;
    auto obj = lookup(id, kind);
    if (s.resources.insert(id).second)
        co_await call(f, fn.retain, id);
    co_return obj->handle;
}
Task Arm64MetalBridge::Impl::cleanup(Frame& f, Submission& s)
{
    for (auto id : s.resources)
        co_await call(f, fn.release, id);
    for (auto id : s.scheduled)
        co_await call(f, fn.release, id);
    for (auto id : s.completed)
        co_await call(f, fn.release, id);
    for (auto p : s.presentations)
        co_await call(f, fn.release, p.drawable);
    s.resources.clear();
    s.scheduled.clear();
    s.completed.clear();
    s.presentations.clear();
    s.list = { };
    co_return 0;
}

Task Arm64MetalBridge::Impl::commit(Frame& f, Word id, Submission& s)
{
    check(s.status < 2);
    s.committing_thread = f.thread;
    struct CommitGuard {
        Submission& s;
        ~CommitGuard()
        {
            if (s.status < 4) {
                s.invalid = true;
                s.status = 5;
            }
            s.committing_thread.reset();
        }
    } guard { s };
    s.status = 2;
    co_await call(f, fn.retain, id);
    s.status = 3;
    for (auto block : s.scheduled)
        co_await invoke(f, block, id);
    try {
        check(!denied && !s.active && !s.invalid);
        for (auto p : s.presentations)
            if (auto t = lookup(p.texture, Texture); t->surface)
                s.list.present(t->handle);
        std::map<std::shared_ptr<Surface>, Word> images;
        std::set<Word> buffers;
        for (auto ref : s.resources) {
            auto o = objects.at(ref);
            if (o->kind == Buffer)
                buffers.insert(ref);
            if (o->texture.linear)
                buffers.insert(o->owner);
            if (o->surface && !images.contains(o->surface)) {
                auto surface = o->surface;
                surface->upload();
                surface->image->current = false;
                images.emplace(
                    surface, surface->image->surface->gpu_generation());
            }
        }
        for (auto ref : buffers)
            objects.at(ref)->sync(memory, true);
        auto result = host->submit(s.list);
        check(host->wait_completed(result), "Metal submission failed");
        for (auto ref : buffers)
            objects.at(ref)->sync(memory, false);
        for (auto& [surface, previous] : images) {
            if (previous != surface->image->surface->gpu_generation())
                surface->publish(*display);
            else
                surface->image->current = surface->generation.has_value();
        }
        // Report an actual completed draw, not just a device capability probe.
        if (output && !reported_render) {
            size_t draws = 0;
            for (const auto& command : s.list)
                if (const auto* pass = std::get_if<MetalRenderPass>(&command))
                    for (const auto& draw : pass->draws)
                        if (draw.count && draw.instances)
                            ++draws;
            if (draws) {
                reported_render = true;
                output->marker("[metal] ARM64 render completed pid=" +
                               std::to_string(pid) +
                               " draws=" + std::to_string(draws));
            }
        }
    } catch (const std::exception&) {
        s.invalid = true;
    }
    if (s.invalid) {
        auto e = co_await error(f);
        if (e)
            s.error = co_await call(f, fn.retain, e);
        s.status = 5;
    } else {
        for (auto p : s.presentations)
            co_await send(f, p.drawable, p.time ? "presentAtTime:" : "present",
                0, 0, 0, p.time);
        s.status = 4;
    }
    for (auto block : s.completed)
        co_await invoke(f, block, id);
    s.committing_thread.reset();
    co_await cleanup(f, s);
    co_await call(f, fn.release, id);
    co_return 0;
}

Task Arm64MetalBridge::Impl::command(Frame& f, Name name, Obj o)
{
    auto& s = *o->submission;
    const auto& x = f.original.x;
    if (name == "status")
        co_return s.status;
    if (name == "error")
        co_return s.error;
    if (name == "commandQueue")
        co_return o->owner;
    // Another thread may enter a wait while commit is in a guest block.
    // Revisit the IMP on its next slice instead of blocking the scheduler.
    if (name.starts_with("waitUntil")) {
        bool completed = name == "waitUntilCompleted";
        if (s.committing_thread != f.thread)
            f.retry = completed
                          ? s.status < 4 || s.committing_thread.has_value()
                          : s.status < 3;
        co_return 0;
    }
    if (name == "commit")
        co_return co_await commit(f, x[0], s);
    check(s.status < 2);
    if (name == "enqueue") {
        s.status = 1;
        co_return 0;
    }
    if (name.starts_with("add")) {
        auto block = co_await send(f, x[2], "copy");
        check(block);
        (name == "addScheduledHandler:" ? s.scheduled : s.completed)
            .push_back(block);
        co_return 0;
    }
    if (name.starts_with("presentDrawable")) {
        auto texture = co_await send(f, x[2], "texture");
        check(texture);
        co_await pin(f, s, texture, Texture);
        co_await call(f, fn.retain, x[2]);
        Presentation p { x[2], texture, { } };
        if (name.ends_with("atTime:"))
            p.time = fp(f.original);
        s.presentations.push_back(p);
        co_return 0;
    }
    check(!s.active);
    auto kind = name.starts_with("render")    ? Render
                : name.starts_with("compute") ? Compute
                                              : Blit;
    auto encoder = make_object(kind);
    encoder->encoder = std::make_unique<Encoder>();
    encoder->owner = x[0];
    if (kind == Render)
        co_await render_pass(f, x[2], encoder);
    s.active = co_await instance(f, encoder, false);
    co_return s.active;
}

Task Arm64MetalBridge::Impl::render_pass(Frame& f, Word desc, Obj encoder)
{
    auto& s = *lookup(encoder->owner, Commands)->submission;
    auto& pass = encoder->encoder->pass;
    auto colors = co_await send(f, desc, "colorAttachments");
    auto count = std::min(8u, host->capabilities().max_color_attachments);
    for (unsigned i = 0; i < count + 2; ++i) {
        Word attachment;
        if (i < count)
            attachment =
                co_await send(f, colors, "objectAtIndexedSubscript:", i);
        else
            attachment = co_await send(
                f, desc, i == count ? "depthAttachment" : "stencilAttachment");
        auto texture = co_await send(f, attachment, "texture");
        if (!texture)
            continue;
        MetalAttachment a;
        a.texture = co_await pin(f, s, texture, Texture);
        auto load = co_await send(f, attachment, "loadAction");
        auto store = co_await send(f, attachment, "storeAction");
        check(load <= 2 && store <= 1);
        a.load = MetalLoad(load);
        a.store = MetalStore(store);
        if (i < count) {
            check(i == pass.colors.size());
            if (a.load == MetalLoad::Clear) {
                co_await send(f, attachment, "clearColor");
                auto c = clear_color(f.state);
                a.clear = { float(c.red), float(c.green), float(c.blue),
                    float(c.alpha) };
            }
            pass.colors.push_back(a);
        } else if (i == count) {
            co_await send(f, attachment, "clearDepth");
            a.clear_depth = float(fp(f.state));
            pass.depth_stencil = a;
        } else {
            if (!pass.depth_stencil)
                pass.depth_stencil = a;
            check(pass.depth_stencil->texture == a.texture);
            pass.depth_stencil->clear_stencil =
                uint32_t(co_await send(f, attachment, "clearStencil"));
        }
    }
    check(!pass.colors.empty() || pass.depth_stencil.has_value());
    co_return 0;
}

Task Arm64MetalBridge::Impl::encode(Frame& f, Name name, Obj o)
{
    auto& s = *lookup(o->owner, Commands)->submission;
    auto& e = *o->encoder;
    auto& draw = e.draw;
    const auto& state = f.original;
    const auto& x = state.x;
    auto arg = [&](size_t i) { return argument(memory, state, i); };
    auto scalar = [&](size_t i) {
        return std::bit_cast<float>(uint32_t(state.v[i][0]));
    };
    check(!e.ended && s.status < 2 && s.active == x[0]);
    if (name == "endEncoding") {
        if (o->kind == Render)
            s.list.render(std::move(e.pass));
        s.active = 0;
        e.ended = true;
    } else if (name == "setRenderPipelineState:")
        draw.pipeline = co_await pin(f, s, x[2], RenderState);
    else if (name == "setComputePipelineState:") {
        e.compute_state = x[2];
        co_await pin(f, s, x[2], ComputeState);
    } else if (name == "setDepthStencilState:")
        draw.depth_stencil = co_await pin(f, s, x[2], Depth);
    else if (name == "setStencilReferenceValue:")
        draw.stencil_reference = uint32_t(x[2]);
    else if (name == "setBlendColorRed:green:blue:alpha:") {
        for (size_t i = 0; i < draw.blend_color.size(); ++i)
            draw.blend_color[i] = scalar(i);
    } else if (name == "setDepthBias:slopeScale:clamp:") {
        draw.depth_bias = { scalar(0), scalar(1), scalar(2) };
    } else if (name == "setTriangleFillMode:") {
        check(x[2] <= 1);
        draw.fill = MetalTriangleFill(x[2]);
    } else if (name == "setViewport:") {
        auto v = indirect<MTLViewport>(memory, state);
        draw.viewport = MetalViewport { float(v.originX), float(v.originY),
            float(v.width), float(v.height), float(v.znear), float(v.zfar) };
    } else if (name == "setScissorRect:") {
        auto r = indirect<MTLScissorRect>(memory, state);
        draw.scissor = MetalScissor { narrow(r.x), narrow(r.y), narrow(r.width),
            narrow(r.height) };
    } else if (name == "setCullMode:") {
        check(x[2] <= 2);
        draw.cull = MetalCull(x[2]);
    } else if (name == "setFrontFacingWinding:") {
        check(x[2] <= 1);
        draw.winding = MetalWinding(x[2]);
    } else if (name == "setFragmentTexture:atTextureIndex:samplerState:atSamplerIndex:") {
        draw.fragment.textures.at(x[3]) = co_await pin(f, s, x[2], Texture);
        draw.fragment.samplers.at(x[5]) = co_await pin(f, s, x[4], Sampler);
    } else if (name.starts_with("draw")) {
        check(x[2] <= 4);
        auto d = draw;
        d.primitive = MetalPrimitive(x[2]);
        bool indexed = name.starts_with("drawIndexed");
        if (name.find("instanceCount:") != Name::npos)
            d.instances = narrow(x[indexed ? 7 : 5]);
        if (name.ends_with("baseInstance:"))
            d.base_instance = narrow(arg(indexed ? 9 : 6));
        if (indexed) {
            d.count = narrow(x[3]);
            check(x[4] <= 1 && x[5]);
            if (name.ends_with("baseInstance:"))
                d.base_vertex = int32_t(arg(8));
            auto buffer = co_await pin(f, s, x[5], Buffer);
            e.pass.draw_indexed_primitives(
                std::move(d), buffer, x[6], x[4] == 1);
        } else {
            d.first = narrow(x[3]);
            d.count = narrow(x[4]);
            e.pass.draw_primitives(std::move(d));
        }
    } else if (name == "setThreadgroupMemoryLength:atIndex:") {
        e.threadgroup_lengths.at(x[3]) = x[2];
    } else if (name.starts_with("dispatch")) {
        e.dispatch.pipeline = lookup(e.compute_state, ComputeState)
                                  ->specialize(e.threadgroup_lengths);
        e.dispatch.groups = size(indirect<MTLSize>(memory, state));
        e.dispatch.threads_per_group =
            size(indirect<MTLSize>(memory, state, 3));
        s.list.dispatch_threadgroups(e.dispatch);
    } else if (o->kind == Blit) {
        if (name == "synchronizeResource:") {
            auto k = objects.at(x[2])->kind;
            check(k == Buffer || k == Texture);
            co_await pin(f, s, x[2], k);
        } else if (name == "generateMipmapsForTexture:") {
            auto t = co_await pin(f, s, x[2], Texture);
            s.list.generate_mipmaps(t);
        } else if (name.starts_with("fillBuffer:")) {
            auto r = range(state, 3);
            auto b = co_await pin(f, s, x[2], Buffer);
            s.list.fill_buffer({ b, r.location, r.length, uint8_t(x[5]) });
        } else if (name.starts_with("copyFromBuffer:sourceOffset:toBuffer:")) {
            auto src = co_await pin(f, s, x[2], Buffer);
            auto dst = co_await pin(f, s, x[4], Buffer);
            s.list.copy_buffer_to_buffer({ src, dst, x[3], x[5], x[6] });
        } else {
            bool buffer_src = name.starts_with("copyFromBuffer:");
            bool buffer_dst = name.find(":toBuffer:") != Name::npos;
            auto src = co_await pin(f, s, x[2], buffer_src ? Buffer : Texture);
            auto dst = co_await pin(f, s, x[7], buffer_dst ? Buffer : Texture);
            auto extent = indirect<MTLSize>(memory, state, 6);
            if (!buffer_src)
                check(!x[3]);
            if (!buffer_dst)
                check(!arg(8));
            auto r =
                region(indirect<MTLOrigin>(memory, state, buffer_src ? 10 : 5),
                    extent, buffer_src ? arg(9) : x[4]);
            if (buffer_src)
                s.list.copy_buffer_to_texture(
                    { src, dst, x[3], narrow(x[4]), r });
            else if (buffer_dst)
                s.list.copy_texture_to_buffer(
                    { dst, src, arg(8), narrow(arg(9)), r });
            else {
                auto dst_origin = indirect<MTLOrigin>(memory, state, 10);
                check(!dst_origin.z);
                s.list.copy_texture_to_texture(
                    { src, dst, r, narrow(dst_origin.x), narrow(dst_origin.y),
                        narrow(arg(9)) });
            }
        }
    } else {
        auto& b = o->kind == Compute              ? e.dispatch.bindings
                  : name.starts_with("setVertex") ? draw.vertex
                                                  : draw.fragment;
        if (name.ends_with("Bytes:length:atIndex:")) {
            check(x[3] <= 4096);
            b.set_bytes(narrow(x[4]), bytes(x[2], x[3]));
        } else if (name.ends_with("BufferOffset:atIndex:")) {
            auto& binding = b.buffers.at(x[3]);
            check(binding.buffer);
            binding.offset = x[2];
        } else {
            bool bulk = name.ends_with("withRange:");
            auto kind = name.find("Texture") != Name::npos   ? Texture
                        : name.find("Sampler") != Name::npos ? Sampler
                                                             : Buffer;
            size_t slot = kind == Buffer ? 4 : 3;
            auto r = bulk ? range(state, slot) : NSRange { x[slot], 1 };
            Word limit = kind == Buffer    ? b.buffers.size()
                         : kind == Texture ? b.textures.size()
                                           : b.samplers.size();
            check(r.location <= limit && r.length <= limit - r.location);
            for (Word i = 0; i < r.length; ++i) {
                auto index = narrow(r.location + i);
                auto ref = bulk ? read<Word>(memory, x[2] + 8 * i) : x[2];
                auto handle = co_await pin(f, s, ref, kind);
                if (kind == Buffer)
                    b.set_buffer(index, handle,
                        bulk ? read<Word>(memory, x[3] + 8 * i) : x[3]);
                else if (kind == Texture)
                    b.textures.at(index) = handle;
                else
                    b.samplers.at(index) = handle;
            }
        }
    }
    co_return 0;
}
}
