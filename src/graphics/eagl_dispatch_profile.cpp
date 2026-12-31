// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Recognize the EAGL context and dispatch-table calling conventions.

#include "graphics/eagl_dispatch_profile.hpp"

#include "foundation/dyld_shared_cache.hpp"
#include "foundation/macho.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <string>

namespace ilemu {
namespace {

    std::optional<EaglContextFirstArm64Profile::QuartzCoreBitmap>
    quartzcore_bitmap_profile(const DyldSharedCache& cache, std::uint32_t texture_slot)
    {
        // This QuartzCore image uses a context-first GLI table and a
        // bitmap image containing a variable-length array of row pitches.
        constexpr std::array uuid {
            std::byte { 0x8e }, std::byte { 0xfb }, std::byte { 0x09 }, std::byte { 0xef },
            std::byte { 0xcb }, std::byte { 0xbd }, std::byte { 0x33 }, std::byte { 0x0c },
            std::byte { 0xbc }, std::byte { 0x93 }, std::byte { 0x92 }, std::byte { 0xdc },
            std::byte { 0x26 }, std::byte { 0xfe }, std::byte { 0x56 }, std::byte { 0x6f },
        };
        const auto info = cache.find_image(
            "/System/Library/Frameworks/QuartzCore.framework/QuartzCore");
        if (!info)
            return std::nullopt;
        const auto image = cache.parse_arm64_image(info->index);
        if (!image)
            return std::nullopt;
        const auto text = std::ranges::find(image->segments(), "__TEXT", &MachSegment64::name);
        const auto data = std::ranges::find(image->segments(), "__DATA", &MachSegment64::name);
        constexpr auto bitmap_vtable_offset = 0x31e0U;
        if (text == image->segments().end() || !(text->initial_protection & 4) ||
            data == image->segments().end() || data->file_size < bitmap_vtable_offset + 8U ||
            data->vm_address > std::numeric_limits<std::uint64_t>::max() - bitmap_vtable_offset)
            return std::nullopt;

        const auto bytes = image->bytes();
        if (text->file_offset > bytes.size() ||
            text->file_size > bytes.size() - text->file_offset)
            return std::nullopt;
        const auto code = bytes.subspan(text->file_offset, text->file_size);
        const auto matches = [&](std::size_t offset, std::uint32_t expected) {
            static_assert(std::endian::native == std::endian::little);
            if (offset > code.size() || code.size() - offset < sizeof(expected))
                return false;
            std::uint32_t value;
            std::memcpy(&value, code.data() + offset, sizeof(value));
            return value == expected;
        };

        using Profile = EaglContextFirstArm64Profile;
        // A leading context pointer precedes the indexed GLI functions.
        const auto load_x8 = 0xf9400368U | ((texture_slot + 1U) << 10U);
        const auto load_x9 = load_x8 | 1U;
        constexpr auto loop_branch = 0xd63f0100U;   // BLR X8
        constexpr auto single_branch = 0xd63f0120U; // BLR X9
        if (image->uuid() != uuid) {
            // Later context tables share a BLR between TexImage2D and
            // TexSubImage2D. Recognize the producer and consumer together,
            // independently of their positions in the shared cache.
            auto word = [&](std::size_t offset) {
                std::uint32_t value;
                std::memcpy(&value, code.data() + offset, sizeof(value));
                return value;
            };
            std::uint64_t vtable = 0;
            std::size_t loop = 0, single = 0;
            std::size_t reverse_loop = 0, reverse_single = 0;
            for (std::size_t i = 16; i + 4 <= code.size(); i += 4) {
                const auto instruction = word(i);
                if (instruction == 0xa903e6baU && // STP X26,X25,[X21,#0x38]
                    matches(i - 4, 0xf90002a8U) && matches(i - 8, 0x91004108U) &&
                    matches(i + 20, 0x3901c6b4U) && // level count at +0x71
                    matches(i + 128, 0x9101e2a8U) && matches(i + 136, 0xf8008509U)) {
                    const auto page = word(i - 16), add = word(i - 12);
                    if ((page & 0x9f00001fU) != 0x90000008U ||
                        (add & 0xffc003ffU) != 0x91000108U)
                        continue;
                    const auto imm = ((page >> 29) & 3U) | ((page >> 3) & 0x1ffffcU);
                    const auto delta = static_cast<std::int64_t>(imm ^ 0x100000U) - 0x100000;
                    const auto pc = (text->vm_address + i - 16) & ~0xfffULL;
                    const auto address = pc + static_cast<std::uint64_t>(delta * 4096) +
                        ((add >> 10) & 0xfffU) + 16U;
                    // Split caches may place immutable C++ tables in __DATA_CONST.
                    if (!std::ranges::any_of(image->segments(), [&](const auto& segment) {
                            return (segment.name == "__DATA" || segment.name == "__DATA_CONST") &&
                                segment.file_size >= 8 && address >= segment.vm_address &&
                                address - segment.vm_address <= segment.file_size - 8;
                        }))
                        continue;
                    if (vtable)
                        return std::nullopt;
                    vtable = address;
                }
                // The single-level path can precede the mip loop. Here
                // X0 is hoisted above the TexSubImage/TexImage branch,
                // and the loop indexes a spilled row-pitch array.
                if (instruction == load_x8 && i >= 72 && matches(i - 72, 0xf9403e89U) &&
                    matches(i - 52, 0xf9400360U) && matches(i + 4, 0x79407aa1U) &&
                    matches(i + 12, 0x52800002U) && matches(i + 20, 0xf90007fcU) &&
                    matches(i + 40, loop_branch))
                    reverse_single = i;
                if (instruction != load_x8 || !matches(i + 4, 0xf9400360U) ||
                    !matches(i + 8, 0x79407aa1U))
                    continue;
                if (matches(i + 16, 0xf90007fcU) && matches(i + 28, 0xaa1903e2U) &&
                    matches(i + 48, loop_branch) && matches(i + 60, 0xf9400fe9U) &&
                    matches(i + 64, 0xf8797929U) && matches(i + 68, 0x9b08713cU))
                    reverse_loop = i;
                if (matches(i + 12, 0xf90007fcU) && matches(i + 24, 0xaa1903e2U) &&
                    matches(i + 48, loop_branch) && matches(i + 60, 0x8b394e89U) &&
                    matches(i + 64, 0xf9403d29U) && matches(i + 68, 0x9b08713cU))
                    loop = i;
                if (matches(i + 16, 0x52800002U) && matches(i + 20, 0xf90007fcU) &&
                    matches(i + 44, loop_branch) && i >= 76 && matches(i - 76, 0xf9403e89U))
                    single = i;
            }
            std::size_t single_return = 48;
            if (reverse_loop && reverse_single && reverse_loop > reverse_single &&
                reverse_loop - reverse_single <= 512) {
                loop = reverse_loop;
                single = reverse_single;
                single_return = 44;
            } else if (!loop || !single || single <= loop || single - loop > 512) {
                return std::nullopt;
            }
            if (!vtable)
                return std::nullopt;
            const auto address = text->vm_address;
            return Profile::QuartzCoreBitmap {
                .uploads = { {
                    { address + loop, address + loop + 52, load_x8, loop_branch, true },
                    { address + single, address + single + single_return, load_x8, loop_branch, false },
                } },
                .vtable = vtable,
            };
        }
        constexpr auto loop_load = 0x261f4U, loop_call = 0x26254U;
        constexpr auto single_load = 0x262e4U, single_call = 0x26310U;
        if (text->vm_address > std::numeric_limits<std::uint64_t>::max() - single_call - 4U ||
            !matches(loop_load, load_x8) || !matches(loop_call, loop_branch) ||
            !matches(single_load, load_x9) || !matches(single_call, single_branch) ||
            !matches(0x24dc4U, 0xa903e6baU) || // Store the pixel base at image + 0x38.
            !matches(0x24e4cU, 0xf8008509U))   // Store the producer's row bytes.
            return std::nullopt;
        const auto address = text->vm_address;
        return Profile::QuartzCoreBitmap {
            .uploads = { {
                { address + loop_load, address + loop_call + 4U, load_x8, loop_branch, true },
                { address + single_load, address + single_call + 4U, load_x9, single_branch, false },
            } },
            .vtable = data->vm_address + bitmap_vtable_offset,
        };
    }

