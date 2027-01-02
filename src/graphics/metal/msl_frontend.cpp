// SPDX-License-Identifier: MPL-2.0

#include "metal_ir.hpp"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdlib>

namespace ilemu::metal {
namespace {
    using Tokens = std::vector<std::string>;
    Tokens lex(std::string_view s)
    {
        check(s.size() <= 16 * 1024 * 1024, "source size");
        Tokens out;
        while (!s.empty()) {
            size_t n = 1;
            if (std::isspace((unsigned char)s[0])) {
                s.remove_prefix(1);
                continue;
            }
            if (s.starts_with("//") || s[0] == '#') {
                s.remove_prefix(std::min(s.size(), s.find('\n')));
                continue;
            }
            if (s.starts_with("/*")) {
                auto end = s.find("*/", 2);
                check(end != s.npos, "unterminated comment");
                s.remove_prefix(end + 2);
                continue;
            }
            if (std::isalpha((unsigned char)s[0]) || s[0] == '_') {
                while (n < s.size() &&
                       (std::isalnum((unsigned char)s[n]) || s[n] == '_'))
                    n++;
            } else if (std::isdigit((unsigned char)s[0]) ||
                       (s[0] == '.' && s.size() > 1 &&
                           std::isdigit((unsigned char)s[1]))) {
                while (n < s.size() &&
                       (std::isalnum((unsigned char)s[n]) || s[n] == '.' ||
                           ((s[n] == '+' || s[n] == '-') &&
                               (s[n - 1] == 'e' || s[n - 1] == 'E'))))
                    n++;
            } else
                for (auto op : { "==", "!=", "<=", ">=", "++", "--",
                         "+=", "-=", "*=", "/=", "&&", "||", "<<", ">>", "::" })
                    if (s.starts_with(op))
                        n = 2;
            out.emplace_back(s.substr(0, n));
            s.remove_prefix(n);
        }
        out.emplace_back("<eof>");
        return out;
    }
    struct Expr {
        Id id;
        bool ref { }, buffer { };
        Id swizzle_base { };
    };
    class Parser {
        Tokens tokens;
        size_t pos { };
        MetalIR ir;
        std::map<std::string, Type> types;
        std::map<std::string, Id> storage_width;
        std::map<std::string, Expr> vars;
        std::vector<std::vector<Field>> structs;
        std::vector<std::pair<size_t, size_t>> globals;
        struct Helper {
            Type result;
            std::vector<std::pair<std::string, Type>> parameters;
            size_t body;
        };
        std::map<std::string, Helper> helpers;
        std::optional<Id> bias;
        Type result { };
        Attribute returned;
        unsigned nesting { };
        struct Guard {
            unsigned& depth;
            explicit Guard(unsigned& d)
                : depth(d)
            {
                check(++depth < 192, "nesting limit");
            }
            ~Guard() { --depth; }
        };
        const std::string& peek(size_t d = 0) const
        {
            return tokens.at(pos + d);
        }
        bool eat(std::string_view s)
        {
            if (peek() != s)
                return false;
            ++pos;
            return true;
        }
        std::string take()
        {
            check(peek() != "<eof>", "unexpected end");
            return tokens[pos++];
        }
        void need(std::string_view s)
        {
            if (!eat(s))
                fail("expected " + std::string(s) + ", got " + peek());
        }
        uint32_t number()
        {
            auto s = take();
            uint32_t n { };
            auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
            check(ec == std::errc { } && end == s.data() + s.size(),
                "integer expected");
            return n;
        }
        Attribute attribute()
        {
            Attribute a;
            if (eat("[")) {
                need("[");
                a.name = take();
                if (eat("(")) {
                    if (a.name == "user")
                        a.name += "(" + take() + ")";
                    else if (a.name == "depth")
                        take();
                    else
                        a.index = number();
                    need(")");
                }
                need("]");
                need("]");
            }
            return a;
        }
        Type parse_type(Id* scalar_bytes = nullptr)
        {
            Guard guard(nesting);
            while (eat("constexpr") || eat("const") || eat("constant") ||
                   eat("device") || eat("thread") || eat("threadgroup") ||
                   eat("static")) { }
            if (eat("texture2d")) {
                need("<");
                parse_type();
                bool write = false;
                if (eat(",")) {
                    need("access");
                    need("::");
                    auto access = take();
                    write = access == "write";
                    check(write || access == "read" || access == "sample",
                        "texture access");
                }
                need(">");
                return { write ? S::StorageTexture : S::Texture };
            }
            auto name = take();
            auto it = types.find(name);
            check(it != types.end(), "unknown type " + name);
            if (scalar_bytes && storage_width.contains(name))
                *scalar_bytes = storage_width.at(name);
            return it->second;
        }
        void array(Type& t)
        {
            if (peek() == "[" && peek(1) != "[") {
                need("[");
                t.array = number();
                check(t.array > 0 && t.array <= 65536, "array length");
                need("]");
            }
        }
        const auto& fields(Type t) { return structs.at(t.structure); }
        Type element(Type t)
        {
            if (t.array)
                t.array = 0;
            else if (t.columns > 1)
                t.columns = 1;
            else {
                check(t.lanes > 1, "not indexable");
                t.lanes = 1;
            }
            return t;
        }
        Id value(Expr e)
        {
            check(!e.buffer && e.id, "value required");
            return e.ref ? ir.load(e.id) : e.id;
        }
        Id scalar(float x)
        {
            return ir.literal(std::bit_cast<uint32_t>(x), f32);
        }
        Id construct(Type t, Words args)
        {
            if (t.array) {
                check(args.size() == t.array, "array initializer");
                for (auto& a : args)
                    a = ir.convert(a, element(t));
            } else if (t.scalar == S::Struct) {
                check(args.size() == fields(t).size(), "struct initializer");
                for (size_t i = 0; i < args.size(); i++)
                    args[i] = ir.convert(args[i], fields(t)[i].type);
            } else if (args.size() == 1 && t.columns == 1)
                return ir.convert(args[0], t);
            else if (t.columns > 1 && args.size() == t.columns &&
                     ir.type(args[0]).lanes == t.lanes) {
                for (auto& a : args)
                    a = ir.convert(a, element(t));
            } else {
                Words parts;
                for (auto a : args) {
                    auto at = ir.type(a);
                    check(at.columns == 1, "matrix argument");
                    if (at.lanes == 1)
                        parts.push_back(ir.convert(a, { t.scalar }));
                    else
                        for (Id j = 0; j < at.lanes; j++)
                            parts.push_back(
                                ir.convert(ir.emit(Op::Extract, { at.scalar },
                                               { a }, { }, j),
                                    { t.scalar }));
                }
                if (t.columns > 1 && parts.size() == 1) {
                    auto diagonal = parts[0];
                    parts.clear();
                    for (Id j = 0; j < t.columns; j++)
                        for (Id i = 0; i < t.lanes; i++)
                            parts.push_back(i == j ? diagonal : scalar(0));
                }
                check(parts.size() == t.lanes * t.columns, "constructor arity");
                if (t.columns > 1) {
                    args.clear();
                    for (size_t i = 0; i < parts.size(); i += t.lanes)
                        args.push_back(ir.emit(Op::Construct, element(t),
                            Words(
                                parts.data() + i, parts.data() + i + t.lanes)));
                } else
                    args = std::move(parts);
            }
            return ir.emit(Op::Construct, t, std::move(args));
        }
        Words arguments(std::string_view close)
        {
            Words args;
            if (!eat(close)) {
                do {
                    args.push_back(value(expression()));
                } while (eat(",") && peek() != close);
                need(close);
            }
            return args;
        }
        void helper()
        {
            auto type = parse_type();
            auto name = take();
            Helper h { type, { }, 0 };
            need("(");
            if (!eat(")")) {
                do {
                    auto arg = parse_type();
                    h.parameters.emplace_back(take(), arg);
                } while (eat(","));
                need(")");
            }
            h.body = pos;
            need("{");
            int depth = 1;
            while (depth) {
                auto token = take();
                depth += (token == "{") - (token == "}");
            }
            check(
                helpers.emplace(name, std::move(h)).second, "duplicate helper");
        }
        Id inline_call(const Helper& h, const Words& args)
        {
            Guard guard(nesting);
            check(args.size() == h.parameters.size(), "helper argument count");
            auto outer = vars;
            auto resume = pos;
            for (size_t i = 0; i < args.size(); ++i) {
                auto& [name, type] = h.parameters[i];
                // By-value parameters are mutable copies, including when
                // the caller passed a shader input or a constant.
                auto local = ir.emit(Op::Local, type);
                ir.emit(Op::Store, { }, { local, ir.convert(args[i], type) });
                vars[name] = { local, true };
            }
            pos = h.body;
            need("{");
            while (!eat("return")) {
                check(peek() != "}" && !statement(), "missing helper return");
            }
            auto value = ir.convert(initializer(h.result), h.result);
            need(";");
            need("}");
            pos = resume;
            vars = std::move(outer);
            return value;
        }
        Expr function(std::string name)
        {
            if (name == "threadgroup_barrier") {
                do {
                    need("mem_flags");
                    need("::");
                    auto flag = take();
                    check(flag == "mem_threadgroup" || flag == "mem_device" ||
                              flag == "mem_texture" || flag == "mem_none",
                        "barrier flags");
                } while (eat("|"));
                need(")");
                return { ir.emit(Op::Barrier) };
            }
            auto args = arguments(")");
            if (types.contains(name))
                return { construct(types.at(name), args) };
            if (auto it = helpers.find(name); it != helpers.end())
                return { inline_call(it->second, args) };
            check(!args.empty(), "empty intrinsic");
            auto t = ir.type(args[0]);
            if (name == "level")
                return { ir.convert(args[0], f32) };
            if (name == "bias") {
                bias = ir.convert(args[0], f32);
                return { *bias };
            }
            if (name == "saturate") {
                name = "clamp";
                args.push_back(scalar(0));
                args.push_back(scalar(1));
            }
            if (name == "select") {
                check(args.size() == 3, "select arguments");
                auto cond = ir.convert(args[2], { S::Bool, t.lanes });
                return { ir.emit(
                    Op::Select, t, { cond, ir.convert(args[1], t), args[0] }) };
            }
            for (auto& arg : args)
                arg = ir.convert(arg, t);
            if (name == "dot" || name == "length" || name == "distance")
                t = f32;
            return { ir.emit(Op::Math, t, args, name) };
        }
        Expr primary()
        {
            Guard guard(nesting);
            if (eat("(")) {
                if (types.contains(peek()) && peek(1) == ")") {
                    auto t = parse_type();
                    need(")");
                    return { ir.convert(value(postfix()), t) };
                }
                auto e = expression();
                need(")");
                return e;
            }
            if (peek() == "-" || peek() == "!" || peek() == "~" ||
                peek() == "+" || peek() == "++" || peek() == "--") {
                auto op = take();
                auto e = postfix();
                Id v = value(e);
                if (op == "++" || op == "--")
                    return update(e, op, false);
                return {
                    op == "+" ? v : ir.emit(Op::Unary, ir.type(v), { v }, op)
                };
            }
            auto name = take();
            if (eat("::"))
                name = take();
            if (eat("("))
                return function(name);
            if (types.contains(name) && peek() == "{")
                return { initializer(types.at(name)) };
            if (name == "true" || name == "false")
                return { ir.literal(name == "true", boolean) };
            if (std::isdigit((unsigned char)name[0]) || name[0] == '.') {
                if (!name.starts_with("0x") &&
                    name.find_first_of(".eEfh") != name.npos)
                    return { scalar(std::strtof(name.c_str(), nullptr)) };
                return { ir.literal(
                    static_cast<Id>(std::strtoull(name.c_str(), nullptr, 0)),
                    name.ends_with('u') || name.ends_with('U') ? u32 : i32) };
            }
            auto it = vars.find(name);
            check(it != vars.end(), "unknown variable " + name);
            return it->second;
        }
        Expr update(Expr e, const std::string& op, bool post)
        {
            check(e.ref, "lvalue required");
            Id old = value(e),
               v = ir.binary(op.substr(0, 1), old, ir.literal(1, i32));
            v = ir.convert(v, ir.type(old));
            ir.emit(Op::Store, { }, { e.id, v });
            return { post ? old : v };
        }
        Expr postfix()
        {
            auto e = primary();
            while (true) {
                Type t = ir.type(e.id);
                if (eat("[")) {
                    Id i = value(expression());
                    need("]");
                    Type el = e.buffer ? t : element(t);
                    if (e.ref)
                        e = { ir.access(e.id, i, el), true };
                    else
                        e = { ir.emit(Op::Extract, el, { e.id, i }) };
                } else if (eat(".")) {
                    auto member = take();
                    if (eat("(")) {
                        auto args = arguments(")");
                        Id image = value(e);
                        if (member == "sample") {
                            check(args.size() == 2 || args.size() == 3,
                                "sample arguments");
                            args.insert(args.begin(), image);
                            bool biased =
                                args.size() == 4 && bias == args.back();
                            bias.reset();
                            e = { ir.emit(
                                Op::Sample, vec4, args, biased ? "bias" : "") };
                        } else if (member == "read") {
                            check(args.size() == 1 || args.size() == 2,
                                "read arguments");
                            args.insert(args.begin(), image);
                            e = { ir.emit(Op::Read, vec4, args) };
                        } else if (member == "write") {
                            check(args.size() == 2, "write arguments");
                            return { ir.emit(
                                Op::Write, { }, { image, args[1], args[0] }) };
                        } else
                            fail("texture method " + member);
                    } else if (t.scalar == S::Struct) {
                        auto& fs = fields(t);
                        auto it = std::ranges::find(fs, member, &Field::name);
                        check(it != fs.end(), "unknown member " + member);
                        Id i = static_cast<Id>(it - fs.begin());
                        if (e.ref)
                            e = { ir.access(e.id, ir.literal(i), it->type),
                                true };
                        else if (ir.code.at(e.id - 1).op == Op::Construct)
                            e = { ir.code.at(e.id - 1).args.at(i) };
                        else
                            e = { ir.emit(
                                Op::Extract, it->type, { e.id }, { }, i) };
                    } else {
                        check(member.size() <= 4, "swizzle length");
                        Words lanes;
                        for (char c : member) {
                            auto k = std::string_view("xyzw").find(c);
                            if (k == member.npos)
                                k = std::string_view("rgba").find(c);
                            check(k < t.lanes, "swizzle component");
                            lanes.push_back(static_cast<Id>(k));
                        }
                        if (lanes.size() == 1 && e.ref)
                            e = { ir.access(
                                      e.id, ir.literal(lanes[0]), { t.scalar }),
                                true };
                        else {
                            Id v = value(e);
                            if (lanes.size() == 1)
                                e = { ir.emit(Op::Extract, { t.scalar }, { v },
                                    { }, lanes[0]) };
                            else {
                                t.lanes = static_cast<Id>(lanes.size());
                                lanes.insert(lanes.begin(), { v, v });
                                e = { ir.emit(Op::Shuffle, t, lanes), false,
                                    false, e.ref ? e.id : 0 };
                            }
                        }
                    }
                } else if (peek() == "++" || peek() == "--")
                    e = update(e, take(), true);
                else
                    return e;
            }
        }
        Expr expression(int min = 1)
        {
            Guard guard(nesting);
            static const std::map<std::string, int> prec = { { "=", 1 },
                { "+=", 1 }, { "-=", 1 }, { "*=", 1 }, { "/=", 1 }, { "?", 2 },
                { "||", 3 }, { "&&", 4 }, { "|", 5 }, { "^", 6 }, { "&", 7 },
                { "==", 8 }, { "!=", 8 }, { "<", 9 }, { ">", 9 }, { "<=", 9 },
                { ">=", 9 }, { "<<", 10 }, { ">>", 10 }, { "+", 11 },
                { "-", 11 }, { "*", 12 }, { "/", 12 }, { "%", 12 } };
            auto lhs = postfix();
            while (prec.contains(peek()) && prec.at(peek()) >= min) {
                auto op = take();
                int p = prec.at(op);
                if (op == "?") {
                    auto a = value(expression());
                    need(":");
                    auto b = value(expression(p));
                    auto t = ir.type(a);
                    Id cond = value(lhs);
                    if (t.lanes > 1 && ir.type(cond).lanes == 1)
                        cond = ir.convert(cond, { S::Bool, t.lanes });
                    lhs = { ir.emit(
                        Op::Select, t, { cond, a, ir.convert(b, t) }) };
                    continue;
                }
                auto rhs = value(expression(p + (p != 1)));
                if (p == 1) {
                    check((lhs.ref || lhs.swizzle_base) && !lhs.buffer,
                        "assignment to non-lvalue");
                    if (op != "=")
                        rhs = ir.binary(op.substr(0, 1), value(lhs), rhs);
                    rhs = ir.convert(rhs, ir.type(lhs.id));
                    if (lhs.swizzle_base) {
                        auto indices = ir.code.at(lhs.id - 1).args;
                        auto base = lhs.swizzle_base;
                        auto type = ir.type(base);
                        auto v = ir.load(base);
                        unsigned mask = 0;
                        for (size_t i = 2; i < indices.size(); ++i) {
                            auto lane = indices[i];
                            check(!(mask & (1u << lane)),
                                "duplicate swizzle assignment");
                            mask |= 1u << lane;
                            auto part = ir.emit(Op::Extract, { type.scalar },
                                { rhs }, { }, Id(i - 2));
                            v = ir.emit(
                                Op::Insert, type, { v, part }, { }, lane);
                        }
                        ir.emit(Op::Store, { }, { base, v });
                    } else
                        ir.emit(Op::Store, { }, { lhs.id, rhs });
                    lhs = { rhs };
                } else
                    lhs = { ir.binary(op, value(lhs), rhs) };
            }
            return lhs;
        }
        Id initializer(Type t)
        {
            Guard guard(nesting);
            if (!eat("{"))
                return value(expression());
            Words items;
            while (!eat("}")) {
                Type child = t.array ? element(t)
                             : t.scalar == S::Struct
                                 ? fields(t).at(items.size()).type
                                 : Type { t.scalar };
                items.push_back(initializer(child));
                if (!eat(",")) {
                    need("}");
                    break;
                }
            }
            return construct(t, items);
        }
        void sampler_declaration()
        {
            need("constexpr");
            need("sampler");
            auto name = take();
            MetalSampler sampler;
            if (eat("(") && !eat(")")) {
                do {
                    auto key = take();
                    need("::");
                    auto mode = take();
                    if (key == "filter" || key == "min_filter" ||
                        key == "mag_filter") {
                        check(mode == "linear" || mode == "nearest",
                            "sampler filter");
                        if (key != "mag_filter")
                            sampler.linear_min = mode == "linear";
                        if (key != "min_filter")
                            sampler.linear_mag = mode == "linear";
                    } else if (key == "coord") {
                        check(mode == "pixel" || mode == "normalized",
                            "sampler coordinates");
                        sampler.pixel_coordinates = mode == "pixel";
                    } else if (key == "mip_filter") {
                        check(mode == "linear" || mode == "nearest" ||
                                  mode == "none",
                            "sampler mip filter");
                        sampler.linear_mip = mode == "linear";
                        sampler.max_lod = mode == "none" ? 0.0f : 65504.0f;
                    } else {
                        check(key == "address" || key == "s_address" ||
                                  key == "t_address",
                            "sampler property");
                        static const std::map<std::string, MetalAddress> modes {
                            { "clamp_to_zero", MetalAddress::Zero },
                            { "clamp_to_edge", MetalAddress::Clamp },
                            { "repeat", MetalAddress::Repeat },
                            { "mirrored_repeat", MetalAddress::Mirror }
                        };
                        if (key != "t_address")
                            sampler.s = modes.at(mode);
                        if (key != "s_address")
                            sampler.t = modes.at(mode);
                    }
                } while (eat(","));
                need(")");
            }
            need(";");
            vars[name] = { ir.constant_sampler(sampler) };
        }
        void declaration()
        {
            if (peek() == "constexpr" && peek(1) == "sampler")
                return sampler_declaration();
            bool shared = peek() == "threadgroup";
            bool infer = eat("auto");
            auto base = infer ? Type { } : parse_type();
            do {
                auto t = base;
                auto name = take();
                array(t);
                Id initial = 0;
                if (eat("=")) {
                    initial = initializer(t);
                    if (infer)
                        t = ir.type(initial);
                } else if (peek() == "{")
                    initial = initializer(t);
                Id local = ir.emit(shared ? Op::Shared : Op::Local, t);
                vars[name] = { local, true };
                if (initial)
                    ir.emit(Op::Store, { }, { local, ir.convert(initial, t) });
            } while (eat(","));
            need(";");
        }
        void outputs(Id v)
        {
            if (result.scalar != S::Struct) {
                if (returned.name.empty())
                    returned.name =
                        ir.stage == Stage::Vertex ? "position" : "color";
                ir.output(ir.convert(v, result), returned);
                return;
            }
            Id location = 0, index = 0;
            for (auto& field : fields(result)) {
                auto a = field.attribute;
                if (a.name.empty() && ir.stage == Stage::Vertex)
                    a.name = "user(" + field.name + ")";
                if (a.name.empty() || a.name.starts_with("user("))
                    a.index = location++;
                ir.output(
                    ir.emit(Op::Extract, field.type, { v }, { }, index++), a);
            }
        }
        bool statement()
        {
            Guard guard(nesting);
            if (eat("{")) {
                auto outer = vars;
                bool done = false;
                while (!eat("}")) {
                    check(!done, "unreachable statement");
                    done = statement();
                }
                vars = std::move(outer);
                return done;
            }
            if (eat("return")) {
                if (peek() != ";") {
                    check(result.scalar != S::Void,
                        "void shader returned a value");
                    outputs(initializer(result));
                } else
                    check(result.scalar == S::Void, "missing return value");
                need(";");
                ir.emit(Op::Return);
                return true;
            }
            if (eat("if")) {
                need("(");
                Id c = value(expression());
                need(")");
                Id yes = ++ir.labels, no = ++ir.labels, end = ++ir.labels;
                ir.emit(Op::Merge, { }, { end });
                ir.emit(Op::Branch, { }, { c, yes, no });
                ir.label(yes);
                bool y = statement();
                if (!y)
                    ir.jump(end);
                ir.label(no);
                bool n = eat("else") && statement();
                if (!n)
                    ir.jump(end);
                ir.label(end);
                if (y && n) {
                    ir.emit(Op::Return);
                    return true;
                }
                return false;
            }
            if (peek() == "for" || peek() == "while") {
                bool loop = take() == "for";
                auto outer = vars;
                need("(");
                if (loop)
                    statement();
                Id head = ++ir.labels, body = ++ir.labels, next = ++ir.labels,
                   end = ++ir.labels;
                ir.jump(head);
                ir.label(head);
                Id c = peek() == ";" ? ir.literal(1, boolean)
                                     : value(expression());
                ir.emit(Op::Loop, { }, { end, next });
                ir.emit(Op::Branch, { }, { c, body, end });
                size_t step = 0;
                if (loop) {
                    need(";");
                    step = pos;
                    int level = 0;
                    while (peek() != ")" || level) {
                        auto token = take();
                        level += (token == "(") - (token == ")");
                    }
                }
                need(")");
                ir.label(body);
                if (!statement())
                    ir.jump(next);
                ir.label(next);
                if (loop) {
                    size_t resume = pos;
                    pos = step;
                    if (peek() != ")")
                        expression();
                    need(")");
                    pos = resume;
                }
                ir.jump(head);
                ir.label(end);
                vars = std::move(outer);
                return false;
            }
            if (eat(";"))
                return false;
            if (types.contains(peek()) || peek() == "constexpr" ||
                peek() == "const" || peek() == "threadgroup" ||
                peek() == "constant" || peek() == "auto" || peek() == "static")
                declaration();
            else {
                expression();
                need(";");
            }
            return false;
        }
        void parameter()
        {
            bool device = peek() == "device" && peek(1) != "const";
            Id scalar_bytes = 4;
            auto type = parse_type(&scalar_bytes);
            bool ptr = eat("*");
            eat("&");
            auto name = take();
            auto a = attribute();
            if (a.name == "buffer" || a.name == "texture" ||
                a.name == "sampler") {
                check((a.name == "texture" &&
                          (type.scalar == S::Texture ||
                              type.scalar == S::StorageTexture)) ||
                          (a.name == "sampler" && type.scalar == S::Sampler) ||
                          (a.name == "buffer" && type.scalar <= S::Struct),
                    "resource type mismatch");
                auto r = ir.resource(
                    type, a, device || type.scalar == S::StorageTexture, scalar_bytes);
                if (a.name == "buffer" && !ptr)
                    r = ir.access(r, ir.literal(0), type);
                vars[name] = { r, true, ptr };
                return;
            }
            if (a.name == "stage_in") {
                Words members;
                Id loc = 0;
                for (auto& f : fields(type)) {
                    auto attr = f.attribute;
                    if (attr.name.empty() && ir.stage == Stage::Fragment)
                        attr.name = "user(" + f.name + ")";
                    if (attr.name.empty() || attr.name.starts_with("user("))
                        attr.index = loc++;
                    members.push_back(ir.input(f.type, attr));
                }
                vars[name] = { construct(type, members) };
                return;
            }
            check(!a.name.empty(), "parameter attribute missing");
            vars[name] = { ir.input(type, a) };
        }

