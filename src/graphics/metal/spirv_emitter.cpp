// SPDX-License-Identifier: MPL-2.0

#include "spirv_builder.hpp"
#include <algorithm>
#include <limits>
#include <set>
#include <tuple>
namespace ilemu::metal {
namespace {
    struct Layout {
        uint32_t size, alignment;
    };
    uint32_t checked_u32(uint64_t n)
    {
        check(n <= std::numeric_limits<uint32_t>::max(), "shader type layout overflow");
        return static_cast<uint32_t>(n);
    }
    uint32_t round_up(uint32_t n, uint32_t a)
    {
        check(a > 0, "invalid shader type alignment");
        uint64_t rounded = (uint64_t { n } + a - 1) / a * a;
        return checked_u32(rounded);
    }
    class Emitter : SpirvBuilder {
        const MetalIR& ir;
        MetalFunction result;
        std::map<Type, Id> defined;
        // Explicit offsets/strides are required on storage buffers but are
        // illegal on Workgroup variables in Vulkan 1.0.
        std::set<Type> buffer_layout;
        void mark_buffer_type(Type t)
        {
            if (!buffer_layout.insert(t).second)
                return;
            if (t.array) {
                t.array = 0;
                mark_buffer_type(t);
            } else if (t.scalar == S::Struct)
                for (auto& field : ir.structures.at(t.structure))
                    mark_buffer_type(field.type);
        }
        std::map<std::pair<Id, Id>, Id> pointers, constants;
        std::map<std::tuple<Op, std::string, Id>, Id> interfaces;
        std::map<Id, Id> arrays;
        Words values, storage, labels, entry;
        Id ext = id(), main = id(), sampled { }, subpass_image { }, origin { };
        bool depth_output { }, position_output { };
        Layout layout(Type t)
        {
            if (t.array) {
                auto count = t.array;
                t.array = 0;
                auto el = layout(t);
                return { checked_u32(uint64_t { el.size } * count), el.alignment };
            }
            if (t.scalar == S::Struct) {
                Layout l { 0, 1 };
                for (auto& f : ir.structures.at(t.structure)) {
                    auto m = layout(f.type);
                    l.size = checked_u32(
                        uint64_t { round_up(l.size, m.alignment) } + m.size);
                    l.alignment = std::max(l.alignment, m.alignment);
                }
                return { round_up(l.size, l.alignment), l.alignment };
            }
            auto a = t.lanes == 3 ? 16u : 4u * t.lanes;
            return { checked_u32(uint64_t { a } * t.columns), a };
        }
        Id constant(Type t, Id bits)
        {
            auto& n = constants[{ type(t), bits }];
            if (!n) {
                n = id();
                if (t.array || t.scalar == S::Struct) {
                    check(!bits, "nonzero aggregate literal");
                    put(types, 46, { type(t), n }); // OpConstantNull
                } else if (t.scalar == S::Bool)
                    put(types, bits ? 41 : 42, { type(t), n });
                else
                    put(types, 43, { type(t), n, bits });
            }
            return n;
        }
        Id type(Type t)
        {
            auto& n = defined[t];
            if (n)
                return n;
            n = id();
            const bool decorated = buffer_layout.contains(t);
            if (t.array) {
                auto count = t.array;
                t.array = 0;
                put(types, 28, { n, type(t), constant(u32, count) });
                if (decorated)
                    put(annotations, 71, { n, 6, layout(t).size });
            } else if (t.columns > 1)
                put(types, 24, { n, type({ t.scalar, t.lanes }), t.columns });
            else if (t.lanes > 1)
                put(types, 23, { n, type({ t.scalar }), t.lanes });
            else
                switch (t.scalar) {
                case S::Void:
                    put(types, 19, { n });
                    break;
                case S::Bool:
                    put(types, 20, { n });
                    break;
                case S::Int:
                case S::UInt:
                    put(types, 21, { n, 32, t.scalar == S::Int });
                    break;
                case S::Float:
                    put(types, 22, { n, 32 });
                    break;
                case S::Struct: {
                    Words members { n };
                    Id offset = 0, index = 0;
                    for (auto& f : ir.structures.at(t.structure)) {
                        members.push_back(type(f.type));
                        if (!decorated)
                            continue;
                        auto l = layout(f.type);
                        offset = round_up(offset, l.alignment);
                        put(annotations, 72, { n, index, 35, offset });
                        offset += l.size;
                        if (f.type.columns > 1) {
                            put(annotations, 72, { n, index, 5 });
                            put(annotations, 72, { n, index, 7, l.alignment });
                        }
                        index++;
                    }
                    put(types, 30, members);
                    break;
                }
                case S::Texture:
                case S::StorageTexture: {
                    bool write = t.scalar == S::StorageTexture;
                    put(types, 25,
                        { n, type(f32), 1, 0, 0, 0, write ? 2u : 1u,
                            write ? 4u : 0u });
                    break;
                }
                case S::Sampler:
                    put(types, 26, { n });
                    break;
                }
            return n;
        }
        Id pointer(Id sc, Id t)
        {
            auto& n = pointers[{ sc, t }];
            if (!n) {
                n = id();
                put(types, 32, { n, sc, t });
            }
            return n;
        }
        void resource(Id ix, const Instruction& ins)
        {
            const auto t = ir.packed_addresses.contains(ix) ? u32 : ins.type;
            Id index = ins.value & 0x7fffffff, sc = 0, base = type(t);
            MetalResource kind = MetalResource::Buffer;
            Id offset = 0;
            if (t.scalar == S::Sampler) {
                kind = MetalResource::Sampler;
                offset = 160;
                check(index < 16, "sampler index");
            } else if (t.scalar == S::Texture ||
                       t.scalar == S::StorageTexture) {
                kind = t.scalar == S::Texture ? MetalResource::Texture
                                              : MetalResource::StorageTexture;
                offset = 32;
                check(index < 128, "texture index");
            } else {
                check(index < 31, "buffer index");
                sc = 2;
                auto& block = arrays[base];
                if (!block) {
                    Id runtime = id();
                    block = id();
                    put(types, 29, { runtime, base });
                    put(annotations, 71, { runtime, 6, layout(t).size });
                    put(types, 30, { block, runtime });
                    put(annotations, 71, { block, 3 });
                    put(annotations, 72, { block, 0, 35, 0 });
                    if (t.columns > 1) {
                        put(annotations, 72, { block, 0, 5 });
                        put(annotations, 72,
                            { block, 0, 7, layout(t).alignment });
                    }
                }
                base = block;
            }
            // One descriptor set. Each stage reserves 32 buffers, 128
            // textures and 16 samplers, rounded up to a stride of 192.
            Id binding = static_cast<Id>(ir.stage) * 192 + offset + index;
            if (ins.name == "constant_sampler")
                binding = 3 * 192 + static_cast<Id>(ir.stage) * 16 + index;
            for (auto& existing : result.bindings)
                check(existing.binding != binding, "duplicate binding");
            bool writable = ins.value >> 31;
            result.bindings.push_back(
                { ir.stage, kind, index, binding, writable });
            if (ins.name == "constant_sampler")
                result.bindings.back().constant_sampler =
                    ir.constant_samplers.at(index);
            Id n = values[ix];
            storage[ix] = sc;
            put(globals, 59, { pointer(sc, base), n, sc });
            put(annotations, 71, { n, 34, 0 });
            put(annotations, 71, { n, 33, binding });
            if (sc && !writable)
                put(annotations, 71, { n, 24 });
            if (kind == MetalResource::StorageTexture)
                put(annotations, 71, { n, 25 });
        }
        void interface(Id ix, const Instruction& ins)
        {
            auto key = std::tuple { ins.op, ins.name, ins.value };
            if (ins.op == Op::Output) {
                depth_output |= ins.name == "depth";
                position_output |= ins.name == "position";
            }
            bool input = ins.op == Op::Input;
            Id sc = input ? 1 : 3;
            storage[ix] = sc;
            if (auto v = interfaces.find(key); v != interfaces.end()) {
                values[ix] = v->second;
                return;
            }
            Id n = interfaces[key] = values[ix];
            entry.push_back(n);
            put(globals, 59, { pointer(sc, type(ins.type)), n, sc });
            static const std::map<std::string, Id> builtins = { { "vertex_id",
                                                                    42 },
                { "instance_id", 43 }, { "thread_position_in_grid", 28 },
                { "thread_position_in_threadgroup", 27 },
                { "threadgroup_position_in_grid", 26 },
                { "threadgroups_per_grid", 24 },
                { "thread_index_in_threadgroup", 29 }, { "front_facing", 17 },
                { "point_size", 1 }, { "point_coord", 16 },
                { "clip_distance", 3 }, { "depth", 22 } };
            if (ins.name == "position")
                put(annotations, 71, { n, 11, input ? 15u : 0u });
            else if (auto b = builtins.find(ins.name); b != builtins.end())
                put(annotations, 71, { n, 11, b->second });
            else {
                put(annotations, 71, { n, 30, ins.value });
                if (ins.type.scalar != S::Float &&
                    ((input && ir.stage == Stage::Fragment) ||
                        (!input && ir.stage == Stage::Vertex)))
                    put(annotations, 71, { n, 14 });
                const bool named = ins.name.starts_with("generated(") ||
                                   ins.name.starts_with("user(");
                (input ? result.inputs : result.outputs)
                    .push_back({ ins.value, ins.type, named ? ins.name : "" });
            }
        }
        void instruction(Id ix, const Instruction& ins)
        {
            auto& a = ins.args;
            auto& s = ins.name;
            Type t = ins.type;
            Id n = values[ix];
            auto v = [&](size_t i) { return values.at(a.at(i)); };
            auto arg = [&](size_t i) { return ir.type(a.at(i)); };
            auto lab = [&](size_t i) { return labels.at(a.at(i)); };
            auto make = [&](Id op, Words args) {
                args.insert(args.begin(), { type(t), n });
                put(body, op, args);
            };
            auto operands = [&](Words start = Words { }) {
                for (Id x : a)
                    start.push_back(values.at(x));
                return start;
            };
            switch (ins.op) {
            case Op::Literal:
                values[ix] = constant(t, ins.value);
                break;
            case Op::Local:
            case Op::Shared: {
                Id sc = ins.op == Op::Local ? 7 : 4;
                storage[ix] = sc;
                put(sc == 7 ? locals : globals, 59,
                    { pointer(sc, type(t)), n, sc });
                break;
            }
            case Op::Input:
            case Op::Output:
                interface(ix, ins);
                break;
            case Op::Resource:
                resource(ix, ins);
                break;
            case Op::Access: {
                auto sc = storage[ix] = storage.at(a.at(0));
                Words w { pointer(sc, type(t)), n, v(0) };
                if (ir.code.at(a[0] - 1).op == Op::Resource)
                    w.push_back(constant(u32, 0));
                w.push_back(v(1));
                put(body, 65, w);
                break;
            }
            case Op::Load:
                make(61, { v(0) });
                break;
            case Op::UnpackHalf:
                make(12, { ext, 62, v(0) }); // GLSL.std.450 UnpackHalf2x16
                break;
            case Op::Store:
                put(body, 62, { v(0), v(1) });
                break;
            case Op::Construct:
                make(80, operands());
                break;
            case Op::Extract:
                if (a.size() == 2)
                    make(77, { v(0), v(1) });
                else
                    make(81, { v(0), ins.value });
                break;
            case Op::Insert:
                if (a.size() == 3)
                    make(78, operands());
                else
                    make(82, { v(1), v(0), ins.value });
                break;
            case Op::Shuffle: {
                Words w { v(0), v(1) };
                w.insert(w.end(), a.begin() + 2, a.end());
                make(79, w);
                break;
            }
            case Op::Bitcast:
                make(124, { v(0) });
                break;
            case Op::Convert:
                make(t.scalar == S::Float
                         ? (arg(0).scalar == S::UInt ? 112 : 111)
                     : arg(0).scalar == S::Float
                         ? (t.scalar == S::UInt ? 109 : 110)
                         : 124,
                    { v(0) });
                break;
            case Op::Unary:
                make(s == "!"               ? 168
                     : s == "~"             ? 200
                     : t.scalar == S::Float ? 127
                                            : 126,
                    { v(0) });
                break;
            case Op::Binary: {
                Type x = arg(0), y = arg(1);
                bool f = x.scalar == S::Float, u = x.scalar == S::UInt,
                     b = x.scalar == S::Bool;
                if (s == "*" && (x.columns > 1 || y.columns > 1)) {
                    if (x.columns > 1 && y.columns > 1)
                        make(146, operands());
                    else if (x.columns > 1)
                        make(y.lanes > 1 ? 145 : 143, operands());
                    else if (x.lanes > 1)
                        make(144, operands());
                    else
                        make(143, { v(1), v(0) });
                    break;
                }
                static const std::map<std::string, std::array<Id, 4>> ops = {
                    { "+", { 129, 128, 128 } }, { "-", { 131, 130, 130 } },
                    { "*", { 133, 132, 132 } }, { "/", { 136, 134, 135 } },
                    { "%", { 140, 137, 138 } },
                    { "==", { 180, 170, 170, 164 } },
                    { "!=", { 182, 171, 171, 165 } },
                    { "<", { 184, 176, 177 } }, { ">", { 186, 172, 173 } },
                    { "<=", { 188, 178, 179 } }, { ">=", { 190, 174, 175 } },
                    { "&&", { 0, 0, 0, 167 } }, { "||", { 0, 0, 0, 166 } },
                    { "&", { 0, 199, 199, 167 } },
                    { "|", { 0, 197, 197, 166 } },
                    { "^", { 0, 198, 198, 165 } }, { "<<", { 0, 196, 196 } },
                    { ">>", { 0, 194, 195 } }
                };
                Id op = ops.at(s)[f ? 0 : u ? 1 : b ? 3 : 2];
                check(op != 0, "invalid binary operands");
                make(op, operands());
                break;
            }
            case Op::Math: {
                static const std::map<std::string, Id> functions = {
                    { "round", 1 }, { "trunc", 3 }, { "abs", 4 }, { "fabs", 4 },
                    { "sign", 6 }, { "floor", 8 }, { "ceil", 9 }, { "fract", 10 },
                    { "sin", 13 }, { "cos", 14 }, { "tan", 15 }, { "asin", 16 },
                    { "acos", 17 }, { "atan", 18 }, { "atan2", 25 },
                    { "pow", 26 }, { "exp", 27 }, { "log", 28 }, { "exp2", 29 },
                    { "log2", 30 }, { "sqrt", 31 }, { "rsqrt", 32 },
                    { "min", 37 }, { "max", 40 }, { "clamp", 43 },
                    { "mix", 46 }, { "step", 48 }, { "smoothstep", 49 },
                    { "fma", 50 }, { "length", 66 }, { "distance", 67 },
                    { "cross", 68 }, { "normalize", 69 }, { "reflect", 71 }
                };
                if (s == "fwidth" || s == "dfdx" || s == "dfdy") {
                    check(ir.stage == Stage::Fragment && a.size() == 1 &&
                              arg(0) == t && t.scalar == S::Float,
                        "invalid derivative");
                    make(s == "dfdx"   ? 207
                         : s == "dfdy" ? 208
                                       : 209,
                        operands());
                } else if (s == "fmod") {
                    check(a.size() == 2 && arg(0) == t && arg(1) == t &&
                              t.scalar == S::Float,
                        "invalid fmod operands");
                    make(140, operands()); // OpFRem truncates toward zero.
                } else if (s == "dot") {
                    check(a.size() == 2 && arg(0) == arg(1) &&
                              arg(0).scalar == S::Float && arg(0).lanes > 1,
                        "invalid dot operands");
                    make(148, operands());
                } else {
                    auto fn = functions.find(s);
                    check(fn != functions.end(), "unknown intrinsic " + s);
                    const auto arity = s == "clamp" || s == "mix" ||
                                               s == "smoothstep" || s == "fma"
                                           ? 3u
                                       : s == "pow" || s == "atan2" ||
                                               s == "min" || s == "max" ||
                                               s == "step" || s == "distance" ||
                                               s == "cross" || s == "reflect"
                                           ? 2u
                                           : 1u;
                    check(a.size() == arity, "wrong argument count for " + s);
                    Id op = fn->second;
                    if ((op == 4 || op == 6) && t.scalar == S::Int)
                        ++op;
                    if (op >= 37 && op <= 43 && t.scalar != S::Float)
                        op += t.scalar == S::UInt ? 1 : 2;
                    make(12, operands({ ext, op }));
                }
                break;
            }
            case Op::Select:
                check(arg(0) == Type { S::Bool, t.lanes } && arg(1) == t &&
                          arg(2) == t,
                    "invalid select operands");
                make(169, operands());
                break;
            case Op::FramebufferFetch: {
                if (!subpass_image) {
                    subpass_image = id();
                    // A subpass input reads the current pixel with a zero
                    // integer offset. It is not a vertex varying.
                    put(types, 25,
                        { subpass_image, type(f32), 6, 0, 0, 0, 2, 0 });
                    origin = id();
                    auto zero = constant(i32, 0);
                    put(types, 44, { type({ S::Int, 2 }), origin, zero, zero });
                }
                auto binding =
                    static_cast<Id>(ir.stage) * 192 + 176 + ins.value;
                auto image = id(), loaded = id();
                put(globals, 59, { pointer(0, subpass_image), image, 0 });
                put(annotations, 71, { image, 34, 0 });
                put(annotations, 71, { image, 33, binding });
                put(annotations, 71, { image, 43, ins.value });
                result.bindings.push_back(
                    { ir.stage, MetalResource::InputAttachment, ins.value,
                        binding, false });
                put(body, 61, { subpass_image, loaded, image });
                make(98, { loaded, origin });
                break;
            }
            case Op::Sample: {
                check(arg(0).scalar == S::Texture &&
                          arg(1).scalar == S::Sampler &&
                          arg(2) == Type { S::Float, 2 } &&
                          (a.size() == 3 || arg(3) == f32),
                    "invalid sample arguments");
                if (!sampled) {
                    sampled = id();
                    put(types, 27, { sampled, type(arg(0)) });
                }
                Id combined = id();
                put(body, 86, { sampled, combined, v(0), v(1) });
                const auto& load = ir.code.at(a[1] - 1);
                const auto* resource = load.op == Op::Load
                                           ? &ir.code.at(load.args.at(0) - 1)
                                           : nullptr;
                const bool pixel =
                    resource && resource->name == "constant_sampler" &&
                    ir.constant_samplers.at(resource->value).pixel_coordinates;
                if (ir.stage == Stage::Fragment && a.size() == 3 && !pixel)
                    make(87, { combined, v(2) });
                else if (s == "bias" && ir.stage == Stage::Fragment && !pixel)
                    make(87, { combined, v(2), 1, v(3) });
                else
                    make(88, { combined, v(2), 2,
                                 a.size() > 3 ? v(3) : constant(f32, 0) });
                break;
            }
            case Op::Read:
                check(arg(0).scalar == S::Texture &&
                          (arg(1) == Type { S::UInt, 2 } ||
                              arg(1) == Type { S::Int, 2 }),
                    "invalid read arguments");
                make(95,
                    { v(0), v(1), 2, a.size() > 2 ? v(2) : constant(i32, 0) });
                break;
            case Op::Write:
                check(arg(0).scalar == S::StorageTexture &&
                          (arg(1) == Type { S::UInt, 2 } ||
                              arg(1) == Type { S::Int, 2 }) &&
                          arg(2) == vec4,
                    "invalid write arguments");
                put(body, 99, operands());
                break;
            case Op::Barrier:
                check(ir.stage == Stage::Compute, "barrier outside kernel");
                // Workgroup execution and memory scope, AcquireRelease with
                // shared, buffer and image memory visible to the group.
                put(body, 224,
                    { constant(u32, 2), constant(u32, 2),
                        constant(u32, 0x948) });
                break;
            case Op::Jump:
                put(body, 249, { lab(0) });
                break;
            case Op::Label:
                put(body, 248, { lab(0) });
                break;
            case Op::Merge:
                put(body, 247, { lab(0), 0 });
                break;
            case Op::Loop:
                put(body, 246, { lab(0), lab(1), 0 });
                break;
            case Op::Branch:
                check(arg(0) == boolean, "branch condition must be bool");
                put(body, 250, { v(0), lab(1), lab(2) });
                break;
            case Op::Phi: {
                Words w;
                for (size_t i = 0; i < a.size(); i += 2)
                    w.insert(w.end(), { v(i), lab(i + 1) });
                make(245, w);
                break;
            }
            case Op::Return:
                put(body, 253, { });
                break;
            case Op::Discard:
                put(body, 252, { });
                break;
            case Op::Unreachable:
                put(body, 255, { });
                break;
            }
        }

