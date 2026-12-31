// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "../../host/graphics/vulkan_program_transfer.hpp"
#include "../mach/support.hpp"
#include "graphics/surface_store.hpp"
#include "kernel/opengles_hle.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>

namespace ilemu {
namespace {
    namespace gl = gles_abi;

    bool valid_region(
        std::uint32_t offset, std::uint32_t length, std::size_t size)
    {
        return offset <= size && length <= size - offset;
    }

    bool framebuffer_target(std::uint32_t target)
    {
        return target == gl::framebuffer ||
               target == gl::read_framebuffer_apple ||
               target == gl::draw_framebuffer_apple;
    }

    bool color_attachment(std::uint32_t slot)
    {
        return slot - gl::color_attachment0 < gl::draw_buffer_count;
    }
} // namespace

void OpenGlesHle::map_buffer(UserlandHleCall& call)
{
    const auto binding = buffer_binding(call);
    call.set_return(0);
    if (!binding)
        return;
    const bool range = call.symbol().starts_with("_glMapBufferRange");
    if (!range && call.argument(1) != gl::write_only_oes) {
        set_gl_error(call, gles_abi::invalid_enum);
        return;
    }
    const auto* buffer = resources_.buffer(*binding);
    if (!buffer || buffer->mapped_address != 0) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    const auto offset = range ? call.argument(1) : 0U;
    const auto length = range
                            ? call.argument(2)
                            : static_cast<std::uint32_t>(buffer->bytes.size());
    const auto flags = range ? call.argument(3) : gl::map_write;
    if ((flags & ~0x3fU) || !valid_region(offset, length, buffer->bytes.size()))
        return set_gl_error(call, gl::invalid_value);
    if (!length)
        return set_gl_error(
            call, range ? gl::invalid_operation : gl::out_of_memory);
    if (!(flags & (gl::map_read | gl::map_write)) ||
        ((flags & gl::map_read) &&
            (flags & (gl::map_invalidate_range | gl::map_invalidate_buffer |
                         gl::map_unsynchronized))) ||
        ((flags & gl::map_flush_explicit) && !(flags & gl::map_write)))
        return set_gl_error(call, gl::invalid_operation);
    constexpr auto page_mask = AddressSpace::page_size - 1U;
    const auto size = (length + page_mask) & ~page_mask;
    auto& memory = call.memory();
    const AddressSpace::ExclusiveAccess access { memory };
    const auto address = mach_support::find_free_guest_region(
        memory, mach_support::default_dynamic_base, size);
    if (!address || !resources_.map_buffer(memory, *binding, *address, size,
                        offset, length, flags)) {
        set_gl_error(call, gles_abi::out_of_memory);
        return;
    }
    call.set_return(*address);
}

void OpenGlesHle::register_es3_core(UserlandHleRegistry& registry)
{
    register_vertex_arrays(
        registry, { "_glGenVertexArrays", "_glBindVertexArray",
                      "_glDeleteVertexArrays", "_glIsVertexArray" });
    const auto add = [this, &registry](
                         std::initializer_list<const char*> symbols, auto handler) {
        for (const auto* symbol : symbols)
            registry.register_state_function("/OpenGLES.framework/OpenGLES", symbol,
                [this, handler](UserlandHleCall& call) {
                    if (!current_context(call)) {
                        if (call.symbol().starts_with("_glMapBufferRange") ||
                            call.symbol().starts_with("_glUnmapBuffer"))
                            call.set_return(0);
                        return set_gl_error(call, gl::invalid_operation);
                    }
                    try {
                        handler(call);
                    } catch (const std::bad_alloc&) {
                        set_gl_error(call, gl::out_of_memory);
                    }
                }, std::string_view { symbol } == "_glBindBufferBase" ?
                    UserlandHleRegistry::StateAbi::ContextFirst : UserlandHleRegistry::StateAbi::None);
    };
    add({ "_glUnmapBuffer", "_glUnmapBufferOES" },
        [this](UserlandHleCall& call) {
            const auto binding = buffer_binding(call);
            call.set_return(0);
            if (!binding)
                return;
            const auto* buffer = resources_.buffer(*binding);
            if (!buffer || buffer->mapped_address == 0) {
                set_gl_error(call, gles_abi::invalid_operation);
                return;
            }
            call.set_return(
                resources_.unmap_buffer(call.memory(), *binding) ? 1U : 0U);
        });
    add({ "_glGetBufferPointerv", "_glGetBufferPointervOES" },
        [this](UserlandHleCall& call) {
            const auto binding = buffer_binding(call);
            if (!binding)
                return;
            if (call.argument(1) != gles_abi::buffer_map_pointer_oes) {
                set_gl_error(call, gles_abi::invalid_enum);
                return;
            }
            const auto* buffer = resources_.buffer(*binding);
            if (!buffer) {
                set_gl_error(call, gles_abi::invalid_operation);
                return;
            }
            const auto output = call.argument(2);
            if (!output || !call.write32(output, buffer->mapped_address))
                set_gl_error(call, gles_abi::invalid_value);
        });
    add({ "_glGetBufferParameteriv", "_glGetBufferParameteri64v" },
        [this](UserlandHleCall& call) {
            const auto binding = buffer_binding(call);
            if (!binding)
                return;
            const auto* buffer = resources_.buffer(*binding);
            if (buffer == nullptr) {
                set_gl_error(call, gles_abi::invalid_operation);
                return;
            }
            if (call.argument(2) == 0) {
                set_gl_error(call, gles_abi::invalid_value);
                return;
            }
            std::uint32_t value { };
            switch (call.argument(1)) {
            case 0x911fU:
                value = buffer->mapped_access;
                break;
            case 0x9120U:
                value = buffer->mapped_length;
                break;
            case 0x9121U:
                value = buffer->mapped_offset;
                break;
            case gles_abi::buffer_size:
                value = static_cast<std::uint32_t>(buffer->bytes.size());
                break;
            case gles_abi::buffer_usage:
                value = buffer->usage;
                break;
            case gles_abi::buffer_access_oes:
                value = gles_abi::write_only_oes;
                break;
            case gles_abi::buffer_mapped_oes:
                value = buffer->mapped_address != 0 ? 1U : 0U;
                break;
            default:
                set_gl_error(call, gles_abi::invalid_enum);
                return;
            }
            const std::uint64_t wide = value;
            if (call.symbol() == "_glGetBufferParameteri64v"
                    ? !call.memory().copy_to_user(call.argument(2),
                          std::as_bytes(std::span { &wide, 1U }))
                    : !call.write32(call.argument(2), value))
                set_gl_error(call, gles_abi::invalid_value);
        });
    add({ "_glMapBufferRange", "_glMapBufferRangeEXT" },
        [this](UserlandHleCall& call) { map_buffer(call); });
    add({ "_glFlushMappedBufferRange", "_glFlushMappedBufferRangeEXT" },
        [this](UserlandHleCall& call) {
            const auto binding = buffer_binding(call);
            if (!binding)
                return;
            auto* buffer = resources_.buffer(*binding);
            if (!buffer || !(buffer->mapped_access & gl::map_flush_explicit))
                return set_gl_error(call, gl::invalid_operation);
            const auto offset = call.argument(1), length = call.argument(2);
            if (!valid_region(offset, length, buffer->mapped_length))
                return set_gl_error(call, gl::invalid_value);
            auto bytes = std::span { buffer->bytes }.subspan(
                buffer->mapped_offset + offset, length);
            if (!call.memory().read_mapping_lease(
                    buffer->mapping_lease, offset, bytes))
                set_gl_error(call, gl::invalid_operation);
        });
    add({ "_glCopyBufferSubData" }, [this](UserlandHleCall& call) {
        const auto read = buffer_binding(call), write = buffer_binding(call, 1);
        if (!read || !write)
            return;
        const auto* source = resources_.buffer(*read);
        auto* destination = resources_.buffer(*write);
        if (!source || !destination || source->mapped_address ||
            destination->mapped_address)
            return set_gl_error(call, gl::invalid_operation);
        const auto from = call.argument(2), to = call.argument(3),
                   size = call.argument(4);
        if (!valid_region(from, size, source->bytes.size()) ||
            !valid_region(to, size, destination->bytes.size()) ||
            (source == destination &&
                std::max(from, to) - std::min(from, to) < size))
            return set_gl_error(call, gl::invalid_value);
        if (size)
            std::copy_n(source->bytes.data() + from, size,
                destination->bytes.data() + to);
    });
    add({ "_glBindBufferBase", "_glBindBufferRange" },
        [this](UserlandHleCall& call) {
            auto& context = *current_context(call);
            const auto target = call.argument(0), index = call.argument(1),
                       name = call.argument(2);
            const bool uniform = target == gl::uniform_buffer;
            if (!uniform && target != gl::feedback_buffer)
                return set_gl_error(call, gl::invalid_enum);
            if (index >=
                (uniform ? gl::uniform_bindings : gl::feedback_bindings))
                return set_gl_error(call, gl::invalid_value);
            if (!uniform && context.feedback().active)
                return set_gl_error(call, gl::invalid_operation);
            const bool range = name && call.symbol() == "_glBindBufferRange";
            const auto offset = range ? call.argument(3) : 0U;
            const auto size = range ? call.argument(4) : 0U;
            if (range &&
                (offset > INT32_MAX || !size || size > INT32_MAX ||
                    offset % (uniform ? 256U : 4U) || (!uniform && size % 4U)))
                return set_gl_error(call, gl::invalid_value);
            resources_.ensure_buffer(name);
            context.additional_buffers[target] = name;
            auto& binding = uniform ? context.uniform_buffers[index]
                                    : context.feedback().buffers[index];
            binding = { name, offset, size };
        });
    add({ "_glDrawRangeElements", "_glDrawElementsInstanced",
            "_glDrawElementsInstancedEXT", "_glDrawArraysInstanced",
            "_glDrawArraysInstancedEXT" },
        [this](UserlandHleCall& call) {
            draw(call, !call.symbol().starts_with("_glDrawArrays"));
        });
    add({ "_glVertexAttribDivisor", "_glVertexAttribDivisorEXT" },
        [this](UserlandHleCall& call) {
            const auto index = call.argument(0);
            if (index >= gl::maximum_vertex_attributes)
                return set_gl_error(call, gl::invalid_value);
            current_context(call)
                ->vertex_arrays()
                .generic_arrays[index]
                .divisor = call.argument(1);
        });
    add({ "_glVertexAttribIPointer" }, [this](UserlandHleCall& call) {
        auto& context = *current_context(call);
        const auto index = call.argument(0), size = call.argument(1),
                   type = call.argument(2);
        const auto stride = call.argument(3), pointer = call.argument(4);
        if (index >= gl::maximum_vertex_attributes || !size || size > 4 ||
            stride > INT32_MAX)
            return set_gl_error(call, gl::invalid_value);
        if (type < gl::byte || type > gl::unsigned_int)
            return set_gl_error(call, gl::invalid_enum);
        if (context.bound_vertex_array && !context.bound_array_buffer &&
            pointer)
            return set_gl_error(call, gl::invalid_operation);
        auto& array = context.vertex_arrays().generic_arrays[index];
        array = { size, type, stride, pointer, context.bound_array_buffer,
            false, array.enabled, true, array.divisor };
    });
    add({ "_glVertexAttribI4i", "_glVertexAttribI4ui", "_glVertexAttribI4iv",
            "_glVertexAttribI4uiv" },
        [this](UserlandHleCall& call) {
            auto& context = *current_context(call);
            const auto index = call.argument(0);
            if (index >= gl::maximum_vertex_attributes)
                return set_gl_error(call, gl::invalid_value);
            ContextState::IntegerAttribute value;
            value.integer = true;
            value.unsigned_int =
                call.symbol().find("4u") != std::string_view::npos;
            if (call.symbol().ends_with('v')) {
                if (!call.argument(1) ||
                    !call.memory().copy_out(call.argument(1),
                        std::as_writable_bytes(std::span { value.words })))
                    return set_gl_error(call, gl::invalid_value);
            } else {
                for (std::size_t i = 0; i < 4; ++i)
                    value.words[i] = call.argument(i + 1);
            }
            context.current_integers[index] = value;
            std::ranges::transform(value.words,
                context.current_generic_attributes[index].begin(),
                [&](std::uint32_t word) {
                    return value.unsigned_int
                               ? static_cast<float>(word)
                               : static_cast<float>(
                                     static_cast<std::int32_t>(word));
                });
        });
    add({ "_glGetVertexAttribIiv", "_glGetVertexAttribIuiv" },
        [this](UserlandHleCall& call) { get_vertex_attribute(call); });

    add({ "_glDrawBuffers" }, [this](UserlandHleCall& call) {
        auto& context = *current_context(call);
        const auto count = call.argument(0);
        auto& fb = context.framebuffer_state(context.bound_framebuffer);
        decltype(fb.draw_buffers) buffers { };
        if (count > buffers.size() ||
            (count && (!call.argument(1) ||
                          !call.memory().copy_out(call.argument(1),
                              std::as_writable_bytes(
                                  std::span { buffers }.first(count))))))
            return set_gl_error(call, gl::invalid_value);
        if (!context.bound_framebuffer && count != 1)
            return set_gl_error(call, gl::invalid_operation);
        for (auto i = 0U; i < count; ++i) {
            const auto value = buffers[i];
            if (!value)
                continue;
            if (value != gl::back && !color_attachment(value))
                return set_gl_error(call, gl::invalid_enum);
            if (value != (context.bound_framebuffer ? gl::color_attachment0 + i
                                                    : gl::back))
                return set_gl_error(call, gl::invalid_operation);
        }
        fb.draw_buffers = buffers;
    });
    add({ "_glReadBuffer" }, [this](UserlandHleCall& call) {
        auto& context = *current_context(call);
        const auto value = call.argument(0);
        if (value && value != gl::back && !color_attachment(value))
            return set_gl_error(call, gl::invalid_enum);
        if (value &&
            (context.read_framebuffer ? value == gl::back : value != gl::back))
            return set_gl_error(call, gl::invalid_operation);
        context.framebuffer_state(context.read_framebuffer).read_buffer = value;
    });
    add({ "_glClearBufferiv", "_glClearBufferuiv", "_glClearBufferfv",
            "_glClearBufferfi" },
        [this](UserlandHleCall& call) { clear_buffer(call); });
    add({ "_glBlitFramebuffer" },
        [this](UserlandHleCall& call) { blit_framebuffer(call); });
    add({ "_glFramebufferTextureLayer" },
        [this](UserlandHleCall& call) { framebuffer_texture(call); });
    add({ "_glRenderbufferStorageMultisample" },
        [this](UserlandHleCall& call) { renderbuffer_storage(call); });
    add({ "_glGetInternalformativ" }, [this](UserlandHleCall& call) {
        const auto pname = call.argument(2);
        if (call.argument(0) != gl::renderbuffer ||
            (pname != 0x9380U && pname != gl::samples))
            return set_gl_error(call, gl::invalid_enum);
        switch (call.argument(1)) {
        case 0x8229U:
        case 0x822bU: // R8, RG8
        case 0x8051U:
        case 0x8056U:
        case 0x8057U:
        case 0x8058U:
        case 0x8059U:
        case 0x8c43U:
        case 0x8d62U: // RGB10_A2, SRGB8_ALPHA8, RGB565
        case 0x8231U:
        case 0x8232U:
        case 0x8233U:
        case 0x8234U:
        case 0x8235U:
        case 0x8236U:
        case 0x8237U:
        case 0x8238U:
        case 0x8239U:
        case 0x823aU:
        case 0x823bU:
        case 0x823cU:
        case 0x8d70U:
        case 0x8d76U:
        case 0x8d7cU:
        case 0x8d82U:
        case 0x8d88U:
        case 0x8d8eU:
        case 0x906fU:
        case gl::depth_component16:
        case gl::depth_component24:
        case gl::depth24_stencil8:
        case gl::stencil_index8:
        case 0x8cacU:
        case 0x8cadU: // DEPTH_COMPONENT32F, DEPTH32F_STENCIL8
            break;
        default:
            return set_gl_error(call, gl::invalid_enum);
        }
        const auto size = call.argument(3);
        if (size > INT32_MAX ||
            (size &&
                (!call.argument(4) || !call.write32(call.argument(4),
                                          pname == gl::samples ? 4U : 1U))))
            set_gl_error(call, gl::invalid_value);
    });
    add({ "_glInvalidateFramebuffer", "_glDiscardFramebufferEXT",
            "_glInvalidateSubFramebuffer" },
        [this](UserlandHleCall& call) {
            const auto target = call.argument(0), count = call.argument(1),
                       address = call.argument(2);
            if (!framebuffer_target(target))
                return set_gl_error(call, gl::invalid_enum);
            if (count > INT32_MAX ||
                (call.symbol() == "_glInvalidateSubFramebuffer" &&
                    (call.argument(5) > INT32_MAX ||
                        call.argument(6) > INT32_MAX)) ||
                (count &&
                    (!address || count > (0x100000000ULL - address) / 4U)))
                return set_gl_error(call, gl::invalid_value);
            const bool user =
                current_context(call)->framebuffer_binding(target) != 0;
            for (auto i = 0U; i < count; ++i) {
                const auto slot = call.memory().read32(address + i * 4U);
                if (!slot)
                    return set_gl_error(call, gl::invalid_value);
                if (user ? !color_attachment(*slot) &&
                               *slot != gl::depth_attachment &&
                               *slot != gl::stencil_attachment &&
                               *slot != gl::depth_stencil_attachment
                         : *slot < 0x1800U || *slot > 0x1802U)
                    return set_gl_error(call, gl::invalid_enum);
            }
            // Discard is a hint. Retaining the image preserves untouched
            // regions.
        });
    add({ "_glFramebufferParameteriAPPLE", "_glGetFramebufferParameteriAPPLE" },
        [this](UserlandHleCall& call) {
            const bool get =
                call.symbol() == "_glGetFramebufferParameteriAPPLE";
            const auto target = call.argument(0), address = call.argument(2);
            if (!framebuffer_target(target) || call.argument(1) != 0x8a79U)
                return set_gl_error(call, gl::invalid_enum);
            auto& context = *current_context(call);
            auto& value =
                context.framebuffer_state(context.framebuffer_binding(target))
                    .apple_parameter;
            if (get) {
                if (!address || !call.write32(address, value))
                    set_gl_error(call, gl::invalid_value);
                return;
            }
            // The APPLE setter takes a guest pointer, just like the getter.
            const auto input = call.memory().read32(address);
            if (!address || !input)
                return set_gl_error(call, gl::invalid_value);
            if (*input < 0x8a7aU || *input > 0x8a7dU)
                return set_gl_error(call, gl::invalid_enum);
            value = *input;
        });
}

bool OpenGlesHle::es3_draw(std::string_view symbol)
{
    return symbol == "_glDrawRangeElements" ||
           symbol == "_glDrawArraysInstanced" ||
           symbol == "_glDrawArraysInstancedEXT" ||
           symbol == "_glDrawElementsInstanced" ||
           symbol == "_glDrawElementsInstancedEXT";
}

bool OpenGlesHle::es3_framebuffer_access(std::string_view symbol)
{
    return symbol == "_glBlitFramebuffer" || symbol == "_glClearBufferiv" ||
           symbol == "_glClearBufferuiv" || symbol == "_glClearBufferfv" ||
           symbol == "_glClearBufferfi";
}

void OpenGlesHle::record_stencil_clear(StencilBufferState& stencil,
    std::uint32_t value, std::uint32_t mask,
    std::optional<std::array<std::int32_t, 4>> scissor)
{
    mask &= 0xffU;
    if (!stencil.clears || (!scissor && mask == 0xffU))
        stencil.clears = std::make_shared<std::vector<GlesStencilClear>>();
    else if (stencil.clears.use_count() != 1)
        stencil.clears =
            std::make_shared<std::vector<GlesStencilClear>>(*stencil.clears);
    std::erase_if(*stencil.clears, [&](const auto& previous) {
        return previous.scissor == scissor && !(previous.mask & ~mask);
    });
    stencil.clear = value & 0xffU;
    stencil.mask = mask;
    stencil.scissor = scissor;
    stencil.clears->push_back(
        { ++stencil.generation, stencil.clear, mask, scissor });
}

void OpenGlesHle::clear_depth_stencil(UserlandHleCall& call,
    ContextState& context, std::uint32_t mask, float value,
    std::uint32_t stencil_value)
{
    if ((mask & gl::stencil_buffer_bit) && (context.stencil_mask & 0xffU)) {
        if (auto* stencil = current_stencil_buffer(call, context)) {
            record_stencil_clear(*stencil, stencil_value, context.stencil_mask,
                context.enabled_capabilities.contains(gl::scissor_test)
                    ? std::optional { context.raster_box(context.scissor_box) }
                    : std::nullopt);
        }
    }
    if ((mask & gl::depth_buffer_bit) && context.depth_mask) {
        if (auto* depth = current_depth_buffer(call, context))
            record_depth_clear(*depth, context, std::clamp(value, 0.0F, 1.0F));
        ++context.depth_generation;
    }
}

void OpenGlesHle::clear_buffer(UserlandHleCall& call)
{
    auto& context = *current_context(call);
    const auto buffer = call.argument(0), slot = call.argument(1);
    const bool combined = call.symbol() == "_glClearBufferfi";
    const bool floating = call.symbol() == "_glClearBufferfv";
    const bool signed_int = call.symbol() == "_glClearBufferiv";
    const bool color = buffer == 0x1800U;
    const bool depth = buffer == 0x1801U;
    if (combined ? buffer != 0x84f9U
                 : !color && !(depth && floating) &&
                       !(buffer == 0x1802U && signed_int))
        return set_gl_error(call, gl::invalid_enum);
    if (slot >= (color ? gl::draw_buffer_count : 1U))
        return set_gl_error(call, gl::invalid_value);
    if (!framebuffer_complete(context, context.bound_framebuffer))
        return set_gl_error(call, gl::invalid_framebuffer_operation);
    if (combined)
        return clear_depth_stencil(call, context,
            gl::depth_buffer_bit | gl::stencil_buffer_bit,
            std::bit_cast<float>(call.argument(2)), call.argument(3));
    std::array<std::uint32_t, 4> words { };
    if (!call.argument(2) ||
        !call.memory().copy_out(call.argument(2),
            std::as_writable_bytes(std::span { words }.first(color ? 4U : 1U))))
        return set_gl_error(call, gl::invalid_value);
    if (!color)
        return clear_depth_stencil(call, context,
            depth ? gl::depth_buffer_bit : gl::stencil_buffer_bit,
            std::bit_cast<float>(words[0]), words[0]);
    const auto channel = [=](std::uint32_t word) {
        if (floating) {
            const auto value = std::bit_cast<float>(word);
            return value > 0 ? static_cast<std::uint32_t>(
                                   std::lround(std::min(value, 1.0F) * 255.0F))
                             : 0U;
        }
        if (signed_int && static_cast<std::int32_t>(word) < 0)
            return 0U;
        return std::min(word, 255U);
    };
    const auto argb = (channel(words[3]) << 24U) | (channel(words[0]) << 16U) |
                      (channel(words[1]) << 8U) | channel(words[2]);
    write_framebuffer_colors(call, slot, argb);
}

namespace {
    using Box = std::array<std::int32_t, 4>;

