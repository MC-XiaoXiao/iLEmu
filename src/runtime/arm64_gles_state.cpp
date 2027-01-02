// SPDX-License-Identifier: GPL-3.0-or-later
#include "arm64_host_gles.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "graphics/display.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace ilemu::runtime_detail {
namespace {
    constexpr std::uint32_t depth_test = 0xb71, stencil_test = 0xb90;
    constexpr std::uint32_t any_samples = 0x8c2f, conservative = 0x8d6a;
    bool compare(std::uint32_t value) { return value >= 0x200 && value <= 0x207; }
    bool stencil_op(std::uint32_t value)
    {
        return !value || value == 0x150a || (value >= 0x1e00 && value <= 0x1e03) ||
            value == 0x8507 || value == 0x8508;
    }
}

std::optional<bool> Arm64HostGles::Context::enabled(std::uint32_t cap) const
{
    switch (cap) {
    case gles_abi::blend: return blend_enabled;
    case gles_abi::scissor_test: return scissor;
    case gles_abi::dither: return dither_enabled;
    case depth_test: return raster.depth.test;
    case stencil_test: return raster.stencil_test;
    case gles_abi::cull_face: return raster.cull_enabled;
    case gles_abi::polygon_offset_fill: return polygon_offset;
    default: return {};
    }
}