    std::uint32_t thumb_modified_immediate(std::uint32_t imm12)
    {
        const auto byte = imm12 & 0xffU;
        switch (imm12 >> 8U) {
        case 0: return byte;
        case 1: return (byte << 16U) | byte;
        case 2: return (byte << 24U) | (byte << 8U);
        case 3: return byte * 0x01010101U;
        default:
            return std::rotr(0x80U | (imm12 & 0x7fU),
                static_cast<int>((imm12 >> 7U) & 31U));
        }
    }
}

std::span<const std::uint8_t> EaglContextFirstArm32Profile::guest_frontend()
{
#ifdef ILEMU_GLES_GUEST_GLI
    static constexpr std::uint8_t image[] {
#include "gles_guest_gli.inc"
    };
    return image;
#else
    return {};
#endif
}

std::optional<EaglContextFirstArm32Profile>
EaglContextFirstArm32Profile::from_dispatch_bytes(std::uint32_t bytes)
{
    if (bytes == 0xe24U || bytes == 0xe48U || bytes == 0x102cU)
        return EaglContextFirstArm32Profile { bytes };
    return std::nullopt;
}

std::optional<std::uint32_t> EaglContextFirstArm32Profile::client_api(
    std::uint32_t flags) const
{
    const bool extended_api = dispatch_bytes_ == 0x102cU;
    const auto api_flags = flags & (extended_api ? 0x78U : 0x0cU);
    if (api_flags == (extended_api ? 0x10U : 0x04U))
        return 1U;
    if (api_flags == (extended_api ? 0x20U : 0x08U))
        return 2U;
    if (extended_api && api_flags == 0x40U)
        return 3U;
    return std::nullopt;
}

std::optional<std::uint32_t> EaglContextFirstArm32Profile::dispatch_slot(
    std::span<const std::byte> code) const
{
    const auto halfword = [&](std::size_t offset) {
        return std::to_integer<std::uint32_t>(code[offset]) |
               (std::to_integer<std::uint32_t>(code[offset + 1U]) << 8U);
    };
    std::array<bool, 16> private_context { };
    std::array<std::optional<std::uint32_t>, 16> function_offsets { };
    std::array<std::optional<std::uint32_t>, 16> immediates { };
    std::optional<std::uint32_t> tls_register;
    const auto write_immediate = [&](std::uint32_t rd, std::uint32_t value) {
        private_context[rd] = false;
        function_offsets[rd].reset();
        immediates[rd] = value;
    };
    bool passes_context = false;
    for (std::size_t offset = 0; offset + 2U <= code.size();) {
        const auto first = halfword(offset);
        const bool wide = (first & 0xf800U) >= 0xe800U;
        if (wide && offset + 4U > code.size())
            return std::nullopt;
        const auto second = wide ? halfword(offset + 2U) : 0U;
        // Follow the non-null context path. Some wrappers use ITT EQ to
        // return zero in r0, which still holds the private context on the
        // path that reaches the dispatch load.
        if (private_context[0] && first == 0xbf04U &&
            offset + 6U <= code.size() && halfword(offset + 2U) == 0x2000U &&
            halfword(offset + 4U) == 0x4770U) {
            offset += 6U;
            continue;
        }
        std::optional<std::uint32_t> base;
        std::uint32_t destination { };
        std::uint32_t immediate { };
        if (wide && first == 0xee1dU && (second & 0x0fffU) == 0x0f70U) {
            tls_register = second >> 12U; // MRC p15, 0, Rt, c13, c0, 3
            private_context[*tls_register] = false;
            function_offsets[*tls_register].reset();
            immediates[*tls_register].reset();
        } else if ((first & 0xf800U) == 0x2000U) { // MOVS
            write_immediate((first >> 8U) & 7U, first & 0xffU);
        } else if ((second & 0x8000U) == 0U &&
                   ((first & 0xfbf0U) == 0xf240U ||
                       (first & 0xfbefU) == 0xf04fU)) {
            const auto imm12 = (((first >> 10U) & 1U) << 11U) |
                               (((second >> 12U) & 7U) << 8U) | (second & 0xffU);
            const auto value = (first & 0xfbf0U) == 0xf240U
                ? ((first & 15U) << 12U) | imm12 // MOVW
                : thumb_modified_immediate(imm12); // MOV{S}.W
            write_immediate((second >> 8U) & 15U, value);
        } else if ((first & 0xfe00U) == 0x5800U ||
                   ((first & 0xfff0U) == 0xf850U && (second & 0x0fc0U) == 0U)) {
            // Large tables need a register offset. Read both operands before
            // overwriting Rt, which is often also the index register.
            auto rn = wide ? first & 15U : (first >> 3U) & 7U;
            auto rm = wide ? second & 15U : (first >> 6U) & 7U;
            if (!wide && private_context[rm])
                std::swap(rn, rm);
            const auto shift = wide ? (second >> 4U) & 3U : 0U;
            destination = wide ? second >> 12U : first & 7U;
            base = rn;
            if (private_context[rn] && immediates[rm] &&
                *immediates[rm] <= (std::numeric_limits<std::uint32_t>::max() >> shift))
                immediate = *immediates[rm] << shift;
        } else if (!wide && (first & 0xf800U) == 0x6800U) {
            base = (first >> 3U) & 7U;
            destination = first & 7U;
            immediate = ((first >> 6U) & 31U) * 4U;
        } else if (wide && (first & 0xfff0U) == 0xf8d0U) {
            base = first & 15U;
            destination = second >> 12U;
            immediate = second & 0xfffU;
        } else if (!wide && (first & 0xff00U) == 0x4600U) {
            // Some wrappers load the dispatch pointer into LR, then move it
            // to IP before restoring LR and tail-calling. Track register
            // copies instead of requiring BX to use the original LDR target.
            const auto source = (first >> 3U) & 15U;
            destination = (first & 7U) | ((first >> 4U) & 8U);
            function_offsets[destination] = function_offsets[source];
            private_context[destination] = private_context[source];
            immediates[destination] = immediates[source];
        } else if (!wide && (first & 0xff07U) == 0x4700U) {
            const auto target = (first >> 3U) & 15U;
            if (passes_context && function_offsets[target])
                return (*function_offsets[target] - front_dispatch_offset) / 4U;
            // Leaf wrappers tail-call the driver with BX; their earlier
            // conditional BX LR handles a missing current context.
            if (target != 14U || (first & 0x80U) != 0U)
                return std::nullopt;
        }
        if (!tls_register && (offset >= 24U || first == 0x4770U ||
                (first & 0xff00U) == 0xbd00U ||
                (!wide && (first & 0xf800U) == 0xe000U)))
            return std::nullopt;
        if (base) {
            const bool from_private = private_context[*base];
            function_offsets[destination].reset();
            immediates[destination].reset();
            private_context[destination] = tls_register == base && immediate == 0x78U;
            if (from_private) {
                if (destination == 0U && immediate == context_offset)
                    passes_context = true;
                else if (immediate >= front_dispatch_offset &&
                         immediate - front_dispatch_offset < dispatch_bytes_ &&
                         (immediate & 3U) == 0U)
                    function_offsets[destination] = immediate;
            }
        }
        offset += wide ? 4U : 2U;
    }
    return std::nullopt;
}

std::optional<EaglContextFirstArm64Profile>
EaglContextFirstArm64Profile::from_dispatch_bytes(std::uint32_t bytes)
{
    if (bytes == dispatch_bytes)
        return EaglContextFirstArm64Profile { };
    return std::nullopt;
}

std::optional<std::uint32_t> EaglContextFirstArm64Profile::client_api(
    std::uint64_t flags) const
{
    switch (flags & 0x78U) {
    case 0x10:
        return 1;
    case 0x20:
        return 2;
    case 0x40:
        return 3;
    default:
        return std::nullopt;
    }
}

std::optional<std::uint32_t> EaglContextFirstArm64Profile::dispatch_slot(
    std::span<const std::byte> code) const
{
    constexpr std::uint32_t tpidrro_el0 = 0xd53bd060;
    constexpr std::uint32_t word_size = sizeof(std::uint32_t);
    constexpr std::uint32_t pointer_size = sizeof(std::uint64_t);
    constexpr std::uint32_t register_mask = 31;
    constexpr std::uint32_t load_mask = 0xffc00000;
    constexpr std::uint32_t load_x_register = 0xf9400000;
    const auto words = code.size() / word_size;
    const auto instruction = [code](std::size_t index) {
        std::uint32_t result = 0;
        for (std::size_t i = 0; i < word_size; ++i) {
            result |=
                std::to_integer<std::uint32_t>(code[index * word_size + i])
                << (i * 8U);
        }
        return result;
    };
    const auto is_load_from = [](std::uint32_t word, std::uint32_t base) {
        return (word & load_mask) == load_x_register &&
               ((word >> 5U) & register_mask) == base;
    };
    const auto load_offset = [](std::uint32_t word) {
        return ((word >> 10U) & 0xfffU) * pointer_size;
    };

    std::optional<std::uint32_t> private_register;
    std::size_t position = 0;
    for (; position + 3U < words; ++position) {
        const auto word = instruction(position);
        if (word == 0xd65f03c0 || (word & 0xfc000000) == 0x14000000)
            return std::nullopt;
        if ((word & ~register_mask) != tpidrro_el0)
            continue;
        const auto tls = word & register_mask;
        // AND Xn, Xn, #~7; LDR private, [Xn,#0xf0]; CBZ private, fallback.
        if (instruction(position + 1U) != (0x927df000U | (tls << 5U) | tls))
            return std::nullopt;
        const auto load = instruction(position + 2U);
        if (!is_load_from(load, tls) || load_offset(load) != 0xf0U)
            return std::nullopt;
        private_register = load & register_mask;
        if ((instruction(position + 3U) & 0xff00001fU) !=
            (0xb4000000U | *private_register))
            return std::nullopt;
        position += 4U;
        break;
    }
    if (!private_register)
        return std::nullopt;

    std::array<std::optional<std::uint32_t>, 32> slots;
    std::array<bool, 32> context_registers { };
    for (; position < words; ++position) {
        const auto word = instruction(position);
        if ((word & 0xffdffc1fU) == 0xd61f0000U) { // BR / BLR Xn.
            if (context_registers[0])
                return slots[(word >> 5U) & register_mask];
            return std::nullopt;
        }
        if (word == 0xd65f03c0 || (word & 0xfc000000) == 0x14000000)
            return std::nullopt;
        const auto destination = word & register_mask;
        // A wrapper may load context into a scratch register while reshuffling
        // integer arguments, then move that register into X0.
        if ((word & 0xffe0ffe0U) == 0xaa0003e0U) { // MOV Xd, Xm (ORR with XZR).
            const auto source = (word >> 16U) & register_mask;
            context_registers[destination] = context_registers[source];
            slots[destination] = slots[source];
            continue;
        }
        if ((word & load_mask) != load_x_register)
            continue;
        slots[destination].reset();
        const auto displacement = load_offset(word);
        const auto from_private = is_load_from(word, *private_register);
        context_registers[destination] = from_private && displacement == context_offset;
        if (from_private && displacement >= front_dispatch_offset &&
            displacement < back_dispatch_offset) {
            slots[destination] =
                (displacement - front_dispatch_offset) / pointer_size;
        }
    }
    return std::nullopt;
}

std::optional<EaglContextFirstArm64Profile::Functions>
EaglContextFirstArm64Profile::resolve_functions(const DyldSharedCache& cache,
    std::span<const std::string_view> gl_symbols,
    std::span<const std::string_view> host_gl_symbols,
    std::span<const std::string_view> programmable_symbols,
    std::span<const std::string_view> extension_symbols) const
{
    const auto library = cache.find_image(
        "/System/Library/Frameworks/OpenGLES.framework/OpenGLES");
    const auto engine =
        cache.find_image("/System/Library/Frameworks/OpenGLES.framework/"
                         "GLEngine.bundle/GLEngine");
    if (!library || !engine)
        return std::nullopt;
    const auto gl = cache.parse_arm64_image(library->index);
    const auto gli = cache.parse_arm64_image(engine->index);
    if (!gl || !gli)
        return std::nullopt;

    const auto entry = [](const MachOImage64& image, std::string_view name) {
        const auto symbol = image.find_symbol(name);
        return symbol && symbol->section != 0 ? symbol->value : 0;
    };
    Functions functions { entry(*gli, "_gliCreateContextWithShared"),
        entry(*gli, "_gliDestroyContext"), entry(*gli, "_gliGetInteger"),
        entry(*gli, "_gliSetInteger"), { }, std::nullopt };
    if (functions.create_context_with_shared == 0 ||
        functions.destroy_context == 0 || functions.get_integer == 0 ||
        functions.set_integer == 0)
        return std::nullopt;

    constexpr auto wrapper_limit = 192U;
    const auto slot_for = [&](std::string_view name) -> std::optional<std::uint32_t> {
        const auto address = entry(*gl, name);
        const auto segment = std::ranges::find_if(
            gl->segments(), [address](const auto& candidate) {
                return (candidate.initial_protection & 4) != 0 &&
                       address >= candidate.vm_address &&
                       address - candidate.vm_address < candidate.file_size;
            });
        if (segment == gl->segments().end())
            return std::nullopt;
        const auto offset = address - segment->vm_address;
        const auto bytes = gl->bytes().subspan(segment->file_offset + offset,
            std::min<std::uint64_t>(
                segment->file_size - offset, wrapper_limit));
        return dispatch_slot(bytes);
    };
    for (const auto name : gl_symbols) {
        const auto slot = slot_for(name);
        if (!slot)
            return std::nullopt;
        functions.slots.push_back(*slot);
    }
    if (host_gl_symbols.empty())
        return functions;
    const auto shared_info = cache.find_image(
        "/System/Library/Frameworks/OpenGLES.framework/libGFXShared.dylib");
    if (!shared_info)
        return functions;
    const auto shared = cache.parse_arm64_image(shared_info->index);
    if (!shared)
        return functions;
    Functions::HostEntries host { entry(*gli, "_gliChoosePixelFormat"),
        entry(*gli, "_gliDestroyPixelFormat"), entry(*gli, "_gliCreateContext"),
        entry(*shared, "_gfxCreateSharedState"),
        entry(*shared, "_gfxRetainSharedStateAndHash"),
        entry(*shared, "_gfxReleaseSharedStateAndHash"), functions.slots };
    host.get_version = entry(*gli, "_gliGetVersion");
    host.bind_view = entry(*gli, "_gliBindViewES");
    host.present_view = entry(*gli, "_gliPresentViewES");
    if (const auto surface = cache.find_image("/System/Library/PrivateFrameworks/IOSurface.framework/IOSurface")) {
        if (const auto image = cache.parse_arm64_image(surface->index))
            host.surface_id = entry(*image, "_IOSurfaceGetID");
    }
    if (!host.choose_pixel_format || !host.destroy_pixel_format ||
        !host.create_context || !host.create_shared || !host.retain_shared ||
        !host.release_shared)
        return functions;
    for (const auto name : host_gl_symbols) {
        const auto slot = slot_for(name);
        if (!slot)
            return functions;
        host.slots.push_back(*slot);
    }
    for (const auto name : programmable_symbols) {
        const auto slot = slot_for(name);
        if (!slot || std::ranges::find(host.slots, *slot) != host.slots.end()) {
            host.programmable_slots.clear();
            break;
        }
        const auto previous = std::ranges::find(host.programmable_slots, *slot);
        if (previous != host.programmable_slots.end()) {
            const auto earlier = programmable_symbols[
                static_cast<std::size_t>(previous - host.programmable_slots.begin())];
            if (!(earlier == "_glDeleteShader" && name == "_glDeleteProgram") &&
                !(earlier == "_glDeleteProgram" && name == "_glDeleteShader")) {
                host.programmable_slots.clear();
                break;
            }
        }
        host.programmable_slots.push_back(*slot);
    }
    if (const auto texture = std::ranges::find(programmable_symbols, "_glTexImage2D");
        !host.programmable_slots.empty() && texture != programmable_symbols.end())
        host.quartzcore_bitmap = quartzcore_bitmap_profile(cache,
            host.programmable_slots[static_cast<std::size_t>(texture - programmable_symbols.begin())]);
    // Optional operations are independent of each other and of the core
    // tables. Preserve request order even if a wrapper is absent or aliased.
    for (const auto name : extension_symbols) {
        auto slot = slot_for(name);
        if (!slot && (name == "_glFenceSync" || name == "_glIsSync" ||
                name == "_glDeleteSync" || name == "_glClientWaitSync" ||
                name == "_glWaitSync" || name == "_glGetSynciv"))
            slot = slot_for(std::string(name) + "APPLE");
        // ES3 core aliases use the same context-first signatures when the
        // extension export is a branch veneer rather than a dispatch wrapper.
        if (!slot && (name.ends_with("OES") || name.ends_with("EXT")))
            slot = slot_for(name.substr(0, name.size() - 3));
        if (!slot || std::ranges::find(host.slots, *slot) != host.slots.end() ||
            std::ranges::find(host.programmable_slots, *slot) != host.programmable_slots.end() ||
            std::ranges::find(host.extension_slots, slot) != host.extension_slots.end())
            host.extension_slots.push_back(std::nullopt);
        else
            host.extension_slots.push_back(slot);
    }
    functions.host = std::move(host);
    return functions;
}

} // namespace ilemu
