// SPDX-License-Identifier: MPL-2.0

#include "metal_ir.hpp"
#include <algorithm>

namespace ilemu {
using namespace metal;
MetalRenderPipeline MetalShaderTranslator::link_render_pipeline(
    const MetalFunction& v, const MetalFunction& f) const
{
    check(
        v.stage == Stage::Vertex && f.stage == Stage::Fragment && v.ir && f.ir,
        "render stage mismatch");
    // AIR identifies stage variables by semantic, not their order in
    // the argument list. Specialized fragments can use just a subset.
    std::map<std::string, Id> remap;
    for (auto& input : f.inputs) {
        auto output =
            std::ranges::find_if(v.outputs, [&](const auto& candidate) {
                return input.semantic.empty()
                           ? input.location == candidate.location
                           : input.semantic == candidate.semantic;
            });
        check(output != v.outputs.end() && input.type == output->type,
            "varying mismatch");
        if (output->location != input.location)
            remap.emplace(input.semantic, output->location);
    }
    if (!remap.empty()) {
        auto fragment = *f.ir;
        for (auto& op : fragment.code)
            if (op.op == Op::Input && remap.contains(op.name))
                op.value = remap.at(op.name);
        return { v, translate(std::move(fragment)) };
    }
    return { v, f };
}
MetalComputePipeline MetalShaderTranslator::link_compute_pipeline(
    const MetalFunction& k) const
{
    check(k.stage == Stage::Compute && k.ir, "expected kernel");
    return { k };
}
void MetalIR::verify_resources()
{
    // Vulkan requires NonWritable for read-only storage in graphics stages
    // without storesAndAtomics. Follow access chains back to their binding.
    Words roots(code.size() + 1);
    std::vector<bool> written(code.size() + 1);
    for (Id i = 1; i <= code.size(); ++i) {
        auto& op = code[i - 1];
        switch (op.op) {
        case Op::Resource:
            roots[i] = i;
            break;
        case Op::Access:
            check(type(op.args.at(1)) == u32 || type(op.args.at(1)) == i32,
                "non-integral index");
            roots[i] = roots.at(op.args.at(0));
            break;
        case Op::Store: {
            auto dest = op.args.at(0);
            check(type(dest) == type(op.args.at(1)), "store type mismatch");
            auto base = roots.at(dest);
            if (base) {
                check(code.at(base - 1).value >> 31,
                    "write to read-only resource");
                written[base] = true;
            }
            break;
        }
        default:
            break;
        }
    }
    for (Id i = 1; i <= code.size(); ++i) {
        auto& op = code[i - 1];
        if (op.op == Op::Resource && op.name == "buffer" && !written[i])
            op.value &= 0x7fffffffu;
    }
}
Id MetalIR::convert(Id v, Type t)
{
    auto from = type(v);
    if (from == t)
        return v;
    if (from.lanes == 1 && t.lanes > 1 && from.columns == 1 && t.columns == 1) {
        auto scalar = convert(v, { t.scalar });
        return emit(Op::Construct, t, Words(t.lanes, scalar));
    }
    check(t.lanes == from.lanes && t.columns == 1 && from.columns == 1 &&
              t.scalar >= S::Float && t.scalar <= S::UInt &&
              from.scalar >= S::Float && from.scalar <= S::UInt,
        "invalid conversion");
    return emit(Op::Convert, t, { v });
}
Id MetalIR::binary(std::string op, Id a, Id b)
{
    Type t = type(a), r = type(b);
    if (op == "*" && (t.columns > 1 || r.columns > 1)) {
        if (t.lanes == 1)
            a = convert(a, f32);
        if (r.lanes == 1)
            b = convert(b, f32);
        Type out = t.columns > 1 ? t : r;
        if (t.columns > 1 && r.lanes > 1) {
            check(t.columns == r.lanes, "matrix dimensions");
            out.columns = r.columns;
        } else if (r.columns > 1 && t.lanes > 1) {
            check(t.lanes == r.lanes, "matrix dimensions");
            out = { S::Float, r.columns };
        }
        return emit(Op::Binary, out, { a, b }, op);
    }
    if (t.columns > 1 || r.columns > 1) {
        check(t == r && (op == "+" || op == "-"), "matrix operation");
        Words columns;
        for (Id i = 0; i < t.columns; ++i) {
            Type column { t.scalar, t.lanes };
            auto lhs = emit(Op::Extract, column, { a }, { }, i);
            auto rhs = emit(Op::Extract, column, { b }, { }, i);
            columns.push_back(binary(op, lhs, rhs));
        }
        return emit(Op::Construct, t, columns);
    }
    check(!t.array && !r.array && t.scalar >= S::Float && t.scalar <= S::Bool &&
              r.scalar >= S::Float && r.scalar <= S::Bool,
        "non-numeric operands");
    t.lanes = std::max(t.lanes, r.lanes);
    if (r.scalar == S::Float || (t.scalar == S::Int && r.scalar == S::UInt))
        t.scalar = r.scalar;
    a = convert(a, t);
    b = convert(b, t);
    if (op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" ||
        op == ">=")
        t.scalar = S::Bool;
    return emit(Op::Binary, t, { a, b }, op);
}
Id MetalIR::input(Type t, Attribute a)
{
    if (stage == Stage::Fragment && a.name == "color") {
        check(a.index < 8 && t == vec4, "invalid color input");
        return emit(Op::FramebufferFetch, t, { }, { }, a.index);
    }
    Type base = t;
    if (a.name == "thread_position_in_grid" ||
        a.name == "thread_position_in_threadgroup" ||
        a.name == "threadgroup_position_in_grid" ||
        a.name == "threadgroups_per_grid")
        base = { S::UInt, 3 };
    auto v = load(emit(Op::Input, base, { }, a.name, a.index));
    if (base.lanes != t.lanes) {
        check(t.lanes < 3, "invalid builtin type");
        if (t.lanes == 1)
            v = emit(Op::Extract, u32, { v }, { }, 0);
        else
            v = emit(Op::Shuffle, { S::UInt, 2 }, { v, v, 0, 1 });
    }
    return convert(v, t);
}
void MetalIR::output(Id v, Attribute a)
{
    if (a.name == "depth")
        check(stage == Stage::Fragment && type(v) == f32, "fragment depth");
    if (a.name == "position") {
        check(stage == Stage::Vertex, "position output requires vertex stage");
        check(type(v) == vec4, "position must be float4");
        // Metal and Vulkan both use [0,w] depth. Positive Vulkan viewport
        // heights map -Y to the top edge, so invert clip Y exactly once.
        Id y = emit(Op::Extract, f32, { v }, { }, 1);
        v = emit(
            Op::Insert, vec4, { v, emit(Op::Unary, f32, { y }, "-") }, { }, 1);
    }
    Id dest = emit(Op::Output, type(v), { }, a.name, a.index);
    emit(Op::Store, { }, { dest, v });
}
namespace {
    // The hardware need not expose 16-bit Vulkan storage. Address constant
    // buffers containing half values as words, keeping Metal's byte layout
    // even when arithmetic and stage interfaces are widened to float.
    struct BufferLayout {
        uint64_t size, alignment;
        bool has_half;
    };
    uint64_t align_offset(uint64_t n, uint64_t a)
    {
        return (n + a - 1) / a * a;
    }
    BufferLayout buffer_layout(const MetalIR& ir, Type t, Id width,
        unsigned depth = 0, Id member = UINT32_MAX)
    {
        check(depth < 32, "buffer structure nesting");
        const auto stride = width * (t.lanes == 3 ? 4 : t.lanes);
        BufferLayout l { stride * t.columns, stride,
            t.scalar == S::Float && width == 2 };
        if (t.scalar == S::Struct) {
            l = { 0, 1, false };
            Id i = 0;
            for (const auto& field : ir.structures.at(t.structure)) {
                const auto child = buffer_layout(
                    ir, field.type, field.scalar_bytes, depth + 1);
                l.size = align_offset(l.size, child.alignment);
                if (i++ == member)
                    return l;
                l.size += child.size;
                l.alignment = std::max(l.alignment, child.alignment);
                l.has_half |= child.has_half;
                check(l.size <= UINT32_MAX, "oversized buffer structure");
            }
            l.size = align_offset(l.size, l.alignment);
        }
        l.size *= std::max(1u, t.array);
        check(l.size <= UINT32_MAX, "oversized buffer element");
        return l;
    }
}
Id MetalIR::resource(Type t, Attribute attr, bool writable, Id scalar_bytes)
{
    check(attr.index < 128 && t.scalar != S::Void && t.scalar != S::Bool,
        "invalid resource");
    auto r = emit(Op::Resource, t, { }, attr.name,
        attr.index | (writable ? 0x80000000u : 0u));
    if (!writable && attr.name == "buffer" &&
        buffer_layout(*this, t, scalar_bytes).has_half)
        packed_addresses[r] = { r, literal(0), scalar_bytes };
    return r;
}
Id MetalIR::access(Id p, Id index, Type t)
{
    auto id = emit(Op::Access, t, { p, index });
    auto it = packed_addresses.find(p);
    if (it == packed_addresses.end())
        return id;
    auto address = it->second;
    auto base = type(p);
    Id delta;
    if (address.resource != p && !base.array && base.scalar == S::Struct) {
        const auto& field = code.at(index - 1);
        check(field.op == Op::Literal, "buffer field index");
        address.scalar_bytes =
            structures.at(base.structure).at(field.value).scalar_bytes;
        delta = literal(Id(buffer_layout(*this, base, 4, 0, field.value).size));
    } else {
        // The resource is an implicit array of elements. Subsequent
        // accesses step by the indexed member's size, including padding.
        auto stride = buffer_layout(*this, t, address.scalar_bytes).size;
        delta = binary("*", convert(index, u32), literal(Id(stride)));
    }
    address.offset = binary("+", address.offset, delta);
    packed_addresses[id] = address;
    return id;
}
Id MetalIR::load(Id p)
{
    auto it = packed_addresses.find(p);
    auto t = type(p);
    if (it == packed_addresses.end())
        return emit(Op::Load, t, { p });
    auto [resource, offset, width] = it->second;
    check(!t.array && t.columns == 1 && t.scalar >= S::Float &&
              t.scalar <= S::UInt &&
              (width == 4 || (width == 2 && t.scalar == S::Float)),
        "packed buffer load");
    Words lanes;
    for (Id i = 0; i < t.lanes; ++i) {
        auto byte = i ? binary("+", offset, literal(i * width)) : offset;
        auto word = binary(">>", byte, literal(2));
        auto ptr = emit(Op::Access, u32, { resource, word });
        auto raw = emit(Op::Load, u32, { ptr });
        if (width == 2) {
            auto pair = emit(Op::UnpackHalf, { S::Float, 2 }, { raw });
            auto lane = binary("&", binary(">>", byte, literal(1)), literal(1));
            lanes.push_back(emit(Op::Extract, f32, { pair, lane }));
        } else {
            lanes.push_back(t.scalar == S::UInt
                                ? raw
                                : emit(Op::Bitcast, { t.scalar }, { raw }));
        }
    }
    return t.lanes == 1 ? lanes.front()
                        : emit(Op::Construct, t, std::move(lanes));
}
Id MetalIR::constant_sampler(MetalSampler sampler)
{
    check(constant_samplers.size() < 16, "constant sampler count");
    auto index = Id(constant_samplers.size());
    constant_samplers.push_back(sampler);
    return load(resource({ S::Sampler }, { "constant_sampler", index }, false));
}
}
