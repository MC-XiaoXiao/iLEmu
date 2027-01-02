// SPDX-License-Identifier: MPL-2.0

#include "spirv_builder.hpp"

namespace ilemu::metal {
void SpirvBuilder::put(Words& dest, uint32_t opcode, const Words& operands)
{
    check(operands.size() < 65535, "SPIR-V instruction too long");
    dest.push_back((static_cast<Id>(operands.size() + 1) << 16) | opcode);
    dest.insert(dest.end(), operands.begin(), operands.end());
}
Words SpirvBuilder::string(std::string_view s)
{
    Words result(1 + s.size() / 4);
    for (size_t i = 0; i < s.size(); i++)
        result[i / 4] |= uint32_t(uint8_t(s[i])) << ((i % 4) * 8);
    return result;
}
Words SpirvBuilder::finish()
{
    Words result { 0x07230203, 0x10000, 0, next, 0 };
    for (auto section :
        { &header, &entries, &annotations, &types, &globals, &locals, &body })
        result.insert(result.end(), section->begin(), section->end());
    return result;
}
}
