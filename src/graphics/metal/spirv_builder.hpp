// SPDX-License-Identifier: MPL-2.0

#pragma once
#include "metal_ir.hpp"
namespace ilemu::metal {
// Sections follow SPIR-V logical module order. Allocate forward references
// independently from serialization (notably branch labels and phi operands).
class SpirvBuilder {
    Id next { 1 };

public:
    Words header, entries, annotations, types, globals, locals, body;
    Id id() { return next++; }
    static void put(Words& dest, uint32_t opcode, const Words& operands);
    static Words string(std::string_view);
    Words finish();
};
}
