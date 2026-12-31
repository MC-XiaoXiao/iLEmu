// SPDX-License-Identifier: MPL-2.0

#include "llvm_bitstream.hpp"
#include "metal_ir.hpp"
#include <algorithm>
#include <cmath>
#include <set>
namespace ilemu::metal {
namespace {
    using bc::Block;
    using bc::Record;
    using Args = std::vector<uint64_t>;
    std::string string(const Args& args, size_t first = 0)
    {
        check(args.size() >= first, "short AIR string");
        return { args.begin() + static_cast<Args::difference_type>(first),
            args.end() };
    }
    Id signed_value(uint64_t v)
    {
        return (v & 1) ? 0u - Id(v >> 1) : Id(v >> 1);
    }
    struct LLVMType {
        Type type { };
        Id address { }, pointee { UINT32_MAX };
        bool pointer { }, half { }, metadata { };
        Words signature;
    };
    struct Metadata {
        std::string text;
        Id value { UINT32_MAX };
        Words children;
    };
    struct Function {
        Id value { }, type { };
        std::string name;
        const Block* body { };
    };
    struct Module {
        std::vector<LLVMType> types;
        std::vector<std::vector<Field>> structures;
        std::vector<Function> functions;
        std::vector<Metadata> metadata { 1 };
        std::map<std::string, Words> named;
        std::map<Id, std::string> symbols;
        std::map<Id, Id> numbers;
        Id version { }, globals { };
        const Block* constants { };
        void parse_types(const Block& block)
        {
            for (auto& r : block.records) {
                auto& a = r.args;
                LLVMType t;
                switch (r.code) {
                case 1:
                case 19:
                    continue;
                case 3:
                case 10:
                    t.type = f32;
                    t.half = r.code == 10;
                    break;
                case 16:
                    t.metadata = true;
                    break;
                case 7:
                    t.type = a.at(0) == 1 ? boolean : u32;
                    break;
                case 8:
                case 25:
                    t.pointer = true;
                    if (r.code == 8)
                        t.pointee = Id(a.at(0));
                    if (a.size() > (r.code == 8 ? 1u : 0u))
                        t.address = Id(a.back());
                    break;
                case 11:
                case 12: {
                    check(a.at(0) > 0 && a[0] <= (r.code == 11 ? 1048576u : 4u),
                        "unsupported aggregate size");
                    auto& element = types.at(a.at(1));
                    t.type = element.type;
                    t.half = element.half;
                    if (r.code == 11)
                        t.type.array = Id(a.at(0));
                    else
                        t.type.lanes = Id(a.at(0));
                    break;
                }
                case 18:
                case 20: {
                    t.type = { S::Struct, 1, 1, Id(structures.size()) };
                    auto& fields = structures.emplace_back();
                    for (size_t i = 1; i < a.size(); ++i)
                        fields.push_back({ types.at(a[i]).type, { } });
                    break;
                }
                case 9:
                case 21: {
                    auto start = r.code == 9 ? 2u : 1u;
                    check(a.size() > start, "function signature");
                    t.signature.assign(a.begin() + start, a.end());
                    break;
                }
                default:
                    break;
                }
                types.push_back(std::move(t));
            }
        }
        void parse_metadata(const Block& b)
        {
            std::string name;
            // Early bitcode encodes typed (type, value) pairs in OLD_NODE.
            // Delay appending synthetic value nodes until the numbered
            // metadata table is complete so forward references stay valid.
            struct LegacyValue {
                size_t node, slot;
                Id value;
            };
            std::vector<LegacyValue> legacy;
            for (auto& r : b.records) {
                auto& a = r.args;
                Metadata m;
                switch (r.code) {
                case 1:
                    m.text = string(a);
                    break;
                case 2:
                    m.value = Id(a.at(1));
                    break;
                case 3:
                case 5:
                    m.children.assign(a.begin(), a.end());
                    break;
                case 4:
                    name = string(a);
                    continue;
                case 6:
                case 38:
                case 39:
                    continue;
                case 8:
                    for (size_t i = 1; i < a.size(); i += 2) {
                        auto& type = types.at(a[i - 1]);
                        if (type.metadata)
                            m.children.push_back(Id(a[i]) + 1);
                        else {
                            if (type.pointer || type.type.scalar != S::Void)
                                legacy.push_back({ metadata.size(),
                                    m.children.size(), Id(a[i]) });
                            m.children.push_back(0);
                        }
                    }
                    break;
                case 10:
                    for (auto n : a)
                        named[name].push_back(Id(n) + 1);
                    continue;
                case 35: {
                    size_t offset = a.at(1);
                    check(offset <= r.blob.size(), "metadata blob");
                    for (auto n :
                        bc::string_lengths(r.blob.first(offset), a.at(0))) {
                        check(n <= r.blob.size() - offset, "metadata string");
                        metadata.push_back(
                            { std::string(reinterpret_cast<const char*>(
                                              r.blob.data() + offset),
                                  n),
                                UINT32_MAX, { } });
                        offset += n;
                    }
                    continue;
                }
                default:
                    break;
                }
                metadata.push_back(std::move(m));
            }
            for (auto& item : legacy) {
                metadata.at(item.node).children.at(item.slot) =
                    Id(metadata.size());
                metadata.push_back({ { }, item.value, { } });
            }
        }
        Module(const Block& b, std::string_view table)
        {
            for (auto& r : b.records) {
                auto& a = r.args;
                if (r.code == 1)
                    version = Id(a.at(0));
                if (r.code == 7 || r.code == 9 || r.code == 14 ||
                    r.code == 18) {
                    globals++;
                    continue;
                }
                if (r.code != 8)
                    continue;
                size_t start = version >= 2 ? 2 : 0;
                Function f;
                f.value = globals++;
                f.type = Id(a.at(start));
                if (start) {
                    check(a[0] <= table.size() && a[1] <= table.size() - a[0],
                        "symbol table");
                    f.name = table.substr(a[0], a[1]);
                    symbols[f.value] = f.name;
                }
                if (!a.at(start + 2))
                    functions.push_back(std::move(f));
            }
            size_t index = 0;
            for (auto& child : b.blocks) {
                if (child.id == 17)
                    parse_types(child);
                if (child.id == 11) {
                    constants = &child;
                    Id id = globals;
                    for (auto& r : child.records)
                        if (r.code != 1) {
                            if (r.code == 2 || r.code == 4)
                                numbers[id] = r.code == 2
                                                  ? 0
                                                  : signed_value(r.args.at(0));
                            ++id;
                        }
                }
                if (child.id == 14)
                    for (auto& r : child.records)
                        if (r.code == 1 || r.code == 3) {
                            size_t start = r.code == 3 ? 2 : 1;
                            if (r.args.size() > start)
                                symbols[Id(r.args[0])] = string(r.args, start);
                        }
                if (child.id == 15)
                    parse_metadata(child);
                if (child.id == 12)
                    functions.at(index++).body = &child;
            }
            for (auto& f : functions) {
                if (f.name.empty())
                    f.name = symbols[f.value];
                check(f.body, "missing AIR body");
            }
        }
    };
    float half_float(Id bits)
    {
        float base = float(bits & 1023) / 1024;
        int exp = int((bits >> 10) & 31);
        float v = exp == 31
                      ? (base != 0 ? NAN : INFINITY)
                      : std::ldexp(exp ? 1 + base : base, exp ? exp - 15 : -14);
        return bits & 32768 ? -v : v;
    }
    struct Lower {
        Module& mod;
        const Function& fn;
        MetalIR ir;
        Words values;
        std::map<Id, Words> vectors;
        std::vector<Attribute> outputs;
        std::map<Id, Id> direct;
        std::map<Id, Id> threadgroup;
        std::map<Id, Id> merges, loop_continue;
        std::vector<std::pair<Id, Words>> pending_phi;
        Lower(Module& module, const Function& function)
            : mod(module)
            , fn(function)
            , values(mod.globals)
        {
            ir.structures = mod.structures;
        }
        Id value(Id index) const
        {
            Id v = values.at(index);
            check(v != 0, "missing AIR value");
            return v;
        }
        Id ref(uint64_t n) const
        {
            return mod.version ? Id(values.size()) - Id(n) : Id(n);
        }
        Id arg(uint64_t n) const { return value(ref(n)); }
        Type type(uint64_t n) const { return mod.types.at(n).type; }
        Id zero(Type t, unsigned depth = 0)
        {
            check(depth < 32, "aggregate depth");
            if (t.scalar == S::Struct) {
                Words members;
                for (auto& f : ir.structures.at(t.structure))
                    members.push_back(zero(f.type, depth + 1));
                return ir.emit(Op::Construct, t, members);
            }
            check(t.lanes <= 4 && t.array == 0, "unsupported constant shape");
            return ir.convert(ir.literal(0, { t.scalar }), t);
        }
        void constants(const Block& block)
        {
            Id ty = 0;
            for (auto& r : block.records) {
                auto& a = r.args;
                if (r.code == 1) {
                    ty = Id(a.at(0));
                    continue;
                }
                Type t = type(ty);
                Id v = 0;
                switch (r.code) {
                case 2:
                case 3:
                case 26:
                    v = zero(t);
                    break;
                case 4:
                    v = ir.literal(signed_value(a.at(0)), t);
                    break;
                case 6:
                    v = ir.literal(
                        mod.types[ty].half
                            ? std::bit_cast<Id>(half_float(Id(a.at(0))))
                            : Id(a.at(0)),
                        t);
                    break;
                case 7:
                case 22: {
                    Words members, lanes;
                    for (auto n : a) {
                        Id x = r.code == 7
                                   ? value(Id(n))
                                   : ir.literal(mod.types[ty].half
                                                    ? std::bit_cast<Id>(
                                                          half_float(Id(n)))
                                                    : Id(n),
                                         { t.scalar });
                        members.push_back(x);
                        lanes.push_back(ir.code.at(x - 1).value);
                    }
                    v = ir.emit(Op::Construct, t, members);
                    vectors[v] = std::move(lanes);
                    break;
                }
                default:
                    fail("unsupported AIR constant " + std::to_string(r.code));
                }
                values.push_back(v);
            }
        }
        const Metadata& md(Id n) const { return mod.metadata.at(n); }
        Id number(Id n, Id fallback) const
        {
            auto i = mod.numbers.find(md(n).value);
            return i == mod.numbers.end() ? fallback : i->second;
        }
        std::string semantic(Id node) const
        {
            for (Id n : md(node).children) {
                auto& name = md(n).text;
                if (name.starts_with("air."))
                    return name.substr(4);
            }
            return { };
        }
        Id property(Id node, std::string_view key, Id fallback) const
        {
            auto& items = md(node).children;
            for (size_t i = 1; i < items.size(); i++)
                if (md(items[i - 1]).text == key)
                    return items[i];
            return fallback;
        }
        void parameters(Id meta)
        {
            auto& def = md(meta).children;
            Words params;
            if (def.size() >= 3) {
                params = md(def[2]).children;
                Id loc = 0;
                for (Id child : md(def[1]).children) {
                    auto sem = semantic(child);
                    auto& desc = md(child).children;
                    if (sem == "render_target")
                        outputs.push_back({ "color",
                            desc.size() > 1 ? number(desc[1], loc) : loc });
                    else if (sem == "position" || sem == "point_size")
                        outputs.push_back({ sem });
                    else
                        outputs.push_back({ "varying", loc++ });
                }
            }
            auto& ft = mod.types.at(fn.type);
            auto& signature =
                ft.pointer ? mod.types.at(ft.pointee).signature : ft.signature;
            check(!signature.empty(), "missing AIR signature");
            Id location = 0, buffer = 0, tex = 0, sampler = 0;
            for (Id i = 1; i < signature.size(); i++) {
                auto& param = mod.types.at(signature[i]);
                Id node = i <= params.size() ? params[i - 1] : 0;
                auto sem = semantic(node);
                Id index = property(node, "air.location_index", 0);
                Type t = param.type;
                Id v = 0;
                if (sem == "sampler" || sem == "texture") {
                    bool sample = sem == "sampler";
                    bool write = std::ranges::any_of(md(node).children,
                        [&](Id x) { return md(x).text == "air.write"; });
                    t = { sample  ? S::Sampler
                          : write ? S::StorageTexture
                                  : S::Texture };
                    v = ir.load(ir.resource(t,
                        { sem, number(index, sample ? sampler++ : tex++) },
                        write));
                } else if (param.pointer) {
                    if (param.pointee != UINT32_MAX)
                        t = type(param.pointee);
                    else {
                        auto name =
                            md(property(node, "air.arg_type_name", 0)).text;
                        t = name.starts_with("float") ||
                                    name.starts_with("half")
                                ? f32
                                : u32;
                        if (!name.empty() && name.back() >= '2' &&
                            name.back() <= '4')
                            t.lanes = Id(name.back() - '0');
                    }
                    if (param.address == 3) {
                        // AIR threadgroup pointers have no Vulkan descriptor.
                        // Materialize a workgroup array when the module
                        // describes a static allocation.
                        Id bytes =
                            number(property(node, "air.arg_type_size", 0), 0);
                        check(bytes > 0 && bytes <= 32768,
                            "dynamic threadgroup allocation");
                        Type array = t;
                        array.array = std::max(1u, bytes / (4 * t.lanes));
                        v = ir.emit(Op::Shared, array);
                        threadgroup[v] = v;
                    } else {
                        v = ir.resource(t,
                            { "buffer", number(index, buffer++) },
                            param.address == 1);
                        direct[v] = v;
                    }
                } else {
                    if (sem.empty())
                        sem = ir.stage == Stage::Compute
                                  ? "thread_position_in_grid"
                              : ir.stage == Stage::Vertex && t == u32
                                  ? "vertex_id"
                                  : "varying";
                    if (sem == "vertex_input" || sem == "fragment_input")
                        sem = "varying";
                    v = ir.input(t,
                        { sem,
                            number(index, sem == "varying" ? location++ : 0) });
                }
                values.push_back(v);
            }
        }
        void output(Id v)
        {
            auto attr = [&](Id i) {
                if (i < outputs.size())
                    return outputs[i];
                return Attribute {
                    ir.stage == Stage::Vertex && !i ? "position" : "color", i
                };
            };
            Type t = ir.type(v);
            if (t.scalar == S::Struct) {
                Id index = 0;
                for (auto& field : ir.structures.at(t.structure)) {
                    ir.output(
                        ir.emit(Op::Extract, field.type, { v }, { }, index),
                        attr(index));
                    index++;
                }
            } else
                ir.output(v, attr(0));
        }
        Id pointer(Id v)
        {
            if (direct.contains(v))
                return ir.access(v, ir.literal(0), ir.type(v));
            if (threadgroup.contains(v)) {
                auto t = ir.type(v);
                t.array = 0;
                return ir.access(v, ir.literal(0), t);
            }
            return v;
        }
        Id call(const Args& a)
        {
            size_t i = 2;
            auto flags = a.at(1);
            if (flags & (1 << 17))
                i++;
            if (flags & (1 << 15))
                i++;
            auto name = mod.symbols.at(ref(a.at(i++)));
            Words args;
            for (; i < a.size(); i++)
                args.push_back(arg(a[i]));
            if (name.starts_with("air."))
                name.erase(0, 4);
            else if (name.starts_with("llvm."))
                name.erase(0, 5);
            if (name.starts_with("fast_"))
                name.erase(0, 5);
            name = name.substr(0, name.find('.'));
            if (name == "threadgroup_barrier") {
                ir.emit(Op::Barrier);
                return 0;
            }
            check(!args.empty(), "empty AIR call");
            if (name == "sample_texture_2d")
                return ir.emit(
                    Op::Sample, vec4, { args.at(0), args.at(1), args.at(2) });
            if (name == "read_texture_2d")
                return ir.emit(Op::Read, vec4, { args.at(0), args.at(1) });
            if (name == "write_texture_2d") {
                ir.emit(Op::Write, { }, { args.at(0), args.at(1), args.at(2) });
                return 0;
            }
            Type t = ir.type(args[0]);
            if (name == "dot" || name == "length" || name == "distance")
                t = f32;
            if (name == "fmin")
                name = "min";
            if (name == "fmax")
                name = "max";
            return ir.emit(Op::Math, t, args, name);
        }