    public:
        explicit Parser(std::string_view source)
            : tokens(lex(source))
        {
            types["void"] = { };
            types["sampler"] = { S::Sampler };
            for (auto [name, s] :
                std::map<std::string, S> { { "float", S::Float },
                    { "half", S::Float }, { "uint", S::UInt },
                    { "int", S::Int }, { "bool", S::Bool } }) {
                types[name] = { s };
                for (Id i = 2; i <= 4; i++) {
                    types[name + std::to_string(i)] = { s, i };
                    if (s == S::Float)
                        for (Id j = 2; j <= 4; j++)
                            types[name + std::to_string(i) + "x" +
                                  std::to_string(j)] = { s, j, i };
                }
            }
            for (const auto& [name, type] : types)
                if (name.starts_with("half"))
                    storage_width[name] = 2;
        }
        MetalLibrary run()
        {
            MetalLibrary lib;
            while (peek() != "<eof>") {
                if (eat("typedef")) {
                    Id scalar_bytes = 4;
                    auto t = parse_type(&scalar_bytes);
                    auto name = take();
                    types[name] = t;
                    storage_width[name] = scalar_bytes;
                    need(";");
                    continue;
                }
                if (eat("inline") ||
                    (types.contains(peek()) && peek(2) == "(")) {
                    helper();
                    continue;
                }
                if (eat("using")) {
                    while (!eat(";"))
                        take();
                    continue;
                }
                if (eat("struct")) {
                    auto name = take();
                    need("{");
                    std::vector<Field> fs;
                    while (!eat("}")) {
                        Id scalar_bytes = 4;
                        auto t = parse_type(&scalar_bytes);
                        auto field = take();
                        array(t);
                        fs.push_back({ t, field, attribute(), scalar_bytes });
                        need(";");
                    }
                    need(";");
                    types[name] = { S::Struct, 1, 1,
                        static_cast<Id>(structs.size()) };
                    structs.push_back(std::move(fs));
                    continue;
                }
                if (peek() == "constexpr" || peek() == "constant" ||
                    peek() == "static" || peek() == "const") {
                    size_t begin = pos;
                    while (!eat(";"))
                        take();
                    globals.emplace_back(begin, pos);
                    continue;
                }
                ir = { };
                vars.clear();
                ir.structures = structs;
                auto stage = take();
                check(stage == "vertex" || stage == "fragment" ||
                          stage == "kernel",
                    "expected shader stage");
                ir.stage = stage == "kernel"   ? Stage::Compute
                           : stage == "vertex" ? Stage::Vertex
                                               : Stage::Fragment;
                result = parse_type();
                ir.name = take();
                need("(");
                if (!eat(")")) {
                    do {
                        parameter();
                    } while (eat(","));
                    need(")");
                }
                returned = attribute();
                auto start = pos;
                for (auto [begin, end] : globals) {
                    pos = begin;
                    declaration();
                    check(pos == end, "global declaration");
                }
                pos = start;
                if (!statement()) {
                    check(result.scalar == S::Void, "missing return");
                    ir.emit(Op::Return);
                }
                check(std::ranges::none_of(lib.functions,
                          [&](const auto& f) { return f.name == ir.name; }),
                    "duplicate shader name");
                lib.functions.push_back(translate(std::move(ir)));
            }
            check(!lib.functions.empty(), "empty source");
            return lib;
        }
    };
}
}
namespace ilemu {
MetalLibrary MetalShaderTranslator::compile_msl(std::string_view source) const
{
    return metal::Parser(source).run();
}
}
