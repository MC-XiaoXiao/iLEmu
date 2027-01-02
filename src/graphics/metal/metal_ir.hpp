// SPDX-License-Identifier: MPL-2.0

#pragma once
#include "graphics/metal_shader.hpp"
#include <bit>
#include <map>
#include <stdexcept>

namespace ilemu {
namespace metal {
    using Id = uint32_t;
    using Type = MetalType;
    using S = MetalScalar;
    using Stage = MetalStage;
    using Words = std::vector<Id>;
    inline constexpr Type u32 { S::UInt }, i32 { S::Int }, f32 { S::Float },
        boolean { S::Bool }, vec4 { S::Float, 4 };
    [[noreturn]] inline void fail(const std::string& why)
    {
        throw std::runtime_error("Metal: " + why);
    }
    inline void check(bool test, const std::string& why)
    {
        if (!test)
            fail(why);
    }
    struct Attribute {
        std::string name;
        uint32_t index { };
    };
    struct Field {
        Type type;
        std::string name;
        Attribute attribute { };
        // Storage width can differ from the widened arithmetic type.
        Id scalar_bytes { 4 };
    };
    enum class Op {
        Literal,
        Local,
        Shared,
        Input,
        Output,
        Resource,
        Access,
        Load,
        Store,
        Construct,
        Extract,
        Insert,
        Shuffle,
        Convert,
        Bitcast,
        Binary,
        Unary,
        Math,
        Select,
        Sample,
        UnpackHalf,
        FramebufferFetch,
        Read,
        Write,
        Barrier,
        Label,
        Jump,
        Branch,
        Merge,
        Loop,
        Phi,
        Return,
        Discard,
        Unreachable
    };
    struct Instruction {
        Op op;
        Type type;
        Words args;
        std::string name;
        uint32_t value;
    };
}
// Instruction IDs are one-based and local to a function. Pointers carry
// their pointee type. Access derives its storage class from the base.
// Branch labels occupy a separate namespace with zero as the entry block.
struct MetalIR {
    using Id = metal::Id;
    using Type = metal::Type;
    using Op = metal::Op;
    MetalStage stage { };
    std::string name;
    std::vector<std::vector<metal::Field>> structures;
    std::vector<MetalSampler> constant_samplers;
    struct BufferAddress {
        Id resource, offset, scalar_bytes;
    };
    std::map<Id, BufferAddress> packed_addresses;
    std::vector<metal::Instruction> code;
    // An empty schedule emits the original instruction order.
    metal::Words schedule;
    Id labels { };
    Id emit(Op op, Type t = { }, metal::Words args = { },
        std::string text = { }, uint32_t value = 0)
    {
        metal::check(code.size() < 500000, "instruction limit");
        code.push_back({ op, t, std::move(args), std::move(text), value });
        return static_cast<Id>(code.size());
    }
    Type type(Id id) const { return code.at(id - 1).type; }
    Id literal(uint32_t bits, Type t = metal::u32)
    {
        return emit(Op::Literal, t, { }, { }, bits);
    }
    Id load(Id p);
    Id access(Id p, Id index, Type t);
    void verify_resources();
    Id convert(Id v, Type to);
    Id binary(std::string op, Id a, Id b);
    Id input(Type type, metal::Attribute attr);
    void output(Id value, metal::Attribute attr);
    Id resource(
        Type type, metal::Attribute attr, bool writable, Id scalar_bytes = 4);
    Id constant_sampler(MetalSampler);
    void label(Id n) { emit(Op::Label, { }, { n }); }
    void jump(Id n) { emit(Op::Jump, { }, { n }); }
};
namespace metal {
    void structure_air_branches(MetalIR&);
    MetalFunction translate(MetalIR ir);
    MetalLibrary decode_air(std::span<const uint8_t>,
        std::string_view name = { }, std::optional<Stage> stage = { });
}
}
