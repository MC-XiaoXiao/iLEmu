// SPDX-License-Identifier: MPL-2.0
#pragma once

#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include <bit>
#include <stdexcept>
#include <type_traits>

namespace ilemu::metal_abi {
using Word = std::uint64_t;
// The device SPI exposes this table by address as well as through the
// individual limit getters. Entries are 32-bit even on LP64.
struct MTLDeviceLimits {
    uint32_t color_attachments, vertex_attributes;
    struct Stage {
        uint32_t buffers, textures, samplers, inline_bytes;
    } vertex;
    uint32_t interpolants;
    Stage fragment, compute;
    uint32_t local_memory_slots, threads_per_group, threadgroup_memory;
    float line_width, point_size;
    uint32_t visibility_offset, buffer_length, constant_alignment,
        no_copy_alignment;
    uint32_t width_1d, width_2d, height_2d, width_3d, height_3d, depth_3d;
    uint32_t cube_size, layers, linear_alignment, surface_alignment;
    uint32_t readonly_surface_alignment, device_alignment,
        readonly_device_alignment;
    uint32_t function_constants, threadgroup_alignment, interpolated_components;
    uint32_t framebuffer_bits;
};
static_assert(sizeof(MTLDeviceLimits) == 41 * 4 &&
              offsetof(MTLDeviceLimits, constant_alignment) == 0x58);
struct MTLClearColor {
    double red, green, blue, alpha;
};
struct MTLViewport {
    double originX, originY, width, height, znear, zfar;
};
struct MTLOrigin {
    Word x, y, z;
};
struct MTLSize {
    Word width, height, depth;
};
struct MTLRegion {
    MTLOrigin origin;
    MTLSize size;
};
struct MTLScissorRect {
    Word x, y, width, height;
};
struct CGSize {
    double width, height;
};
struct NSRange {
    Word location, length;
};
// Public Blocks ABI prefix. The descriptor and captures are opaque to us.
struct Block {
    Word isa;
    uint32_t flags, reserved;
    Word invoke;
};
static_assert(std::endian::native == std::endian::little);
static_assert(
    sizeof(MTLClearColor) == 32 && offsetof(MTLClearColor, alpha) == 24);
static_assert(sizeof(MTLViewport) == 48 && offsetof(MTLViewport, znear) == 32);
static_assert(sizeof(MTLOrigin) == 24 && offsetof(MTLOrigin, z) == 16);
static_assert(sizeof(MTLSize) == 24 && offsetof(MTLSize, depth) == 16);
static_assert(sizeof(MTLRegion) == 48 && offsetof(MTLRegion, size) == 24);
static_assert(
    sizeof(MTLScissorRect) == 32 && offsetof(MTLScissorRect, width) == 16);
static_assert(sizeof(CGSize) == 16 && offsetof(CGSize, height) == 8);
static_assert(sizeof(NSRange) == 16 && offsetof(NSRange, length) == 8);
static_assert(sizeof(Block) == 24 && offsetof(Block, invoke) == 16);

inline void check(
    bool condition, const char* message = "Invalid Metal argument")
{
    if (!condition)
        throw std::runtime_error(message);
}
inline uint32_t narrow(Word value)
{
    check(value <= UINT32_MAX);
    return static_cast<uint32_t>(value);
}
template <class T> T read(const AddressSpace64& memory, Word address)
{
    static_assert(std::is_trivially_copyable_v<T>);
    T value {};
    check(address && memory.copy_out(address,
                         std::as_writable_bytes(std::span { &value, 1 })),
        "Metal guest read");
    return value;
}
template <class T>
void write(AddressSpace64& memory, Word address, const T& value)
{
    static_assert(std::is_trivially_copyable_v<T>);
    check(address &&
              memory.write(address, std::as_bytes(std::span { &value, 1 })),
        "Metal guest write");
}
// x0 and x1 are self and _cmd. Each large non-HFA occupies one pointer
// slot. Darwin packs the remaining word-sized parameters on the stack.
inline Word argument(
    const AddressSpace64& memory, const Arm64State& state, size_t index)
{
    if (index < 8)
        return state.x[index];
    check(index - 8 <= (UINT64_MAX - state.sp) / 8);
    return read<Word>(memory, state.sp + (index - 8) * 8);
}
template <class T>
T indirect(
    const AddressSpace64& memory, const Arm64State& state, size_t index = 2)
{
    static_assert(sizeof(T) > 16 && !std::is_same_v<T, MTLClearColor>);
    return read<T>(memory, argument(memory, state, index));
}
template <class T>
void return_indirect(
    AddressSpace64& memory, const Arm64State& state, const T& value)
{
    static_assert(sizeof(T) > 16 && !std::is_same_v<T, MTLClearColor>);
    write(memory, state.x[8], value);
}
inline double fp(const Arm64State& state, size_t index = 0)
{
    return std::bit_cast<double>(state.v.at(index)[0]);
}
inline void set_clear_color(Arm64State& state, MTLClearColor value)
{
    auto lanes = std::bit_cast<std::array<Word, 4>>(value);
    for (size_t i = 0; i < lanes.size(); ++i)
        state.v[i][0] = lanes[i];
}
inline void set_cg_size(Arm64State& state, CGSize value)
{
    state.v[0][0] = std::bit_cast<Word>(value.width);
    state.v[1][0] = std::bit_cast<Word>(value.height);
}
inline void set_range(Arm64State& state, NSRange value, size_t first = 2)
{
    check(first < 7);
    state.x[first] = value.location;
    state.x[first + 1] = value.length;
}
inline MTLClearColor clear_color(const Arm64State& state)
{
    return { fp(state), fp(state, 1), fp(state, 2), fp(state, 3) };
}
inline CGSize cg_size(const Arm64State& state)
{
    return { fp(state), fp(state, 1) };
}
inline NSRange range(const Arm64State& state, size_t first = 2)
{
    check(first < 7);
    return { state.x[first], state.x[first + 1] };
}
}
