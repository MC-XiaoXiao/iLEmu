// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "../../host/graphics/vulkan_program_transfer.hpp"
#include "graphics/frame_work_counters.hpp"
#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/userland_hle.hpp"
#include "graphics/gles_texture_formats.hpp"
#include "kernel/opengles_hle.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

namespace ilemu {
namespace {
    namespace gl = gles_abi;

    std::uint32_t numeric_word(double value, bool floating)
    {
        if (floating)
            return std::bit_cast<std::uint32_t>(static_cast<float>(value));
        const auto rounded = std::isnan(value) ? 0.0 : std::round(value);
        return static_cast<std::uint32_t>(static_cast<std::int32_t>(
            std::clamp(rounded, -2147483648.0, 2147483647.0)));
    }

    std::uint32_t pack_image(AddressSpace& memory,
        const GlesResourceStore::TextureLevel& image, std::uint32_t format,
        std::uint32_t type, std::uint32_t output, const auto& context,
        std::uint32_t slice)
    {
        std::uint32_t bytes = 0;
        const bool typed = image.texels && image.pixel_type == type &&
                           image.base_format() == format;
        if (typed) {
            bytes = gles_pixel_bytes(format, type);
            if (!bytes)
                bytes = 2; // GLES 16-bit packed formats
        } else
            switch (format) {
            case gl::rgba:
            case gl::bgra_apple:
                bytes = 4;
                break;
            case gl::rgb:
                bytes = 3;
                break;
            case 0x1903: // RED
            case gl::alpha:
            case gl::luminance:
                bytes = 1;
                break;
            case 0x8227: // RG
            case gl::luminance_alpha:
                bytes = 2;
                break;
            default:
                return gl::invalid_enum;
            }
        if (!typed && type != gl::unsigned_byte) {
            if (type != gl::unsigned_short_5_6_5 &&
                type != gl::unsigned_short_4_4_4_4 &&
                type != gl::unsigned_short_5_5_5_1)
                return gl::invalid_enum;
            if (type == gl::unsigned_short_5_6_5 ? format != gl::rgb
                                                 : bytes != 4)
                return gl::invalid_operation;
            bytes = 2;
        }
        if (!image.width || !image.height)
            return gl::no_error;
        if (!output || image.pixels().size() !=
                           static_cast<std::size_t>(image.width) * image.height)
            return gl::invalid_operation;
        const std::uint64_t alignment = context.pack_alignment;
        const std::uint64_t length =
            context.pack_row_length ? context.pack_row_length : image.width;
        const auto stride =
            (length * bytes + alignment - 1U) & ~(alignment - 1U);
        const auto row_bytes = image.width * bytes;
        const auto start =
            output +
            static_cast<std::uint64_t>(context.pack_skip_pixels) * bytes;
        constexpr auto limit = std::uint64_t { 1 } << 32;
        const auto first = static_cast<std::uint64_t>(context.pack_skip_rows) +
                           static_cast<std::uint64_t>(slice) * image.height;
        const auto last = first + image.height - 1U;
        if (start + row_bytes > limit ||
            last > (limit - start - row_bytes) / stride)
            return gl::invalid_operation;
        std::vector<std::byte> row(row_bytes);
        for (std::uint32_t y = 0; y < image.height; ++y) {
            const auto address =
                static_cast<std::uint32_t>(start + (first + y) * stride);
            if (typed) {
                const auto source = std::span { *image.texels }.subspan(
                    static_cast<std::size_t>(y) * row_bytes, row_bytes);
                if (!memory.copy_to_user(address, source))
                    return gl::invalid_operation;
                continue;
            }
            std::size_t offset = 0;
            const auto put = [&](std::uint32_t value) {
                row[offset++] = static_cast<std::byte>(value & 255U);
            };
            for (auto pixel : image.pixels().subspan(
                     static_cast<std::size_t>(y) * image.width, image.width)) {
                auto red = (pixel >> 16U) & 255U;
                const auto green = (pixel >> 8U) & 255U;
                auto blue = pixel & 255U;
                const auto alpha = pixel >> 24U;
                if (format == gl::bgra_apple)
                    std::swap(red, blue);
                if (type == gl::unsigned_byte) {
                    if (format != gl::alpha)
                        put(red);
                    if (format == 0x8227)
                        put(green);
                    if (bytes >= 3) {
                        put(green);
                        put(blue);
                    }
                    if (format != gl::rgb && format != gl::luminance &&
                        format != 0x1903 && format != 0x8227)
                        put(alpha);
                } else {
                    const auto packed =
                        type == gl::unsigned_short_5_6_5
                            ? (red >> 3U) << 11U | (green >> 2U) << 5U |
                                  (blue >> 3U)
                        : type == gl::unsigned_short_4_4_4_4
                            ? (red >> 4U) << 12U | (green >> 4U) << 8U |
                                  (blue >> 4U) << 4U | (alpha >> 4U)
                            : (red >> 3U) << 11U | (green >> 3U) << 6U |
                                  (blue >> 3U) << 1U | (alpha >> 7U);
                    put(packed);
                    put(packed >> 8U);
                }
            }
            if (!memory.copy_to_user(address, row))
                return gl::invalid_operation;
        }
        return gl::no_error;
    }