        // Dead AIR arguments need neither Vulkan descriptors nor matching
        // vertex outputs. Start from effects and follow SSA uses, including
        // loop back edges. Shuffle indices and branch targets are literals.
        std::vector<bool> live_instructions() const
        {
            std::vector<bool> live(values.size());
            Words work;
            auto mark = [&](Id i) {
                if (!live.at(i)) {
                    live[i] = true;
                    work.push_back(i);
                }
            };
            for (Id i = 1; i < values.size(); ++i) {
                switch (ir.code[i - 1].op) {
                case Op::Store:
                case Op::Write:
                case Op::Branch:
                    mark(i);
                    break;
                case Op::Label:
                case Op::Jump:
                case Op::Merge:
                case Op::Loop:
                case Op::Barrier:
                case Op::Return:
                case Op::Discard:
                case Op::Unreachable:
                    live[i] = true;
                    break;
                default:
                    break;
                }
            }
            while (!work.empty()) {
                const auto& op = ir.code.at(work.back() - 1);
                work.pop_back();
                auto count = op.op == Op::Branch    ? 1u
                             : op.op == Op::Shuffle ? 2u
                                                    : op.args.size();
                for (size_t i = 0; i < count; i += op.op == Op::Phi ? 2 : 1)
                    mark(op.args.at(i));
            }
            return live;
        }