    struct BlitRegion {
        Box src, dst;
        std::optional<Box> scissor;
        bool linear, resolve;

        template <class Copy>
        void visit(std::uint32_t width, std::uint32_t height,
            std::uint32_t source_width, std::uint32_t source_height,
            Copy copy) const
        {
            const auto [x0, y0, x1, y1] = dst;
            if (x0 == x1 || y0 == y1)
                return;
            auto left = std::max<std::int64_t>(0, std::min(x0, x1));
            auto bottom = std::max<std::int64_t>(0, std::min(y0, y1));
            auto right = std::min<std::int64_t>(width, std::max(x0, x1));
            auto top = std::min<std::int64_t>(height, std::max(y0, y1));
            if (scissor) {
                const auto [x, y, w, h] = *scissor;
                left = std::max<std::int64_t>(left, x);
                bottom = std::max<std::int64_t>(bottom, y);
                right = std::min(right, std::int64_t { x } + w);
                top = std::min(top, std::int64_t { y } + h);
            }
            // Map destination pixel centers through the original, unclipped
            // endpoints. Signed slopes implement independent axis reversal.
            const double dx = (double(src[2]) - src[0]) / (double(x1) - x0);
            const double dy = (double(src[3]) - src[1]) / (double(y1) - y0);
            const auto scale = resolve ? 2.0 : 1.0;
            for (auto y = bottom; y < top; ++y) {
                const auto sy =
                    (src[1] + (static_cast<double>(y) + 0.5 - y0) * dy) * scale;
                if (sy < 0 || sy >= source_height)
                    continue;
                for (auto x = left; x < right; ++x) {
                    const auto sx =
                        (src[0] + (static_cast<double>(x) + 0.5 - x0) * dx) *
                        scale;
                    if (sx >= 0 && sx < source_width)
                        copy(static_cast<std::uint32_t>(x),
                            static_cast<std::uint32_t>(y), sx, sy);
                }
            }
        }

