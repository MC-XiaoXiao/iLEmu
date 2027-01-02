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
        Id scalar_bytes { 4 };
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
        std::map<Id, Id> function_types;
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
                    t.scalar_bytes = t.half ? 2 : 4;
                    break;
                case 16:
                    t.metadata = true;
                    break;
                case 7:
                    t.type = a.at(0) == 1 ? boolean : u32;
                    t.scalar_bytes = a[0] <= 8    ? 1
                                     : a[0] <= 16 ? 2
                                     : a[0] <= 32 ? 4
                                                  : 8;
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
                    t.scalar_bytes = element.scalar_bytes;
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
                        fields.push_back({ types.at(a[i]).type, { }, { },
                            types.at(a[i]).scalar_bytes });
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
                function_types.emplace(f.value, f.type);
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
        size_t module_values { };
        unsigned call_depth { };
        std::map<Id, Words> vectors;
        std::map<Id, uint64_t> integers;
        std::vector<Attribute> outputs;
        std::map<Id, Id> direct;
        std::map<Id, Id> threadgroup;
        Id active_label { };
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
        Id zero(Type t)
        {
            if (t.array || t.scalar == S::Struct)
                return ir.literal(0, t);
            return ir.convert(ir.literal(0, { t.scalar }), t);
        }
        void constants(const Block& block)
        {
            // LLVM aggregates can refer forward to scalar constants or
            // nested aggregates in the same block. Reserve their value IDs
            // first, then emit their constructors in dependency order.
            struct Aggregate {
                Type type;
                const Args& elements;
            };
            std::map<Id, Aggregate> pending;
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
                case 4: {
                    auto n = a.at(0);
                    uint64_t bits =
                        (n & 1) ? (n == 1 ? 1ull << 63 : 0ull - (n >> 1))
                                : n >> 1;
                    v = ir.literal(Id(bits), t);
                    integers[v] = bits;
                    break;
                }
                case 11: {
                    // AIR encodes constexpr samplers as tagged integers
                    // cast to a constant-address-space sampler pointer.
                    check(a.at(0) == 10 && mod.types[ty].pointer &&
                              mod.types[ty].address == 2,
                        "AIR constant cast");
                    auto bits = integers.at(value(Id(a.at(2))));
                    check(bits >> 63, "untagged AIR sampler");
                    constexpr MetalAddress modes[] = { MetalAddress::Zero,
                        MetalAddress::Clamp, MetalAddress::Repeat,
                        MetalAddress::Mirror };
                    auto s = bits & 7, sampler_t = (bits >> 3) & 7;
                    check(s < 4 && sampler_t < 4, "AIR sampler address");
                    MetalSampler sampler;
                    sampler.s = modes[s];
                    sampler.t = modes[sampler_t];
                    sampler.linear_mag = ((bits >> 9) & 3) == 1;
                    sampler.linear_min = ((bits >> 11) & 3) == 1;
                    sampler.linear_mip = ((bits >> 13) & 3) == 2;
                    sampler.max_lod =
                        ((bits >> 13) & 3) ? half_float(Id(bits >> 40)) : 0;
                    sampler.pixel_coordinates = (bits >> 15) & 1;
                    v = ir.constant_sampler(sampler);
                    break;
                }
                case 6:
                    v = ir.literal(
                        mod.types[ty].half
                            ? std::bit_cast<Id>(half_float(Id(a.at(0))))
                            : Id(a.at(0)),
                        t);
                    break;
                case 7:
                    pending.emplace(Id(values.size()), Aggregate { t, a });
                    break;
                case 22: {
                    Words members, lanes;
                    for (auto n : a) {
                        Id x = ir.literal(
                            mod.types[ty].half
                                ? std::bit_cast<Id>(half_float(Id(n)))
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
            const auto resolve = [&](auto& self, Id index,
                                     unsigned depth) -> Id {
                if (values.at(index))
                    return value(index);
                check(depth < 32, "aggregate depth");
                const auto& entry = pending.at(index);
                Words members, lanes;
                for (auto element : entry.elements) {
                    auto member = self(self, Id(element), depth + 1);
                    members.push_back(member);
                    lanes.push_back(ir.code.at(member - 1).value);
                }
                auto v = ir.emit(Op::Construct, entry.type, std::move(members));
                vectors[v] = std::move(lanes);
                return values[index] = v;
            };
            for (auto& [index, _] : pending)
                resolve(resolve, index, 0);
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
        std::string varying(Id node) const
        {
            for (auto entry : md(node).children) {
                auto& text = md(entry).text;
                if (text.starts_with("generated(")) {
                    auto& field = md(property(node, "air.arg_name", 0)).text;
                    // Dynamic MSL and precompiled AIR stages may be mixed.
                    // The generated key mangles the field type and name.
                    if (!field.empty())
                        return "user(" + field + ")";
                    return text;
                }
                if (text.starts_with("user("))
                    return text;
            }
            return "varying";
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
                    else if (sem == "position" || sem == "point_size" ||
                             sem == "clip_distance")
                        outputs.push_back({ sem });
                    else
                        outputs.push_back({ varying(child), loc++ });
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
                } else if (sem == "render_target") {
                    auto& fields = md(node).children;
                    v = ir.input(t, { "color", number(fields.at(2), 0) });
                } else if (param.pointer) {
                    Id scalar_bytes = 4;
                    if (param.pointee != UINT32_MAX) {
                        t = type(param.pointee);
                        scalar_bytes = mod.types.at(param.pointee).scalar_bytes;
                    } else {
                        auto name =
                            md(property(node, "air.arg_type_name", 0)).text;
                        if (name.starts_with("half"))
                            scalar_bytes = 2;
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
                            param.address == 1, scalar_bytes);
                        direct[v] = v;
                    }
                } else {
                    if (sem.empty())
                        sem = ir.stage == Stage::Compute
                                  ? "thread_position_in_grid"
                              : ir.stage == Stage::Vertex && t == u32
                                  ? "vertex_id"
                                  : "varying";
                    const bool stage_input = sem == "vertex_input" ||
                                             sem == "fragment_input" ||
                                             sem == "varying";
                    if (stage_input)
                        sem = ir.stage == Stage::Fragment ? varying(node)
                                                          : "varying";
                    v = ir.input(t,
                        { sem, number(index, stage_input ? location++ : 0) });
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
                    // A packed return type can have trailing ABI padding.
                    if (!outputs.empty() && index >= outputs.size())
                        break;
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
        // Each helper has its own SSA numbering and block labels but uses the
        // module's constants. Its final block continues into the caller.
        Id inline_call(const Function& callee, const Words& args)
        {
            check(++call_depth <= 16, "AIR call depth");
            auto saved = std::move(values);
            values.assign(
                saved.begin(), saved.begin() + std::ptrdiff_t(module_values));
            values.insert(values.end(), args.begin(), args.end());
            auto result = body(callee, true);
            values = std::move(saved);
            --call_depth;
            return result;
        }
        Id call(const Args& a)
        {
            size_t i = 2;
            auto flags = a.at(1);
            if (flags & (1 << 17))
                i++;
            if (flags & (1 << 15))
                i++;
            const auto callee = ref(a.at(i++));
            auto name = mod.symbols.at(callee);
            Words args;
            for (; i < a.size(); i++)
                args.push_back(arg(a[i]));
            auto helper =
                std::ranges::find(mod.functions, callee, &Function::value);
            if (helper != mod.functions.end())
                return inline_call(*helper, args);
            if (name.starts_with("air."))
                name.erase(0, 4);
            else if (name.starts_with("llvm."))
                name.erase(0, 5);
            if (name.starts_with("fast_"))
                name.erase(0, 5);
            if (name.starts_with("convert.")) {
                check(args.size() == 1, "AIR conversion argument count");
                const auto& ft = mod.types.at(mod.function_types.at(callee));
                const auto& signature = ft.pointer
                                            ? mod.types.at(ft.pointee).signature
                                            : ft.signature;
                auto to = type(signature.at(0));
                auto from = ir.type(args.front());
                if (from.scalar == S::Bool) {
                    auto one = ir.literal(
                        to.scalar == S::Float ? std::bit_cast<Id>(1.0f) : 1u,
                        { to.scalar });
                    return ir.emit(Op::Select, to,
                        { args.front(), ir.convert(one, to), zero(to) });
                }
                auto input = args.front();
                if (from.scalar == S::UInt && name.find(".s.") != name.npos)
                    input = ir.convert(input, { S::Int, from.lanes });
                if (to.scalar == S::UInt && name.starts_with("convert.s."))
                    return ir.convert(
                        ir.convert(input, { S::Int, to.lanes }), to);
                return ir.convert(input, to);
            }
            name = name.substr(0, name.find('.'));
            if (name == "discard_fragment") {
                check(
                    ir.stage == Stage::Fragment && args.empty(), "AIR discard");
                ir.emit(Op::Discard);
                return 0;
            }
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
            if (name == "saturate") {
                check(args.size() == 1 && t.scalar == S::Float, "AIR saturate");
                auto one = ir.literal(std::bit_cast<Id>(1.0f), f32);
                return ir.emit(Op::Math, t,
                    { args[0], zero(t), ir.convert(one, t) }, "clamp");
            }
            if (name == "dot" || name == "length" || name == "distance")
                t = f32;
            if (name == "fmin")
                name = "min";
            if (name == "fmax")
                name = "max";
            return ir.emit(Op::Math, t, args, name);
        }

        Id instruction(const Record& r, const Words& labels,
            std::vector<std::pair<Id, Words>>& pending_phi)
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
                // Preserve the typed buffer access chain across LLVM pointer
                // casts. A cast to a padded vector is resolved by the load.
                const auto& target = mod.types.at(a.at(1));
                if (cast == 11 && target.pointer) {
                    if (target.pointee == UINT32_MAX)
                        return from;
                    auto want = type(target.pointee);
                    auto ptr = pointer(from);
                    // A struct, its initial field, and an array's first
                    // element have the same address but distinct IR types.
                    for (unsigned depth = 0; ir.type(ptr) != want; ++depth) {
                        check(depth < 32, "AIR pointer cast nesting");
                        auto t = ir.type(ptr);
                        if (t.array)
                            t.array = 0;
                        else if (t.scalar == S::Struct)
                            t = ir.structures.at(t.structure).at(0).type;
                        else
                            break;
                        ptr = ir.access(ptr, ir.literal(0), t);
                    }
                    return ptr;
                }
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
                check(a.size() == 1 || a.size() == 3, "branch encoding");
                if (a.size() == 1)
                    ir.jump(labels.at(a[0]));
                else
                    ir.emit(Op::Branch, { },
                        { x(2), labels.at(a[0]), labels.at(a[1]) });
                return 0;
            case 15:
                if (ir.code.empty() || ir.code.back().op != Op::Discard)
                    ir.emit(Op::Unreachable);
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
            case 20: {
                auto p = pointer(x(0));
                const auto& ins = ir.code.at(p - 1);
                Id v;
                if (ins.op == Op::Select) {
                    // Select the loaded values. SPIR-V 1.0 cannot select
                    // pointers into storage buffers.
                    auto args = ins.args;
                    auto lhs = ir.load(pointer(args.at(1)));
                    auto rhs = ir.load(pointer(args.at(2)));
                    v = ir.emit(
                        Op::Select, ir.type(lhs), { args[0], lhs, rhs });
                } else
                    v = ir.load(p);
                // Older bitcode omits the element type from the load.
                if (a.size() < 4)
                    return v;
                auto from = ir.type(v), to = type(a[1]);
                if (from == to)
                    return v;
                // The fourth lane of an aligned Metal three-vector is padding.
                if (from == Type { to.scalar, 3 } &&
                    to == Type { from.scalar, 4 })
                    return ir.emit(
                        Op::Construct, to, { v, zero({ to.scalar }) });
                check(from.lanes == to.lanes && !from.array && !to.array &&
                          from.scalar >= S::Float && from.scalar <= S::UInt &&
                          to.scalar >= S::Float && to.scalar <= S::UInt,
                    "unsupported AIR load cast");
                return ir.emit(Op::Bitcast, to, { v });
            }
            case 24:
            case 44: {
                auto p = pointer(x(0));
                auto v = x(1);
                auto t = ir.type(p);
                if (t == Type { S::Float, 3 } && ir.type(v) == vec4)
                    v = ir.emit(Op::Shuffle, t, { v, v, 0, 1, 2 });
                ir.emit(Op::Store, { }, { p, ir.convert(v, t) });
                return 0;
            }
            case 26: {
                auto t = ir.type(x(0));
                auto index = Id(a.at(1));
                return ir.emit(Op::Extract,
                    ir.structures.at(t.structure).at(index).type, { x(0) }, { },
                    index);
            }
            case 27: {
                auto aggregate = x(0);
                Words outer;
                for (size_t i = 2; i + 1 < a.size(); ++i) {
                    auto t = ir.type(aggregate);
                    auto index = Id(a[i]);
                    outer.push_back(aggregate);
                    if (t.array)
                        t.array = 0;
                    else
                        t = ir.structures.at(t.structure).at(index).type;
                    aggregate =
                        ir.emit(Op::Extract, t, { aggregate }, { }, index);
                }
                auto result = ir.emit(Op::Insert, ir.type(aggregate),
                    { aggregate, x(1) }, { }, Id(a.back()));
                while (!outer.empty()) {
                    auto base = outer.back();
                    outer.pop_back();
                    result = ir.emit(Op::Insert, ir.type(base),
                        { base, result }, { }, Id(a.at(outer.size() + 2)));
                }
                return result;
            }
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
        Id body(const Function& function, bool helper)
        {
            const auto& records = function.body->records;
            check(!records.empty() && records.front().code == 1,
                "missing AIR block count");
            const auto count = records.front().args.at(0);
            check(count && count <= 4096 && ir.labels + count <= 4096,
                "AIR block count");
            Words labels(count), tails(count);
            labels[0] = active_label;
            for (size_t i = 1; i < count; ++i)
                labels[i] = ++ir.labels;
            for (auto& child : function.body->blocks)
                if (child.id == 11)
                    constants(child);
            std::vector<std::pair<Id, Words>> pending_phi;
            Id block = 0, result = 0;
            for (auto& r : records) {
                if (r.code == 1)
                    continue;
                if (helper && r.code == 10) {
                    check(block + 1 == count, "multiple AIR helper exits");
                    if (!r.args.empty())
                        result = arg(r.args[0]);
                } else if (auto v = instruction(r, labels, pending_phi))
                    values.push_back(v);
                if (r.code == 10 || r.code == 11 || r.code == 15) {
                    tails.at(block) = active_label;
                    if (++block < count)
                        ir.label(active_label = labels[block]);
                }
            }
            check(block == count, "AIR block terminators");
            for (auto& [phi, args] : pending_phi) {
                for (size_t i = 0; i < args.size(); i += 2) {
                    args[i] = value(args[i]);
                    args[i + 1] = tails.at(args[i + 1]);
                }
                ir.code.at(phi - 1).args = std::move(args);
            }
            return result;
        }
        MetalFunction run(std::string name, Stage stage, Id meta)
        {
            ir.name = std::move(name);
            ir.stage = stage;
            if (mod.constants)
                constants(*mod.constants);
            module_values = values.size();
            parameters(meta);
            body(fn, false);
            structure_air_branches(ir);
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