        // Identify structured selections and natural loops before emitting
        // branches.
        void control_flow()
        {
            auto& records = fn.body->records;
            check(!records.empty() && records.front().code == 1,
                "missing block count");
            Id count = Id(records.front().args.at(0));
            check(count && count <= 4096, "AIR block count");
            ir.labels = count - 1;
            std::vector<Words> edges(count);
            Id block = 0;
            for (auto& r : records) {
                if (r.code == 11) {
                    auto& a = r.args;
                    check(a.size() == 1 || a.size() == 3, "branch encoding");
                    for (size_t i = 0; i < (a.size() == 1 ? 1u : 2u); i++) {
                        check(a[i] < count, "branch target");
                        Id target = Id(a[i]);
                        edges.at(block).push_back(target);
                        if (target <= block)
                            loop_continue[target] = block;
                    }
                    block++;
                }
                if (r.code == 10)
                    block++;
            }
            check(block == count, "AIR block terminators");
            for (Id i = 0; i < count; i++) {
                if (edges[i].size() != 2)
                    continue;
                if (loop_continue.contains(i)) {
                    auto end = loop_continue[i];
                    merges[i] = edges[i][0] > end ? edges[i][0] : edges[i][1];
                    continue;
                }
                auto reachable = [&](Id from) {
                    std::set<Id> seen;
                    Words todo { from };
                    while (!todo.empty()) {
                        auto n = todo.back();
                        todo.pop_back();
                        if (!seen.insert(n).second)
                            continue;
                        for (auto next : edges[n])
                            if (next > n)
                                todo.push_back(next);
                    }
                    return seen;
                };
                auto left = reachable(edges[i][0]),
                     right = reachable(edges[i][1]);
                for (auto n : left)
                    if (right.contains(n)) {
                        merges[i] = n;
                        break;
                    }
                if (!merges.contains(i))
                    merges[i] = std::max(edges[i][0], edges[i][1]);
            }
        }
        Id instruction(const Record& r, Id block)
        {
            auto& a = r.args;
            auto x = [&](size_t i) { return arg(a.at(i)); };
            switch (r.code) {
            case 2: {
                static const std::vector<std::string> op = { "+", "-", "*", "/",
                    "/", "%", "%", "<<", ">>", ">>", "&", "|", "^" };
                auto lhs = x(0), rhs = x(1);
                auto code = a.at(2);
                if ((code == 4 || code == 6 || code == 9) &&
                    ir.type(lhs).scalar == S::UInt) {
                    auto t = ir.type(lhs);
                    t.scalar = S::Int;
                    auto result = ir.binary(
                        op.at(code), ir.convert(lhs, t), ir.convert(rhs, t));
                    return ir.convert(result, ir.type(lhs));
                }
                return ir.binary(op.at(code), lhs, rhs);
            }
            case 3: {
                auto to = type(a.at(1));
                auto from = x(0);
                auto cast = a.at(2);
                if (cast == 11)
                    return ir.type(from) == to
                               ? from
                               : ir.emit(Op::Bitcast, to, { from });
                if (cast == 6 && ir.type(from).scalar == S::UInt)
                    from = ir.convert(from, { S::Int, ir.type(from).lanes });
                if (cast == 4 && to.scalar == S::UInt)
                    return ir.convert(
                        ir.convert(from, { S::Int, to.lanes }), to);
                if (ir.type(from) == boolean)
                    return ir.emit(Op::Select, to,
                        { from, ir.literal(1, to), ir.literal(0, to) });
                return ir.convert(from, to);
            }
            case 4:
            case 30:
            case 43: {
                size_t i = r.code == 43 ? 2 : 0;
                Id p = x(i++);
                Type t = ir.type(p);
                for (bool first = true; i < a.size(); i++, first = false) {
                    auto idx = x(i);
                    if (first &&
                        (direct.contains(p) || threadgroup.contains(p)))
                        t.array = 0;
                    else if (first) {
                        check(ir.code.at(idx - 1).op == Op::Literal &&
                                  !ir.code.at(idx - 1).value,
                            "nested pointer arithmetic");
                        continue;
                    } else if (t.array)
                        t.array = 0;
                    else if (t.scalar == S::Struct) {
                        auto& index = ir.code.at(idx - 1);
                        check(index.op == Op::Literal, "struct index");
                        t = ir.structures.at(t.structure).at(index.value).type;
                    } else
                        t.lanes = 1;
                    p = ir.access(p, idx, t);
                }
                return p;
            }
            case 5:
            case 29: {
                Id cond = x(2);
                auto t = ir.type(x(0));
                if (t.lanes > 1 && ir.type(cond).lanes == 1)
                    cond = ir.convert(cond, { S::Bool, t.lanes });
                return ir.emit(Op::Select, t, { cond, x(0), x(1) });
            }
            case 6:
                return ir.emit(
                    Op::Extract, { ir.type(x(0)).scalar }, { x(0), x(1) });
            case 7:
                return ir.emit(Op::Insert, ir.type(x(0)), { x(0), x(1), x(2) });
            case 8: {
                auto mask = x(2);
                Words lanes = vectors.contains(mask)
                                  ? vectors.at(mask)
                                  : Words(ir.type(mask).lanes, 0);
                check(lanes.size() >= 2 && lanes.size() <= 4, "shuffle width");
                Type t = ir.type(x(0));
                t.lanes = Id(lanes.size());
                lanes.insert(lanes.begin(), { x(0), x(1) });
                return ir.emit(Op::Shuffle, t, lanes);
            }
            case 9:
            case 28: {
                static const std::map<Id, std::string> predicates = {
                    { 1, "==" }, { 2, ">" }, { 3, ">=" }, { 4, "<" },
                    { 5, "<=" }, { 6, "!=" }, { 9, "==" }, { 10, ">" },
                    { 11, ">=" }, { 12, "<" }, { 13, "<=" }, { 14, "!=" },
                    { 32, "==" }, { 33, "!=" }, { 34, ">" }, { 35, ">=" },
                    { 36, "<" }, { 37, "<=" }, { 38, ">" }, { 39, ">=" },
                    { 40, "<" }, { 41, "<=" }
                };
                auto pred = Id(a.at(2));
                auto lhs = x(0), rhs = x(1);
                if (pred >= 38) {
                    Type t { S::Int, ir.type(lhs).lanes };
                    lhs = ir.convert(lhs, t);
                    rhs = ir.convert(rhs, t);
                }
                return ir.binary(predicates.at(pred), lhs, rhs);
            }
            case 10:
                if (!a.empty())
                    output(x(0));
                ir.emit(Op::Return);
                return 0;
            case 11:
                if (a.size() == 1)
                    ir.jump(Id(a[0]));
                else {
                    if (loop_continue.contains(block))
                        ir.emit(Op::Loop, { },
                            { merges.at(block), loop_continue.at(block) });
                    else
                        ir.emit(Op::Merge, { }, { merges.at(block) });
                    ir.emit(Op::Branch, { }, { x(2), Id(a[0]), Id(a[1]) });
                }
                return 0;
            case 16: {
                auto phi = ir.emit(Op::Phi, type(a.at(0)));
                Words args;
                for (size_t i = 1; i < a.size(); i += 2) {
                    args.push_back(ref(signed_value(a[i])));
                    args.push_back(Id(a.at(i + 1)));
                }
                pending_phi.emplace_back(phi, std::move(args));
                return phi;
            }
            case 19:
                return ir.emit(Op::Local, type(a.at(0)));
            case 20:
                return ir.load(pointer(x(0)));
            case 24:
            case 44: {
                auto p = pointer(x(0));
                ir.emit(Op::Store, { }, { p, ir.convert(x(1), ir.type(p)) });
                return 0;
            }
            case 26: {
                auto t = ir.type(x(0));
                auto index = Id(a.at(1));
                return ir.emit(Op::Extract,
                    ir.structures.at(t.structure).at(index).type, { x(0) }, { },
                    index);
            }
            case 27:
                return ir.emit(Op::Insert, ir.type(x(0)), { x(0), x(1) }, { },
                    Id(a.at(2)));
            case 33:
            case 35:
                return 0;
            case 34:
                return call(a);
            case 56:
                return ir.emit(Op::Unary, ir.type(x(0)), { x(0) }, "-");
            default:
                fail("unsupported AIR instruction " + std::to_string(r.code));
            }
        }
        MetalFunction run(std::string name, Stage stage, Id meta)
        {
            ir.name = std::move(name);
            ir.stage = stage;
            if (mod.constants)
                constants(*mod.constants);
            parameters(meta);
            for (auto& child : fn.body->blocks)
                if (child.id == 11)
                    constants(child);
            control_flow();
            Id block = 0;
            for (auto& r : fn.body->records) {
                if (r.code == 1)
                    continue;
                Id v = instruction(r, block);
                if (v)
                    values.push_back(v);
                if ((r.code == 10 || r.code == 11) && ++block <= ir.labels)
                    ir.label(block);
            }
            for (auto& [phi, args] : pending_phi) {
                for (size_t i = 0; i < args.size(); i += 2)
                    args[i] = value(args[i]);
                ir.code.at(phi - 1).args = std::move(args);
            }
            return translate(std::move(ir));
        }
    };
}
MetalLibrary decode_air(std::span<const uint8_t> bytes, std::string_view name,
    std::optional<Stage> stage)
{
    auto root = bc::read(bytes);
    std::string_view strings;
    MetalLibrary lib;
    for (auto& child : root.blocks)
        if (child.id == 23)
            for (auto& r : child.records)
                if (r.code == 1)
                    strings = { reinterpret_cast<const char*>(r.blob.data()),
                        r.blob.size() };
    for (auto& child : root.blocks)
        if (child.id == 8) {
            Module module(child, strings);
            for (auto& f : module.functions) {
                if (!name.empty() && module.functions.size() > 1 &&
                    name != f.name)
                    continue;
                auto kind = stage;
                Id meta = 0;
                for (auto& [key, nodes] : module.named) {
                    if (key != "air.vertex" && key != "air.fragment" &&
                        key != "air.kernel")
                        continue;
                    for (auto node : nodes) {
                        auto& desc = module.metadata.at(node);
                        if (desc.children.empty() ||
                            module.metadata.at(desc.children.front()).value !=
                                f.value)
                            continue;
                        auto found = key == "air.vertex"     ? Stage::Vertex
                                     : key == "air.fragment" ? Stage::Fragment
                                                             : Stage::Compute;
                        check(!stage || stage == found, "AIR stage mismatch");
                        kind = found;
                        meta = node;
                    }
                }
                if (kind)
                    lib.functions.push_back(Lower(module, f).run(
                        name.empty() ? f.name : std::string(name), *kind,
                        meta));
            }
        }
    check(!lib.functions.empty(), "no AIR entry point");
    return lib;
}
}