        void color(const DisplayFrame& source, bool src_inverted,
            DisplayFrame& target, bool dst_inverted) const
        {
            const auto sample = [&](std::int32_t x, std::int32_t y) {
                const auto column =
                    std::clamp(x, 0, static_cast<int>(source.width) - 1);
                const auto row = static_cast<std::uint32_t>(
                    std::clamp(y, 0, static_cast<int>(source.height) - 1));
                return source
                    .pixels[static_cast<std::size_t>(
                                src_inverted ? row : source.height - 1 - row) *
                                source.width +
                            static_cast<std::size_t>(column)];
            };
            const auto filtered = [&](double sx, double sy) {
                if (!linear && !resolve)
                    return sample(static_cast<int>(sx), static_cast<int>(sy));
                const auto ix = static_cast<int>(std::floor(sx - 0.5));
                const auto iy = static_cast<int>(std::floor(sy - 0.5));
                const auto fx = sx - 0.5 - ix, fy = sy - 0.5 - iy;
                const auto a = sample(ix, iy), b = sample(ix + 1, iy);
                const auto c = sample(ix, iy + 1), d = sample(ix + 1, iy + 1);
                std::uint32_t pixel = 0;
                for (auto shift = 0U; shift < 32U; shift += 8U) {
                    const auto channel = [shift](std::uint32_t v) {
                        return static_cast<double>((v >> shift) & 255U);
                    };
                    const auto value =
                        std::lerp(std::lerp(channel(a), channel(b), fx),
                            std::lerp(channel(c), channel(d), fx), fy);
                    pixel |= static_cast<std::uint32_t>(std::lround(value))
                             << shift;
                }
                return pixel;
            };
            visit(target.width, target.height, source.width, source.height,
                [&](std::uint32_t x, std::uint32_t y, double sx, double sy) {
                    const auto row = dst_inverted ? y : target.height - 1U - y;
                    target.pixels[static_cast<std::size_t>(row) * target.width +
                                  x] = filtered(sx, sy);
                });
        }
    };