    std::uint32_t copy_pixel(std::uint32_t pixel, std::uint32_t format)
    {
        switch (format) {
        case 0x1903:
            return (pixel & 0xff0000U) | 0xff000000U;
        case 0x8227:
            return (pixel & 0xffff00U) | 0xff000000U;
        case gl::alpha:
            return pixel | 0x00ffffffU;
        case gl::rgb:
            return pixel | 0xff000000U;
        case gl::luminance:
        case gl::luminance_alpha:
            return ((pixel >> 16U) & 255U) * 0x010101U |
                   (format == gl::luminance ? 0xff000000U
                                            : pixel & 0xff000000U);
        default:
            return pixel;
        }
    }

    bool write_words(UserlandHleCall& call, std::uint32_t address,
        std::span<const std::uint32_t> words)
    {
        return words.empty() || (address && call.memory().copy_to_user(
                                                address, std::as_bytes(words)));
    }
}

void OpenGlesHle::get_vertex_attribute(UserlandHleCall& call)
{
    const auto& context = *current_context(call);
    const auto index = call.argument(0), pname = call.argument(1);
    if (index >= gl::maximum_vertex_attributes)
        return set_gl_error(call, gl::invalid_value);
    const auto& arrays = context.vertex_arrays().generic_arrays;
    const auto it = arrays.find(index);
    const ContextState::ArrayPointer initial { 4, gl::float_type };
    const auto& array = it == arrays.end() ? initial : it->second;
    const auto output = call.argument(2);
    if (call.symbol() == "_glGetVertexAttribPointerv") {
        if (pname != 0x8645)
            return set_gl_error(call, gl::invalid_enum);
        if (!output || !call.memory().write32(output, array.pointer))
            set_gl_error(call, gl::invalid_value);
        return;
    }
    const bool floating = call.symbol() == "_glGetVertexAttribfv";
    std::uint32_t value = 0;
    switch (pname) {
    case 0x889f:
        value = array.buffer;
        break;
    case 0x8622:
        value = array.enabled;
        break;
    case 0x8623:
        value = array.size ? array.size : 4;
        break;
    case 0x8624:
        value = array.stride;
        break;
    case 0x8625:
        value = array.type ? array.type : gl::float_type;
        break;
    case 0x886a:
        value = array.normalized;
        break;
    case 0x88fd:
        value = array.integer;
        break;
    case 0x88fe:
        value = array.divisor;
        break;
    case 0x8626: {
        std::array<std::uint32_t, 4> words;
        if (!floating && context.current_integers[index].integer)
            words = context.current_integers[index].words;
        else
            std::ranges::transform(context.current_generic_attributes[index],
                words.begin(), [floating](float component) {
                    return numeric_word(component, floating);
                });
        if (!write_words(call, output, words))
            set_gl_error(call, gl::invalid_value);
        return;
    }
    default:
        return set_gl_error(call, gl::invalid_enum);
    }
    if (!output || !call.memory().write32(
                       output, floating ? numeric_word(value, true) : value))
        set_gl_error(call, gl::invalid_value);
}

void OpenGlesHle::set_uniform(const StateCall& call, std::uint32_t program,
    std::size_t location_arg, GlesProgramState::Scalar scalar,
    std::uint32_t columns, std::uint32_t rows, bool vector)
{
    const auto* object = programs_.program(program);
    if (!object || !object->linked)
        return set_gl_error(call.processor, gl::invalid_operation);
    const auto location =
        static_cast<std::int32_t>(call.argument(location_arg));
    if (location == -1)
        return;
    if (location < 0)
        return set_gl_error(call.processor, gl::invalid_operation);
    const auto first = location_arg + 1U;
    const auto count = vector ? call.argument(first) : 1U;
    const auto components = columns * rows;
    if (count > GlesProgramState::maximum_uniform_components / components)
        return set_gl_error(call.processor, gl::invalid_value);
    if (!count)
        return;
    const bool matrix = columns > 1;
    const bool transpose = matrix && call.argument(first + 1U) != 0;
    const auto input = first + (matrix ? 2U : 1U);
    if (matrix && (transpose || count != 1)) {
        const auto slot = object->uniforms.find(location);
        if (slot != object->uniforms.end() && !slot->second.type)
            return set_gl_error(call.processor, gl::invalid_value);
    }

    std::span<const std::uint32_t> words;
    std::array<std::uint32_t, 16> local;
    std::vector<std::uint32_t> data;
    if (!call.live) {
        // The ARM producer inlines vectors or matrices in place
        // of the guest pointer. Never follow a pointer during a drain.
        const auto offset = vector ? input : first;
        if (count > 128U / components || transpose ||
            call.words.size() != offset + count * components)
            return set_gl_error(call.processor, gl::invalid_value);
        words = call.words.subspan(offset);
        if (vector)
            ++frame_work.uniforms;
    } else if (vector && !call.live->uniform_payload().empty()) {
        ++frame_work.uniforms;
        words = call.live->uniform_payload();
        if (count > (matrix ? 1U : 16U / components) || transpose || words.size() != count * components)
            return set_gl_error(call.processor, gl::invalid_value);
    } else if (vector) {
        const auto address = call.argument(input);
        const auto size = count * components;
        std::span<std::uint32_t> storage = local;
        if (size > local.size()) {
            data.resize(size);
            storage = data;
        }
        const auto payload = storage.first(size);
        if (!address || !call.live->memory().copy_out(
                            address, std::as_writable_bytes(payload)))
            return set_gl_error(call.processor, gl::invalid_operation);
        words = payload;
    } else {
        for (std::size_t i = 0; i < components; ++i)
            local[i] = call.argument(first + i);
        words = std::span { local }.first(components);
    }
    if (!programs_.set_uniform(
            program, location, scalar, columns, rows, words, transpose))
        set_gl_error(call.processor, gl::invalid_operation);
}

void OpenGlesHle::set_current_uniform(UserlandHleCall& call,
    GlesProgramState::Scalar scalar, std::uint32_t columns, std::uint32_t rows,
    bool vector)
{
    auto* context = current_context(call);
    set_uniform({ call.cpu().processor_id(), context, call.symbol(), &call, {} },
        context->uniform_program(), 0, scalar, columns, rows, vector);
}

void OpenGlesHle::get_uniform(UserlandHleCall& call)
{
    const auto name = call.argument(0);
    if (!programs_.is_program(name))
        return set_gl_error(call, programs_.is_shader(name)
                                      ? gl::invalid_operation
                                      : gl::invalid_value);
    std::size_t offset = 0;
    const auto* uniform = programs_.uniform_at(
        name, static_cast<std::int32_t>(call.argument(1)), offset);
    if (!uniform)
        return set_gl_error(call, gl::invalid_operation);
    const bool floating = call.symbol() == "_glGetUniformfv";
    std::array<std::uint32_t, 16> result;
    for (std::size_t i = 0; i < uniform->components(); ++i) {
        const auto index = offset + i;
        const double value =
            !uniform->values.empty()
                ? static_cast<double>(uniform->values[index])
            : !uniform->integers.empty()
                ? static_cast<double>(uniform->integers[index])
                : static_cast<double>(uniform->unsigned_values[index]);
        if (call.symbol() == "_glGetUniformuiv") {
            result[i] =
                !uniform->integers.empty()
                    ? static_cast<std::uint32_t>(uniform->integers[index])
                    : static_cast<std::uint32_t>(std::clamp(
                          std::isnan(value) ? 0.0 : std::round(value), 0.0,
                          4294967295.0));
        } else
            result[i] = numeric_word(value, floating);
    }
    if (!write_words(call, call.argument(2),
            std::span { result }.first(uniform->components())))
        set_gl_error(call, gl::invalid_value);
}

void OpenGlesHle::copy_texture(UserlandHleCall& call)
{
    const bool volume = call.symbol() == "_glCopyTexSubImage3D";
    const bool sub = volume || call.symbol() == "_glCopyTexSubImage2D";
    const auto selection = texture_image(call, *current_context(call),
        static_cast<std::int32_t>(call.argument(1)));
    if (!selection)
        return;
    const auto [name, mip] = *selection;
    if (volume && call.argument(4) >= gl::maximum_array_layers)
        return set_gl_error(call, gl::invalid_value);
    const auto level =
        mip + (volume ? call.argument(4) * gl::cube_face_stride : 0U);
    const auto* texture = resources_.texture(name);
    if (volume && texture && texture->levels.contains(mip) &&
        call.argument(4) >= texture->levels.at(mip).depth)
        return set_gl_error(call, gl::invalid_value);
    if (!texture || (sub && !texture->levels.contains(level)))
        return set_gl_error(call, gl::invalid_operation);
    const auto x = sub ? call.argument(2) : 0U;
    const auto y = sub ? call.argument(3) : 0U;
    const auto first = volume ? 5U : sub ? 4U : 3U;
    const auto sx = static_cast<std::int32_t>(call.argument(first));
    const auto sy = static_cast<std::int32_t>(call.argument(first + 1));
    const auto width = call.argument(first + 2);
    const auto height = call.argument(first + 3);
    const auto maximum =
        open_gles_guest_capabilities(current_context(call)->guest_capabilities)
            .maximum_texture_dimension >>
        call.argument(1);
    const auto format =
        sub ? texture->levels.at(level).base_format() : call.argument(2);
    if (format != gl::rgba && format != gl::rgb && format != gl::luminance &&
        format != gl::luminance_alpha && format != gl::alpha &&
        format != gl::bgra_apple && format != 0x1903 && format != 0x8227)
        return set_gl_error(call, gl::invalid_enum);
    if (width > maximum || height > maximum ||
        static_cast<std::uint64_t>(width) * height >
            gl::maximum_resource_bytes / 4U)
        return set_gl_error(call, gl::invalid_value);
    if (sub) {
        const auto& image = texture->levels.at(level);
        if (image.compressed_size())
            return set_gl_error(call, gl::invalid_operation);
        if (x > image.width || y > image.height || width > image.width - x ||
            height > image.height - y)
            return set_gl_error(call, gl::invalid_value);
    } else if (call.argument(7) ||
               (call.argument(0) >= gl::cube_positive_x &&
                   call.argument(0) <= gl::cube_negative_z && width != height))
        return set_gl_error(call, gl::invalid_value);

    auto& context = *current_context(call);
    const auto read = context.read_framebuffer;
    const auto slot = context.framebuffer_state(read).read_buffer;
    const auto index = read ? slot - gl::color_attachment0 : 0U;
    const auto* input = read && slot ? framebuffer_level(context, read, index) : nullptr;
    const auto idle = [](const std::shared_ptr<HostSurface>& surface) {
        if (!surface || !surface->work_succeeded())
            return false;
        const auto reader = surface->reader();
        return !reader || reader->ready();
    };
    const auto try_native = [&] {
        // The native sampling path exposes only the base image.
        if (volume || call.argument(0) != gl::texture_2d || level != 0 ||
            texture->levels.upper_bound(0) != texture->levels.end() || !width || !height ||
            !slot || context.framebuffer_samples(read) || sx < 0 || sy < 0 ||
            !transfer_format(format) || (!sub && texture->immutable_format) ||
            !dynamic_cast<FramebufferTransfer*>(renderer_.get()) ||
            (read && (!input || !transfer_format(input->internal_format) ||
                context.framebuffer_state(read).color_attachments[index].texture == name)))
            return false;
        const auto source = resolve_render_target(call, context, false, read, index);
        if (!source || !idle(source->host_surface))
            return false;
        const auto size = source->host_surface->descriptor();
        if (std::uint64_t(sx) + width > size.width || std::uint64_t(sy) + height > size.height)
            return false;
        auto source_lease = retain_native_target(*source);
        if (!source_lease)
            return false;

        const auto found = texture->levels.find(level);
        if (found != texture->levels.end() && found->second.host_surface == source->host_surface)
            return false;
        if (sub && (found->second.surface_id || found->second.texels ||
                !transfer_format(found->second.internal_format)))
            return false;
        if (sub && found->second.host_surface &&
            (resources_.needs_texture_render_target(name, level, true) ||
                !idle(found->second.host_surface)))
            return false;

        // Even a same-size redefinition can fail after the GPU starts writing.
        // Give it a private store name and detach the prepared level before
        // submission. The live texture changes only on successful completion.
        struct ScratchTexture {
            GlesResourceStore& store;
            std::uint32_t name;
            ~ScratchTexture()
            {
                if (name)
                    store.erase_texture(name);
            }
        } scratch { resources_, sub ? 0U : resources_.generate_texture() };
        const auto target = sub ? name : scratch.name;
        if (!sub) {
            resources_.ensure_texture(target);
            if (resources_.allocate_texture_2d(target, level, format, width, height))
                return false;
        }
        auto destination = resources_.ensure_texture_render_target(target, level,
            renderer_, renderer_lifetime_, renderer_owner_, 1ULL << 63U, true);
        if (!destination)
            return false;
        const RenderTargetBinding output { RenderTargetKind::Framebuffer, destination->key(),
            {}, nullptr, name, destination, true, false, nullptr, {}, level };
        using Levels = decltype(texture->levels);
        std::shared_ptr<Levels> replacement;
        if (!sub) {
            replacement = std::make_shared<Levels>();
            replacement->swap(resources_.texture(target)->levels);
        }
        auto target_lease = sub ? retain_native_target(output) : replacement->at(level).native_lifetime;
        if (!target_lease)
            return false;
        const auto source_y = source->inverted_vertical ? sy
            : static_cast<std::int32_t>(size.height - static_cast<std::uint32_t>(sy) - height);
        const ColorBlit blit { { sx, source_y, width, height },
            { static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), width, height },
            false, !source->inverted_vertical, format == gl::rgb };
        submit_host_work_async(call, 0,
            [renderer = renderer_, src = source->host_surface, destination, blit,
                source_lease, target_lease](DisplayFrame& frame) {
                frame.host_surface = destination;
                return dynamic_cast<FramebufferTransfer&>(*renderer)
                    .copy_framebuffer_to_texture(*src, *destination, blit);
            },
            [this, output, source = *source, owner = renderer_owner_](UserlandHleCall& resumed,
                const std::shared_ptr<GlesWorkResult>& result) {
                if (!result || !result->succeeded() || owner != renderer_owner_ ||
                    !binding_live(source) || !native_target_live(source) || !native_target_live(output))
                    set_gl_error(resumed, gl::invalid_operation);
            },
            [this, output, replacement, source = *source, owner = renderer_owner_] {
                if (owner != renderer_owner_ || !output.host_surface->work_succeeded())
                    return;
                if (replacement) {
                    if (!binding_live(source) || !native_target_live(source))
                        return;
                    auto* current = resources_.texture(output.framebuffer_texture);
                    if (!current)
                        return;
                    replacement->at(output.framebuffer_level).host_generation =
                        output.host_surface->pixel_generation();
                    current->levels.swap(*replacement);
                } else if (native_target_live(output)) {
                    resources_.update_texture_render_target_generation(
                        output.framebuffer_texture, output.framebuffer_level);
                }
            }, source->host_surface, destination);
        return true;
    };
    if (try_native())
        return;
    if (sub && !volume) {
        const auto retry = [this](UserlandHleCall& resumed) { copy_texture(resumed); };
        if (prepare_texture_target(call, GraphicsHandler { retry }))
            return;
    }