void Arm64HostGles::state_gl(AddressSpace64& memory, Arm64State& cpu, Context& ctx,
    Gl op, std::uint32_t thread, Arm64DisplayResources& display)
{
    using namespace gles_abi;
    auto& group = sharegroups_.at(ctx.sharegroup);
    auto& state = ctx.raster;
    const auto u = [&](unsigned n) { return static_cast<std::uint32_t>(cpu.x[n]); };
    const auto i = [&](unsigned n) { return std::bit_cast<std::int32_t>(u(n)); };
    const auto f = [&](unsigned n) { return std::bit_cast<float>(static_cast<std::uint32_t>(cpu.v[n][0])); };
    const auto error = [&](std::uint32_t code) { set_error(ctx, code); };
    const auto put = [&](unsigned n, std::uint32_t value) {
        if (!memory.write32(cpu.x[n], value))
            error(invalid_operation);
    };
    const auto target = u(1);
    switch (op) {
    case Gl::GenBuffers:
    case Gl::GenVertexArraysOES:
    case Gl::GenQueriesEXT: {
        if (i(1) < 0)
            return error(invalid_value);
        if (!target)
            return;
        if (target > maximum_resource_bytes / 4 || !memory.accessible(cpu.x[2],
                std::uint64_t(target) * 4, MemoryPermission::Write))
            return error(invalid_operation);
        const auto generate = [&](auto& objects, auto& next) {
            for (std::uint32_t j = 0; j < target; ++j) {
                while (next && objects.contains(next))
                    ++next;
                if (!next)
                    return error(out_of_memory);
                objects.try_emplace(next);
                if (!memory.write32(cpu.x[2] + std::uint64_t(j) * 4, next)) {
                    objects.erase(next);
                    return error(invalid_operation);
                }
                ++next;
            }
        };
        if (op == Gl::GenBuffers)
            return generate(group.buffers, group.next_buffer);
        if (op == Gl::GenQueriesEXT)
            return generate(ctx.queries, ctx.next_query);
        return generate(ctx.vaos, ctx.next_vao);
    }
    case Gl::DeleteBuffers:
    case Gl::DeleteVertexArraysOES:
    case Gl::DeleteQueriesEXT:
        if (i(1) < 0)
            return error(invalid_value);
        if (target && !memory.accessible(cpu.x[2], std::uint64_t(target) * 4, MemoryPermission::Read))
            return error(invalid_operation);
        for (std::uint32_t j = 0; j < target; ++j) {
            const auto name = memory.read32(cpu.x[2] + std::uint64_t(j) * 4);
            if (!name)
                return error(invalid_operation);
            if (!*name)
                continue;
            if (op == Gl::DeleteVertexArraysOES) {
                if (ctx.vao_name == *name)
                    ctx.vao_name = 0;
                ctx.vaos.erase(*name);
            } else if (op == Gl::DeleteQueriesEXT) {
                if (*name == ctx.active_query)
                    ctx.active_query = 0;
                ctx.queries.erase(*name);
            } else {
                const auto old = group.buffers.extract(*name);
                if (!old || !old.mapped())
                    continue;
                if (ctx.array == old.mapped())
                    ctx.array.reset();
                auto& vao = ctx.vao();
                if (vao.elements == old.mapped())
                    vao.elements.reset();
                for (auto& vertex : vao.vertices)
                    if (vertex.buffer == old.mapped()) {
                        vertex.buffer.reset();
                        vertex.address = 0;
                    }
            }
        }
        return;
    case Gl::BindVertexArrayOES:
        if (target && !ctx.vaos.contains(target))
            return error(invalid_operation);
        ctx.vao_name = target;
        ctx.vao().bound = true;
        return;
    case Gl::IsVertexArrayOES:
        cpu.x[0] = ctx.vaos.contains(target) && ctx.vaos.at(target).bound;
        return;
    case Gl::IsBuffer:
        cpu.x[0] = group.buffers.contains(target) && group.buffers.at(target);
        return;
    case Gl::EnableClientState:
        // Voice Memos also enables the programmable position attribute.
        if (target != vertex_array && target != 0x8075 && target != 0x8076 && target != 0x8078)
            error(invalid_enum);
        return;
    case Gl::BindBuffer:
    case Gl::BufferData:
    case Gl::BufferSubData:
    case Gl::GetBufferParameteriv: {
        if (target != array_buffer && target != element_array_buffer)
            return error(invalid_enum);
        auto& buf = target == array_buffer ? ctx.array : ctx.vao().elements;
        if (op == Gl::BindBuffer) {
            if (!u(2)) {
                buf.reset();
                return;
            }
            auto& object = group.buffers[u(2)];
            if (!object) {
                object = std::make_shared<Buffer>();
                object->name = u(2);
            }
            buf = object;
            return;
        }
        if (!buf)
            return error(invalid_operation);
        if (op == Gl::GetBufferParameteriv) {
            switch (u(2)) {
            case buffer_size: return put(3, static_cast<std::uint32_t>(buf->bytes.size()));
            case buffer_usage: return put(3, buf->usage);
            case buffer_mapped_oes: return put(3, 0);
            case buffer_access_oes: return put(3, 0x88b9);
            default: return error(invalid_enum);
            }
        }
        const bool replace = op == Gl::BufferData;
        const auto offset = replace ? 0 : cpu.x[2];
        const auto size = cpu.x[replace ? 2 : 3];
        const auto data = cpu.x[replace ? 3 : 4];
        if (size > INT64_MAX || offset > INT64_MAX || (!replace &&
                (offset > buf->bytes.size() || size > buf->bytes.size() - offset)))
            return error(invalid_value);
        if (replace && u(4) != stream_draw && u(4) != static_draw && u(4) != dynamic_draw)
            return error(invalid_enum);
        if (size > maximum_resource_bytes)
            return error(out_of_memory);
        std::vector<std::byte> staged(size);
        if (size && (data || !replace) && (!data || !memory.copy_out(data, staged)))
            return error(invalid_operation);
        if (replace) {
            buf->bytes.swap(staged);
            buf->usage = u(4);
        } else if (size) {
            std::memcpy(buf->bytes.data() + offset, staged.data(), size);
        }
        return;
    }
    case Gl::BlendEquation:
    case Gl::BlendEquationSeparate: {
        const auto valid = [](auto v) {
            return v == func_add || v == func_subtract || v == func_reverse_subtract;
        };
        const auto a = op == Gl::BlendEquation ? target : u(2);
        if (!valid(target) || !valid(a))
            return error(invalid_enum);
        state.blend_equation_rgb = target;
        state.blend_equation_alpha = a;
        return;
    }
    case Gl::DepthFunc:
        if (!compare(target))
            return error(invalid_enum);
        state.depth.function = target;
        return;
    case Gl::CullFace:
        if (target < 0x404 || (target > 0x405 && target != 0x408))
            return error(invalid_enum);
        state.cull_mode = target;
        return;
    case Gl::FrontFace:
        if (target != 0x900 && target != 0x901)
            return error(invalid_enum);
        state.front_face = target;
        return;
    case Gl::LineWidth:
        if (!(f(0) > 0))
            return error(invalid_value);
        state.line_width = f(0);
        return;
    case Gl::PolygonOffset:
        state.polygon_factor = f(0);
        state.polygon_units = f(1);
        return;
    case Gl::StencilFunc:
    case Gl::StencilOp:
    case Gl::StencilFuncSeparate:
    case Gl::StencilOpSeparate: {
        const bool separate = op == Gl::StencilFuncSeparate || op == Gl::StencilOpSeparate;
        const auto face = separate ? target : 0x408U;
        if (face != 0x404 && face != 0x405 && face != 0x408)
            return error(invalid_enum);
        const auto first = separate ? 2U : 1U;
        const auto a = u(first), b = u(first + 1), c = u(first + 2);
        if (op == Gl::StencilFunc || op == Gl::StencilFuncSeparate) {
            if (!compare(a))
                return error(invalid_enum);
            const auto ref = std::clamp(i(first + 1), 0, 255);
            if (face != 0x405) {
                state.stencil_func_front = a;
                state.stencil_ref_front = ref;
                state.stencil_value_mask_front = c;
            }
            if (face != 0x404) {
                state.stencil_func_back = a;
                state.stencil_ref_back = ref;
                state.stencil_value_mask_back = c;
            }
        } else {
            if (!stencil_op(a) || !stencil_op(b) || !stencil_op(c))
                return error(invalid_enum);
            if (face != 0x405) {
                state.stencil_fail_front = a;
                state.stencil_zfail_front = b;
                state.stencil_zpass_front = c;
            }
            if (face != 0x404) {
                state.stencil_fail_back = a;
                state.stencil_zfail_back = b;
                state.stencil_zpass_back = c;
            }
        }
        return;
    }
    case Gl::GetBooleanv:
    case Gl::GetFloatv:
        return get_integerv(memory, ctx, target, cpu.x[2], op);
    case Gl::IsEnabled: {
        const auto value = ctx.enabled(target);
        cpu.x[0] = value.value_or(false);
        if (!value)
            error(invalid_enum);
        return;
    }
    case Gl::GetVertexAttribPointerv:
    case Gl::GetVertexAttribiv: {
        if (target >= ctx.constants.size())
            return error(invalid_value);
        const auto& v = ctx.vao().vertices[target];
        if (op == Gl::GetVertexAttribPointerv) {
            if (u(2) != 0x8645)
                return error(invalid_enum);
            if (!memory.write64(cpu.x[3], v.address))
                error(invalid_operation);
            return;
        }
        switch (u(2)) {
        case 0x8622: return put(3, v.enabled);
        case 0x8623: return put(3, v.size);
        case 0x8624: return put(3, v.stride);
        case 0x8625: return put(3, v.type);
        case 0x886a: return put(3, v.normalized);
        case 0x889f: return put(3, v.buffer ? v.buffer->name : 0);
        case 0x8626: {
            std::array<std::int32_t, 4> values;
            std::ranges::transform(ctx.constants[target], values.begin(), [](float x) {
                return std::isnan(x) ? 0 : static_cast<std::int32_t>(std::clamp(std::round(double(x)), double(INT32_MIN), double(INT32_MAX)));
            });
            if (!memory.write(cpu.x[3], std::as_bytes(std::span { values })))
                error(invalid_operation);
            return;
        }
        default: return error(invalid_enum);
        }
    }
    case Gl::TexParameterf: {
        const auto slot = texture_binding(target);
        if (!slot)
            return error(invalid_enum);
        auto& texture = ctx.bindings()[*slot];
        if (!texture)
            return error(invalid_operation);
        if (u(2) == texture_max_anisotropy) {
            if (!(f(0) >= 1))
                return error(invalid_value);
            texture->sampler.max_anisotropy = f(0);
        } else if (f(0) >= 0 && f(0) < 65536) {
            set_texture_parameter(ctx, *texture, u(2), static_cast<std::uint32_t>(f(0)));
        } else {
            error(invalid_enum);
        }
        return;
    }
    case Gl::GetFramebufferAttachmentParameteriv:
    case Gl::DiscardFramebufferEXT: {
        if (target != framebuffer && target != read_framebuffer_apple && target != draw_framebuffer_apple)
            return error(invalid_enum);
        const auto fb = ctx.framebuffers.find(target == read_framebuffer_apple ? ctx.read_framebuffer : ctx.framebuffer);
        if (op == Gl::DiscardFramebufferEXT) {
            if (i(2) < 0)
                return error(invalid_value);
            for (std::uint32_t j = 0; j < u(2); ++j) {
                const auto a = memory.read32(cpu.x[3] + std::uint64_t(j) * 4);
                if (!a || (*a != color_attachment0 && *a != depth_attachment && *a != stencil_attachment &&
                        *a != 0x1800 && *a != 0x1801 && *a != 0x1802))
                    return error(invalid_enum);
            }
            return; // Discard is an optimization hint.
        }
        if (fb == ctx.framebuffers.end())
            return error(invalid_operation);
        if (u(2) != color_attachment0 && u(2) != depth_attachment && u(2) != stencil_attachment)
            return error(invalid_enum);
        const auto& frame = fb->second;
        const auto& rb = u(2) == depth_attachment ? frame.depth : u(2) == stencil_attachment ? frame.stencil : frame.color;
        const auto tex = u(2) == color_attachment0 ? frame.color_texture : nullptr;
        switch (u(3)) {
        case 0x8cd0: return put(4, tex ? 0x1702U : rb ? renderbuffer : 0);
        case 0x8cd1:
            if (tex)
                return put(4, tex->name);
            for (const auto& [name, object] : group.renderbuffers)
                if (object == rb)
                    return put(4, name);
            return put(4, 0);
        case 0x8cd2:
        case 0x8cd3:
            if (!tex)
                return error(invalid_enum);
            return put(4, 0);
        default: return error(invalid_enum);
        }
    }
    case Gl::ResolveMultisampleFramebufferAPPLE: {
        const auto read = ctx.framebuffers.find(ctx.read_framebuffer);
        const auto write = ctx.framebuffers.find(ctx.framebuffer);
        if (read == ctx.framebuffers.end() || write == ctx.framebuffers.end())
            return error(invalid_framebuffer_operation);
        const auto src = read->second.color_storage(), dst = write->second.color_storage();
        if (!src || !dst || !src->has_color() || !dst->has_color() ||
            src->width != dst->width || src->height != dst->height)
            return error(invalid_framebuffer_operation);
        if (src == dst)
            return;
        if (wait_for_image(ctx, thread, src) || (dst->iosurface && wait_before_surface_write(ctx, thread, dst)) ||
            wait_for_image(ctx, thread, dst))
            return;
        DisplayFrame frame;
        if (src->iosurface) {
            auto pixels = SurfaceStore::read_shared_argb(*src->iosurface);
            if (!pixels)
                return record_gpu_failure(ctx);
            frame.pixels = std::move(*pixels);
        } else if (!renderer_->read_surface(*src->target, frame)) {
            return record_gpu_failure(ctx);
        }
        if (src->inverted_vertical != dst->inverted_vertical)
            for (std::size_t y = 0; y < dst->height / 2; ++y)
                std::swap_ranges(frame.pixels.data() + y * dst->width,
                    frame.pixels.data() + (y + 1) * dst->width,
                    frame.pixels.data() + (dst->height - 1 - y) * dst->width);
        if (dst->iosurface) {
            if (!display.write_retained_surface_argb(*dst->iosurface, frame.pixels, { 0, 0, dst->width, dst->height }))
                return record_gpu_failure(ctx);
        } else {
            dst->target->replace_cpu(std::move(frame.pixels));
        }
        dst->private_writer.reset();
        return;
    }
    case Gl::IsQueryEXT:
        cpu.x[0] = ctx.queries.contains(target) && ctx.queries.at(target).target;
        return;
    case Gl::BeginQueryEXT:
    case Gl::EndQueryEXT:
    case Gl::GetQueryivEXT: {
        if (target != any_samples && target != conservative)
            return error(invalid_enum);
        if (op == Gl::GetQueryivEXT) {
            if (u(2) != 0x8865)
                return error(invalid_enum);
            return put(3, ctx.active_query);
        }
        if (!group.limits || !group.limits->occlusion_query)
            return error(invalid_operation);
        if (op == Gl::BeginQueryEXT) {
            auto query = ctx.queries.find(u(2));
            if (ctx.active_query || query == ctx.queries.end() ||
                (query->second.target && query->second.target != target))
                return error(invalid_operation);
            query->second = { target, std::make_shared<std::atomic<bool>>(false), {} };
            ctx.active_query = u(2);
        } else {
            if (!ctx.active_query || ctx.queries.at(ctx.active_query).target != target)
                return error(invalid_operation);
            auto ticket = enqueue_render_completion(ctx);
            if (!ticket) {
                wait_for_program(thread, ctx, [] { return gles_host_work_capacity(0); });
                host_call_->retry_instruction = true;
                return;
            }
            ctx.queries.at(ctx.active_query).completion = ticket->completion();
            ctx.active_query = 0;
        }
        return;
    }
    case Gl::GetQueryObjectuivEXT: {
        const auto it = ctx.queries.find(target);
        if (it == ctx.queries.end() || !it->second.completion || target == ctx.active_query)
            return error(invalid_operation);
        const auto& q = it->second;
        if (u(2) == 0x8867)
            return put(3, q.completion->ready());
        if (u(2) != 0x8866)
            return error(invalid_enum);
        if (!q.completion->ready()) {
            wait_for_program(thread, ctx, [done = q.completion] { return done->ready(); });
            host_call_->blocked_on = q.completion;
            host_call_->retry_instruction = true;
            return;
        }
        if (!q.completion->succeeded())
            return record_gpu_failure(ctx);
        return put(3, q.passed->load());
    }
    case Gl::GetObjectLabelEXT: {
        if (i(3) < 0)
            return error(invalid_value);
        const auto found = ctx.labels.find({ target, u(2) });
        const std::string_view label = found == ctx.labels.end() ? std::string_view {} : found->second;
        const auto size = std::min<std::size_t>(label.size(), u(3) ? u(3) - 1 : 0);
        if (cpu.x[4])
            put(4, static_cast<std::uint32_t>(size));
        if (u(3) && (!memory.write(cpu.x[5], std::as_bytes(std::span { label }.first(size))) ||
                !memory.write8(cpu.x[5] + size, 0)))
            return error(invalid_operation);
        return;
    }
    case Gl::LabelObjectEXT:
    case Gl::PushGroupMarkerEXT:
    case Gl::InsertEventMarkerEXT: {
        const unsigned n = op == Gl::LabelObjectEXT ? 3 : 1;
        const auto ptr = cpu.x[n + 1];
        if (i(n) < 0 || u(n) > 65536)
            return error(invalid_value);
        std::string label;
        if (u(n)) {
            label.resize(u(n));
            if (!memory.copy_out(ptr, std::as_writable_bytes(std::span { label })))
                return error(invalid_value);
        } else if (ptr) {
            auto text = memory.read_c_string(ptr, 65536);
            if (!text)
                return error(invalid_value);
            label = std::move(*text);
        }
        if (op == Gl::LabelObjectEXT)
            ctx.labels.insert_or_assign({ target, u(2) }, std::move(label));
        else if (op == Gl::PushGroupMarkerEXT)
            ctx.debug_groups.push_back(std::move(label));
        return;
    }
    case Gl::PopGroupMarkerEXT:
        if (!ctx.debug_groups.empty())
            ctx.debug_groups.pop_back();
        return;
    default: return error(invalid_operation);
    }
}
} // namespace ilemu::runtime_detail
