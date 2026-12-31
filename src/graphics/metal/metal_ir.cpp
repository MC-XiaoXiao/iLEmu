// SPDX-License-Identifier: MPL-2.0

#include "metal_ir.hpp"
#include <algorithm>

namespace ilemu {
using namespace metal;
const MetalFunction& MetalLibrary::function(std::string_view name) const
{
    for (auto& f : functions)
        if (f.name == name)
            return f;
    fail("unknown function " + std::string(name));
}
MetalRenderPipeline MetalShaderTranslator::link_render_pipeline(
    const MetalFunction& v, const MetalFunction& f) const
{
    check(
        v.stage == Stage::Vertex && f.stage == Stage::Fragment && v.ir && f.ir,
        "render stage mismatch");
    for (auto& input : f.inputs)
        check(std::ranges::any_of(v.outputs,
                  [&](auto& output) {
                      return input.location == output.location &&
                             input.type == output.type;
                  }),
            "varying mismatch");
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
Id MetalIR::resource(Type t, Attribute attr, bool writable)
{
    check(attr.index < 128 && t.scalar != S::Void && t.scalar != S::Bool,
        "invalid resource");
    return emit(Op::Resource, t, { }, attr.name,
        attr.index | (writable ? 0x80000000u : 0u));
}
}