    BlitRegion blit_region(
        UserlandHleCall& call, std::optional<Box> scissor, bool resolve)
    {
        BlitRegion region { { }, { }, scissor, call.argument(9) == gl::linear,
            resolve };
        for (std::size_t i = 0; i < 4; ++i) {
            region.src[i] = static_cast<std::int32_t>(call.argument(i));
            region.dst[i] = static_cast<std::int32_t>(call.argument(i + 4));
        }
        return region;
    }
} // namespace

void OpenGlesHle::write_framebuffer_colors(UserlandHleCall& call,
    std::optional<std::uint32_t> slot, std::optional<std::uint32_t> clear)
{
    auto& context = *current_context(call);
    const auto& draw = context.framebuffer_state(context.bound_framebuffer);
    const auto& read = context.framebuffer_state(context.read_framebuffer);
    const auto scissor =
        context.enabled_capabilities.contains(gl::scissor_test)
            ? std::optional { context.raster_box(context.scissor_box) }
            : std::nullopt;
    const auto region =
        clear ? BlitRegion { { }, { }, scissor, false, false }
              : blit_region(call, scissor,
                    context.framebuffer_samples(context.read_framebuffer) != 0);
    struct Image {
        std::shared_ptr<HostSurface> surface;
        std::shared_ptr<void> lifetime;
        DisplayFrame frame;
        GlesRenderTargetKey key;
        bool inverted, premultiplied;
    };
    struct Transfer {
        std::optional<Image> source;
        std::vector<Image> targets;
    };
    const auto work = std::make_shared<Transfer>();
    std::vector<RenderTargetBinding> destinations;
    std::size_t bytes = 0;
    const auto capture =
        [&](const RenderTargetBinding& binding) -> std::optional<Image> {
        auto frame =
            !binding.host_surface && !binding.display_surface && display_
                ? std::optional { display_->capture_frame() }
                : render_target(call, binding);
        if (!frame)
            return std::nullopt;
        bytes += static_cast<std::size_t>(frame->width) * frame->height * 4U;
        auto lifetime = binding.host_surface ? retain_native_target(binding)
                                             : renderer_lifetime_;
        if (!lifetime)
            return std::nullopt;
        return Image { binding.host_surface, std::move(lifetime),
            std::move(*frame), binding.key, binding.inverted_vertical,
            binding.premultiplied };
    };
    if (!clear) {
        if (!read.read_buffer)
            return;
        const auto index = context.read_framebuffer
                               ? read.read_buffer - gl::color_attachment0
                               : 0U;
        if (context.read_framebuffer && !read.color_attachments[index].texture)
            return;
        const auto source = resolve_render_target(
            call, context, false, context.read_framebuffer, index);
        if (!source || !(work->source = capture(*source)))
            return set_gl_error(call, gl::invalid_operation);
    }
    for (auto i = 0U; i < draw.draw_buffers.size(); ++i) {
        if ((slot && i != *slot) || !draw.draw_buffers[i] ||
            (context.bound_framebuffer && !draw.color_attachments[i].texture))
            continue;
        if (!clear && context.read_framebuffer && context.bound_framebuffer &&
            draw.color_attachments[i] ==
                read.color_attachments[read.read_buffer -
                                       gl::color_attachment0])
            return set_gl_error(call, gl::invalid_operation);
        const auto target = resolve_render_target(
            call, context, true, context.bound_framebuffer, i);
        if (!target)
            return set_gl_error(call, gl::invalid_operation);
        auto image = capture(*target);
        if (!image)
            return set_gl_error(call, gl::invalid_operation);
        work->targets.push_back(std::move(*image));
        destinations.push_back(*target);
    }
    if (destinations.empty())
        return;
    // A single native draw buffer can use the ordinary surface writer
    // admission. Keep resolves, aliases and mixed MRT outputs on the reference path.
    if (!clear && !region.resolve && destinations.size() == 1 &&
        dynamic_cast<FramebufferTransfer*>(renderer_.get()) &&
        work->source->surface && work->targets.front().surface &&
        work->source->key != work->targets.front().key) {
        const auto& src = *work->source;
        const auto& dst = work->targets.front();
        const auto compatible = [&](const Image& image) {
            const auto& binding = image.surface->descriptor();
            return binding.width == image.frame.width && binding.height == image.frame.height;
        };
        const auto rectangle = [](const Box& box, const Image& image) -> std::optional<HostRectangle> {
            const auto x = std::min(box[0], box[2]), y = std::min(box[1], box[3]);
            const auto right = std::max(box[0], box[2]), top = std::max(box[1], box[3]);
            if (x < 0 || y < 0 || right > std::int64_t(image.frame.width) ||
                top > std::int64_t(image.frame.height) || right == x || top == y)
                return {};
            return HostRectangle { x, image.inverted ? y : static_cast<std::int32_t>(image.frame.height) - top,
                static_cast<std::uint32_t>(right - x), static_cast<std::uint32_t>(top - y) };
        };
        const auto from = rectangle(region.src, src), to = rectangle(region.dst, dst);
        const auto& target = destinations.front();
        const auto* read_level = context.read_framebuffer ? framebuffer_level(context,
            context.read_framebuffer, read.read_buffer - gl::color_attachment0) : nullptr;
        const auto* texture = std::as_const(resources_).texture(target.framebuffer_texture);
        const auto* draw_level = texture && texture->levels.contains(target.framebuffer_level)
            ? &texture->levels.at(target.framebuffer_level) : nullptr;
        if (from && to && compatible(src) && compatible(dst) &&
            (!context.read_framebuffer || (read_level && transfer_format(read_level->internal_format))) &&
            (!context.bound_framebuffer || (draw_level && transfer_format(draw_level->internal_format)))) {
            ColorBlit blit { *from, *to };
            blit.flip_x = (region.src[0] > region.src[2]) != (region.dst[0] > region.dst[2]);
            blit.flip_y = ((region.src[1] > region.src[3]) != (region.dst[1] > region.dst[3])) !=
                (src.inverted != dst.inverted);
            blit.filter = region.linear ? HostFilter::Linear : HostFilter::Nearest;
            blit.opaque = draw_level && draw_level->base_format() == gl::rgb;
            if (region.scissor) {
                GlesRasterState raster {};
                raster.scissor_enabled = true;
                raster.scissor_box = *region.scissor;
                raster.render_target_inverted_vertical = dst.inverted;
                blit.clip = raster_damage(raster, dst.frame.width, dst.frame.height);
                if (!blit.clip->width || !blit.clip->height)
                    return;
            }
            submit_host_work_async(call, 0,
                [work, renderer = renderer_, blit](DisplayFrame& frame) {
                    frame.host_surface = work->targets.front().surface;
                    return dynamic_cast<FramebufferTransfer&>(*renderer)
                        .copy_framebuffer_to_texture(*work->source->surface, *frame.host_surface, blit);
                },
                [this, target, owner = renderer_owner_](UserlandHleCall& resumed,
                    const std::shared_ptr<GlesWorkResult>& result) {
                    if (!result || !result->succeeded() || owner != renderer_owner_ ||
                        !binding_live(target) || !native_target_live(target))
                        set_gl_error(resumed, gl::invalid_operation);
                },
                [this, target, owner = renderer_owner_] {
                    if (owner == renderer_owner_ && target.framebuffer_texture &&
                        native_target_live(target) && target.host_surface->work_succeeded())
                        resources_.update_texture_render_target_generation(
                            target.framebuffer_texture, target.framebuffer_level);
                }, src.surface, dst.surface);
            return;
        }
    }
    if (bytes > 64U * 1024U * 1024U)
        return set_gl_error(call, gl::out_of_memory);
    submit_host_work_async(
        call, bytes,
        [work, renderer = renderer_, clear, mask = context.color_mask, region](
            DisplayFrame&) {
            const auto load = [&](Image& image) {
                const auto surface =
                    image.surface ? image.surface : image.frame.host_surface;
                if (surface && !renderer->read_surface(*surface, image.frame))
                    return false;
                if (!image.surface &&
                    !renderer->synchronize(image.frame, image.key))
                    return false;
                return image.frame.pixels.size() ==
                       static_cast<std::size_t>(image.frame.width) *
                           image.frame.height;
            };
            if (work->source && !load(*work->source))
                return false;
            for (auto& image : work->targets) {
                if (!load(image))
                    return false;
                if (clear)
                    clear_gles_frame(image.frame,
                        image.premultiplied ? premultiply_argb(*clear) : *clear,
                        mask, region.scissor, image.inverted);
                else
                    region.color(work->source->frame, work->source->inverted,
                        image.frame, image.inverted);
                renderer->invalidate(image.key);
            }
            return true;
        },
        [this, work, destinations = std::move(destinations),
            owner = renderer_owner_](UserlandHleCall& resumed,
            const std::shared_ptr<GlesWorkResult>& result) {
            if (!result || !result->succeeded() || owner != renderer_owner_)
                return set_gl_error(resumed, gl::invalid_operation);
            for (std::size_t i = 0; i < destinations.size(); ++i) {
                const auto& target = destinations[i];
                if (!binding_live(target) ||
                    (target.host_surface && !native_target_live(target)) ||
                    !commit_render_target(
                        resumed, target, std::move(work->targets[i].frame)))
                    return set_gl_error(resumed, gl::invalid_operation);
            }
        },
        { }, work->source ? work->source->surface : nullptr);
}

void OpenGlesHle::blit_framebuffer(UserlandHleCall& call)
{
    const auto mask = call.argument(8), filter = call.argument(9);
    if (mask &
        ~(gl::color_buffer_bit | gl::depth_buffer_bit | gl::stencil_buffer_bit))
        return set_gl_error(call, gl::invalid_value);
    if (filter != gl::nearest && filter != gl::linear)
        return set_gl_error(call, gl::invalid_enum);
    if (filter == gl::linear &&
        (mask & (gl::depth_buffer_bit | gl::stencil_buffer_bit)))
        return set_gl_error(call, gl::invalid_operation);
    auto& context = *current_context(call);
    const auto read = context.read_framebuffer,
               draw = context.bound_framebuffer;
    if (!framebuffer_complete(context, read) ||
        !framebuffer_complete(context, draw))
        return set_gl_error(call, gl::invalid_framebuffer_operation);
    const auto region = blit_region(call,
        context.enabled_capabilities.contains(gl::scissor_test)
            ? std::optional { context.scissor_box }
            : std::nullopt,
        context.framebuffer_samples(read) != 0);
    if (context.framebuffer_samples(draw) ||
        (region.resolve && region.src != region.dst))
        return set_gl_error(call, gl::invalid_operation);
    if (!mask || region.src[0] == region.src[2] ||
        region.src[1] == region.src[3] || region.dst[0] == region.dst[2] ||
        region.dst[1] == region.dst[3])
        return;
    const auto& input = context.framebuffer_state(read);
    const auto& output = context.framebuffer_state(draw);
    if ((mask & gl::color_buffer_bit) && input.read_buffer) {
        const auto index =
            read ? input.read_buffer - gl::color_attachment0 : 0U;
        const auto* source = framebuffer_level(context, read, index);
        for (auto i = 0U; i < output.draw_buffers.size(); ++i) {
            if (!output.draw_buffers[i])
                continue;
            const auto* target = framebuffer_level(context, draw, i);
            if ((!draw && !read) || (source && source == target) ||
                (region.resolve && source && target &&
                    source->internal_format != target->internal_format))
                return set_gl_error(call, gl::invalid_operation);
        }
    }
    auto* src_depth = current_depth_buffer(call, context, true);
    auto* dst_depth = current_depth_buffer(call, context);
    auto* src_stencil = current_stencil_buffer(call, context, true);
    auto* dst_stencil = current_stencil_buffer(call, context);
    const auto compatible = [&](std::uint32_t from, std::uint32_t to) {
        const auto& buffers = context.sharegroup->renderbuffers;
        return !from || !to ||
               (from != to && buffers.at(from).internal_format ==
                                  buffers.at(to).internal_format);
    };
    const bool depth = (mask & gl::depth_buffer_bit) && src_depth && dst_depth;
    const bool stencil =
        (mask & gl::stencil_buffer_bit) && src_stencil && dst_stencil;
    if ((depth &&
            (src_depth == dst_depth || !compatible(input.depth_renderbuffer,
                                           output.depth_renderbuffer))) ||
        (stencil && (src_stencil == dst_stencil ||
                        !compatible(input.stencil_renderbuffer,
                            output.stencil_renderbuffer))))
        return set_gl_error(call, gl::invalid_operation);
    if (depth || stencil) {
        const auto dimensions = [&](const auto& fb,
                                    const DepthBufferState* buffer) {
            if (buffer)
                return DisplayGeometry { buffer->width, buffer->height };
            const auto& rb =
                context.sharegroup->renderbuffers.at(fb.stencil_renderbuffer);
            const auto scale = rb.samples ? 2U : 1U;
            return DisplayGeometry { rb.width * scale, rb.height * scale };
        };
        const auto src = dimensions(input, src_depth),
                   dst = dimensions(output, dst_depth);
        // Keep the lazy clear history in destination coordinates as well as
        // copying actual rasterized samples. A new backend or fork can then
        // replay the clear operations without retaining the source object.
        const auto project =
            [&](const std::optional<Box>& box) -> std::optional<Box> {
            Box result { };
            for (auto axis = 0U; axis < 2; ++axis) {
                const auto size = axis ? dst.height : dst.width;
                const auto extent = axis ? src.height : src.width;
                const auto start = region.dst[axis], end = region.dst[axis + 2];
                const auto slope =
                    (double(region.src[axis + 2]) - region.src[axis]) /
                    (double(end) - start);
                for (auto p = 0; p < static_cast<int>(size); ++p) {
                    if (p < std::min(start, end) || p >= std::max(start, end))
                        continue;
                    if (region.scissor &&
                        (p < (*region.scissor)[axis] ||
                            std::int64_t { p } - (*region.scissor)[axis] >=
                                (*region.scissor)[axis + 2]))
                        continue;
                    const auto q =
                        (region.src[axis] + (p + 0.5 - start) * slope) *
                        (region.resolve ? 2.0 : 1.0);
                    if (q < 0 || q >= extent ||
                        (box && (q < (*box)[axis] ||
                                    q - (*box)[axis] >= (*box)[axis + 2])))
                        continue;
                    if (!result[axis + 2]++)
                        result[axis] = p;
                }
                if (!result[axis + 2])
                    return std::nullopt;
            }
            return result;
        };
        const auto copy = [&](auto& from, auto& to) {
            from.storage->prepare(src.width, src.height, from.clears);
            to.storage->prepare(dst.width, dst.height, to.clears);
            region.visit(dst.width, dst.height, src.width, src.height,
                [&](std::uint32_t x, std::uint32_t y, double sx, double sy) {
                    to.storage
                        ->pixels[static_cast<std::size_t>(y) * dst.width + x] =
                        from.storage
                            ->pixels[static_cast<std::size_t>(sy) * src.width +
                                     static_cast<std::size_t>(sx)];
                });
        };
        if (depth) {
            copy(*src_depth, *dst_depth);
            auto clears = std::make_shared<std::vector<GlesDepthClear>>();
            if (dst_depth->clears)
                *clears = *dst_depth->clears;
            const auto append = [&](float value,
                                    const std::optional<Box>& box) {
                if (const auto rect = project(box))
                    clears->push_back(
                        { ++dst_depth->clear_generation, value, rect });
            };
            append(1.0F, std::nullopt);
            if (src_depth->clears)
                for (const auto& clear : *src_depth->clears)
                    append(clear.value, clear.scissor);
            dst_depth->clears = std::move(clears);
            dst_depth->storage->generation = dst_depth->clear_generation;
            ++context.depth_generation;
        }
        if (stencil) {
            copy(*src_stencil, *dst_stencil);
            if (const auto rect = project(std::nullopt))
                record_stencil_clear(*dst_stencil, 0, 0xffU, rect);
            if (src_stencil->clears)
                for (const auto& clear : *src_stencil->clears)
                    if (const auto rect = project(clear.scissor))
                        record_stencil_clear(
                            *dst_stencil, clear.value, clear.mask, rect);
            dst_stencil->storage->generation = dst_stencil->generation;
        }
    }
    if (mask & gl::color_buffer_bit)
        write_framebuffer_colors(call, std::nullopt, std::nullopt);
}

} // namespace ilemu