    read_framebuffer_pixels(call, [=, this](UserlandHleCall& resumed,
                                      const DisplayFrame& frame,
                                      bool inverted) {
        if (frame.pixels.size() !=
            static_cast<std::size_t>(frame.width) * frame.height)
            return set_gl_error(resumed, gl::invalid_operation);
        std::vector<std::uint32_t> pixels(
            static_cast<std::size_t>(width) * height);
        for (std::uint32_t row = 0; row < height; ++row) {
            const auto source_y = static_cast<std::int64_t>(sy) + row;
            if (source_y < 0 || source_y >= frame.height)
                continue;
            const auto host_y = static_cast<std::size_t>(
                inverted ? source_y : frame.height - 1LL - source_y);
            for (std::uint32_t column = 0; column < width; ++column) {
                const auto source_x = static_cast<std::int64_t>(sx) + column;
                if (source_x < 0 || source_x >= frame.width)
                    continue;
                const auto pixel =
                    frame.pixels[host_y * frame.width +
                                 static_cast<std::size_t>(source_x)];
                pixels[row * width + column] = copy_pixel(pixel, format);
            }
        }
        const auto error = resources_.write_texture_pixels(name, level, x, y,
            width, height, std::move(pixels),
            sub ? std::nullopt : std::optional { format });
        if (error)
            set_gl_error(resumed, error);
    });
}