    public:
        explicit Emitter(const MetalIR& module)
            : ir(module)
            , values(ir.code.size() + 1)
            , storage(values.size())
            , labels(ir.labels + 1)
        {
        }
        MetalFunction build()
        {
            for (auto& op : ir.code)
                if (op.op == Op::Resource && op.name == "buffer")
                    mark_buffer_type(op.type);
            result.name = ir.name;
            result.stage = ir.stage;
            put(header, 17, { 1 });
            if (std::ranges::any_of(ir.code, [](const auto& ins) {
                    return ins.op == Op::Output && ins.name == "clip_distance";
                }))
                put(header, 17, { 32 }); // ClipDistance
            if (std::ranges::find(ir.code, Op::FramebufferFetch,
                    &Instruction::op) != ir.code.end())
                put(header, 17, { 40 }); // InputAttachment
            auto import = string("GLSL.std.450");
            import.insert(import.begin(), ext);
            put(header, 11, import);
            put(header, 14, { 0, 1 });
            entry = { ir.stage == Stage::Vertex     ? 0u
                      : ir.stage == Stage::Fragment ? 4u
                                                    : 5u,
                main, 0x6e69616d, 0 };
            Id fn = id();
            put(types, 33, { fn, type({ }) });
            put(locals, 54, { type({ }), main, 0, fn });
            for (auto& n : labels)
                n = id();
            put(locals, 248, { labels[0] });
            for (auto& n : values)
                n = id();
            const auto live = live_instructions();
            for (Id pos = 1; pos < values.size(); ++pos) {
                auto i = ir.schedule.empty() ? pos : ir.schedule.at(pos - 1);
                if (live[i])
                    instruction(i, ir.code[i - 1]);
            }
            put(body, 56, { });
            put(entries, 15, entry);
            if (ir.stage == Stage::Vertex)
                check(position_output, "missing vertex position");
            if (ir.stage == Stage::Fragment)
                put(entries, 16, { main, 7 });
            if (depth_output)
                put(entries, 16, { main, 12 });
            if (ir.stage == Stage::Compute)
                put(entries, 16, { main, 17, 1, 1, 1 });
            result.spirv = finish();
            return std::move(result);
        }
    };
}
MetalFunction translate(MetalIR ir)
{
    ir.verify_resources();
    auto result = Emitter(ir).build();
    result.ir = std::make_shared<MetalIR>(std::move(ir));
    return result;
}
}