void OpenGlesHle::register_es2_extra(UserlandHleRegistry& registry)
{
    const auto add = [this, &registry](std::string_view symbol, auto handler) {
        registry.register_function("/OpenGLES.framework/OpenGLES",
            symbol,
            [this, handler = std::move(handler)](UserlandHleCall& call) {
                if (!current_context(call)) {
                    if (call.symbol() == "_glMapBuffer")
                        call.set_return(0);
                    return set_gl_error(call, gl::invalid_operation);
                }
                try {
                    handler(call);
                } catch (const std::bad_alloc&) {
                    set_gl_error(call, gl::out_of_memory);
                }
            });
    };

    add("_glDetachShader", [this](UserlandHleCall& call) {
        const auto program = call.argument(0), shader = call.argument(1);
        if (!programs_.is_program(program) || !programs_.is_shader(shader)) {
            set_gl_error(call,
                programs_.is_shader(program) || programs_.is_program(shader)
                    ? gl::invalid_operation
                    : gl::invalid_value);
        } else if (!programs_.detach_shader(program, shader))
            set_gl_error(call, gl::invalid_operation);
    });
    add("_glReleaseShaderCompiler", [](UserlandHleCall&) { });
    add("_glShaderBinary", [this](UserlandHleCall& call) {
        const auto count = call.argument(0), length = call.argument(4);
        if (count > INT32_MAX || length > INT32_MAX ||
            (count && (!call.argument(1) ||
                          !call.memory().accessible(call.argument(1),
                              static_cast<std::size_t>(count) * 4U,
                              MemoryPermission::Read))) ||
            (length && (!call.argument(3) ||
                           !call.memory().accessible(call.argument(3), length,
                               MemoryPermission::Read))))
            return set_gl_error(call, gl::invalid_value);
        set_gl_error(call, gl::invalid_enum);
    });
    add("_glGetAttachedShaders", [this](UserlandHleCall& call) {
        const auto* program = programs_.program(call.argument(0));
        const auto capacity = call.argument(1);
        if (!program || capacity > INT32_MAX)
            return set_gl_error(call, programs_.is_shader(call.argument(0))
                                          ? gl::invalid_operation
                                          : gl::invalid_value);
        const auto count =
            std::min<std::size_t>(capacity, program->shaders.size());
        if (!write_words(call, call.argument(3),
                std::span { program->shaders }.first(count)) ||
            (call.argument(2) && !call.memory().write32(call.argument(2),
                                     static_cast<std::uint32_t>(count))))
            set_gl_error(call, gl::invalid_value);
    });
    add("_glGetShaderSource", [this](UserlandHleCall& call) {
        const auto* shader = programs_.shader(call.argument(0));
        const auto size = call.argument(1);
        if (!shader || size > INT32_MAX)
            return set_gl_error(call, programs_.is_program(call.argument(0))
                                          ? gl::invalid_operation
                                          : gl::invalid_value);
        auto output = shader->source.substr(0, size ? size - 1U : 0U);
        const auto length = static_cast<std::uint32_t>(output.size());
        output.push_back('\0');
        if ((size && (!call.argument(3) ||
                         !call.memory().copy_to_user(call.argument(3),
                             std::as_bytes(std::span { output })))) ||
            (call.argument(2) &&
                !call.memory().write32(call.argument(2), length)))
            set_gl_error(call, gl::invalid_value);
    });

    const auto get_attribute = [this](UserlandHleCall& call) {
        get_vertex_attribute(call);
    };
    add("_glGetVertexAttribfv", get_attribute);
    add("_glGetVertexAttribiv", get_attribute);
    add("_glGetVertexAttribPointerv", get_attribute);

    const auto get_uniform = [this](UserlandHleCall& call) {
        this->get_uniform(call);
    };
    add("_glGetUniformfv", get_uniform);
    add("_glGetUniformiv", get_uniform);

    using Scalar = GlesProgramState::Scalar;
    const auto setter = [this](Scalar scalar, std::uint32_t rows, bool vector,
                            std::uint32_t columns = 1U) {
        return [this, scalar, columns, rows, vector](UserlandHleCall& call) {
            set_current_uniform(call, scalar, columns, rows, vector);
        };
    };
    using Abi = UserlandHleRegistry::StateAbi;
    const auto scalar_uniform = [&registry](std::string_view symbol,
                                    UserlandHleRegistry::Handler handler, Abi abi) {
        registry.register_state_function("/OpenGLES.framework/OpenGLES",
            symbol, std::move(handler), abi);
    };
    scalar_uniform("_glUniform1f", setter(Scalar::Float, 1, false), Abi::ContextFirst);
    scalar_uniform("_glUniform2f", setter(Scalar::Float, 2, false), Abi::ContextFirst);
    scalar_uniform("_glUniform3f", setter(Scalar::Float, 3, false), Abi::Words4);
    scalar_uniform("_glUniform4f", setter(Scalar::Float, 4, false), Abi::Words5);
    scalar_uniform("_glUniform1i", setter(Scalar::Int, 1, false), Abi::ContextFirst);
    scalar_uniform("_glUniform2i", setter(Scalar::Int, 2, false), Abi::ContextFirst);
    scalar_uniform("_glUniform3i", setter(Scalar::Int, 3, false), Abi::Words4);
    scalar_uniform("_glUniform4i", setter(Scalar::Int, 4, false), Abi::Words5);
    scalar_uniform("_glUniform1fv", setter(Scalar::Float, 1, true), Abi::Vector1);
    scalar_uniform("_glUniform2fv", setter(Scalar::Float, 2, true), Abi::Vector2);
    scalar_uniform("_glUniform3fv", setter(Scalar::Float, 3, true), Abi::Vector3);
    scalar_uniform("_glUniform4fv", setter(Scalar::Float, 4, true), Abi::Vector4);
    scalar_uniform("_glUniform1iv", setter(Scalar::Int, 1, true), Abi::Vector1);
    scalar_uniform("_glUniform2iv", setter(Scalar::Int, 2, true), Abi::Vector2);
    scalar_uniform("_glUniform3iv", setter(Scalar::Int, 3, true), Abi::Vector3);
    scalar_uniform("_glUniform4iv", setter(Scalar::Int, 4, true), Abi::Vector4);
    scalar_uniform("_glUniformMatrix2fv", setter(Scalar::Float, 2, true, 2), Abi::Matrix2);
    scalar_uniform("_glUniformMatrix3fv", setter(Scalar::Float, 3, true, 3), Abi::Matrix3);
    scalar_uniform("_glUniformMatrix4fv", setter(Scalar::Float, 4, true, 4), Abi::Matrix4);

    add("_glMapBuffer", [this](UserlandHleCall& call) { map_buffer(call); });
    add("_glGetBufferSubData", [this](UserlandHleCall& call) {
        const auto binding = buffer_binding(call);
        if (!binding)
            return;
        const auto* buffer = resources_.buffer(*binding);
        if (!buffer || buffer->mapped_address)
            return set_gl_error(call, gl::invalid_operation);
        const auto offset = call.argument(1), size = call.argument(2);
        if (offset > INT32_MAX || size > INT32_MAX ||
            offset > buffer->bytes.size() ||
            size > buffer->bytes.size() - offset)
            return set_gl_error(call, gl::invalid_value);
        if (size && (!call.argument(3) ||
                        !call.memory().copy_to_user(call.argument(3),
                            std::span { buffer->bytes }.subspan(offset, size))))
            set_gl_error(call, gl::invalid_value);
    });
    add("_glFramebufferTexture3D",
        [this](UserlandHleCall& call) { framebuffer_texture(call); });

    const auto texture_query = [this](UserlandHleCall& call) {
        auto& context = *current_context(call);
        const auto selection = texture_image(
            call, context, static_cast<std::int32_t>(call.argument(1)));
        if (!selection)
            return;
        const auto [name, level] = *selection;
        const auto* texture = resources_.texture(name);
        const bool defined = texture && texture->levels.contains(level);
        const GlesResourceStore::TextureLevel empty;
        const auto& image = defined ? texture->levels.at(level) : empty;
        if (call.symbol() == "_glGetTexImage") {
            if (!defined)
                return;
            for (auto slice = 0U; slice < image.depth; ++slice) {
                const auto it =
                    texture->levels.find(level + slice * gl::cube_face_stride);
                if (it == texture->levels.end())
                    return set_gl_error(call, gl::invalid_operation);
                const auto error =
                    pack_image(call.memory(), it->second, call.argument(2),
                        call.argument(3), call.argument(4), context, slice);
                if (error)
                    return set_gl_error(call, error);
            }
            return;
        }
        const auto pname = call.argument(2);
        std::uint32_t result = 0;
        switch (pname) {
        case 0x1000:
            result = image.width;
            break;
        case 0x1001:
            result = image.height;
            break;
        case 0x8071:
            result = defined ? image.depth : 0U;
            break;
        case 0x1003:
            result = image.internal_format;
            break;
        case 0x805c:
        case 0x805d:
        case 0x805e:
        case 0x805f:
        case 0x884a:
            result = GlesResourceStore::component_bits(image.internal_format,
                image.pixel_type)[pname == 0x884a ? 4U : pname - 0x805cU];
            break;
        case 0x86a1:
            result = image.compressed_size() != 0;
            break;
        case 0x86a0:
            result = image.compressed_size();
            if (!result)
                return set_gl_error(call, gl::invalid_operation);
            break;
        case 0x9106:
            break; // Single-sample texture.
        default:
            return set_gl_error(call, gl::invalid_enum);
        }
        if (!call.argument(3) ||
            !call.memory().write32(call.argument(3),
                numeric_word(
                    result, call.symbol() == "_glGetTexLevelParameterfv")))
            set_gl_error(call, gl::invalid_value);
    };
    add("_glGetTexImage", texture_query);
    add("_glGetTexLevelParameterfv", texture_query);
    add("_glGetTexLevelParameteriv", texture_query);

    add("_glCompressedTexSubImage2D", [this](UserlandHleCall& call) {
        const auto selection = texture_image(call, *current_context(call),
            static_cast<std::int32_t>(call.argument(1)));
        if (!selection)
            return;
        const auto error =
            resources_.update_compressed_texture_2d(call.memory(),
                selection->first, selection->second, call.argument(2),
                call.argument(3), call.argument(4), call.argument(5),
                call.argument(6), call.argument(7), call.argument(8),
                resources_.buffer(current_context(call)->additional_binding(
                    gl::pixel_unpack_buffer)));
        if (error)
            set_gl_error(call, error);
    });

    const auto copy_texture = [this](UserlandHleCall& call) {
        this->copy_texture(call);
    };
    add("_glCopyTexImage2D", copy_texture);
    add("_glCopyTexSubImage2D", copy_texture);
}

} // namespace ilemu
